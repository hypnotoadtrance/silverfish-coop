import tempfile
import time
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import AsyncMock, Mock

from tools.silverfish import native_board_contract, native_broker, native_host_save, native_meet_broker as broker
from tools.silverfish import native_loot, native_quest, native_rewards, native_wire_quest, party
from tools.silverfish.travel import BLACK_MARKET, CITY


STOCK_WEAPON = "AB" * 16
TEMPLATE_AMMO = "CD" * 16


class MeetBrokerTests(unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        self.profile = Path(self.enterContext(tempfile.TemporaryDirectory()))
        characters = party.new_party()
        for name in ("host", "scout", "reserve"):
            party.add_player(characters, name)
        self.members = {
            "scout": {"connected": True, "pawn": "exact scout pawn"},
            "reserve": {"connected": False, "pawn": "exact reserve pawn"},
        }
        self.host = SimpleNamespace(
            native_profile=self.profile, native_zones=True, native_guest=True, native_loot_input=False,
            party=characters, control=Mock(), pending_guest_saves={},
            stopping=False, transitioning=False, native_checkpoint_unsafe=False, pending_host_save=None,
            last_seen=time.monotonic(),
            allowed_maps={BLACK_MARKET, CITY}, roles=lambda: {"host": "host", "guest": "scout", "guest2": "reserve"},
            native_recipients=lambda: self.members, checkpoint_native=AsyncMock(return_value=1),
            last_game={"state": "hosting", "map": BLACK_MARKET, "native_guest_xp_ready": True,
                       "pawns": {"local": {"name": "exact host pawn"}}},
        )
        self.step = None
        self.xp = 3
        self.reputation = -6
        self.guest_xp = {"exact scout pawn": 2, "exact reserve pawn": 1}
        self.created = {}
        self.pending_templates = set()
        self.host.queue_guest_save = lambda character, pawn: self.host.pending_guest_saves.update({character: (pawn, {})})
        self.bridge = Mock(command=AsyncMock(side_effect=self.command))

    def write_template(self, slot):
        path = native_host_save.slot_path(self.profile, slot)
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(b"GVAS typed quest reward fixture")

    async def command(self, verb, *arguments, timeout=None):
        snapshot = dict(self.host.last_game)
        area = snapshot["map"]
        if verb in (broker.PREFLIGHT, broker.START, broker.TURN_IN):
            before, xp, reputation = self.step, self.xp, self.reputation
            if verb == broker.START:
                self.step = 1
            if verb == broker.TURN_IN:
                self.step, self.xp = -10, self.xp + 1
                self.reputation += 2
            self.assertEqual(arguments, ("exact scout pawn",))
            snapshot["native_meet_broker"] = {
                "operation": verb, "map": area, "pawn": arguments[0], "board": broker.BOARD, "quest": broker.QUEST_ID,
                "step_before": before, "step_after": self.step, "cash_before": 30, "cash_after": 30,
                "xp_before": xp, "xp_after": self.xp, "weapon_guid": STOCK_WEAPON if verb == broker.TURN_IN else "-",
                "reputation_before": reputation, "reputation_after": self.reputation,
            }
        elif verb == "native-meet-broker-capture":
            slot, weapon, *mode = arguments
            self.assertEqual((area, weapon), (BLACK_MARKET, STOCK_WEAPON))
            if mode == ["memory"]:
                self.pending_templates.add(slot)
            else:
                self.assertFalse(mode)
                self.write_template(slot)
            snapshot[broker.REWARDS.key] = self.reward_readback("captured", "exact host pawn", slot, weapon, TEMPLATE_AMMO)
        elif verb == "native-guest-save-retain":
            pawn, character = arguments
            self.assertEqual(self.members[character], {"connected": True, "pawn": pawn})
        elif verb == "native-meet-broker-grant":
            pawn, slot, weapon, ammo, personal_weapon, personal_ammo, *mode = arguments
            self.assertEqual(mode, ["memory"] if slot in self.pending_templates else [])
            if self.host.native_loot_input:
                self.assertIn(pawn, [pending[0] for pending in self.host.pending_guest_saves.values()])
            self.assertEqual((weapon, ammo), (STOCK_WEAPON, TEMPLATE_AMMO))
            self.assertNotIn(pawn, self.created)
            self.created[pawn] = personal_weapon, personal_ammo
            snapshot[broker.REWARDS.key] = self.reward_readback("granted", pawn, slot, personal_weapon, personal_ammo)
        elif verb == "native-guest-quest-xp":
            pawn, amount = arguments
            before = self.guest_xp[pawn]
            self.guest_xp[pawn] += int(amount)
            snapshot["native_guest_xp"] = {"map": area, "pawn": pawn, "before": before, "after": self.guest_xp[pawn]}
        elif verb == "native-loot-flush-escrows":
            for slot in arguments:
                self.assertIn(slot, self.pending_templates)
                self.write_template(slot)
        elif verb == "native-loot-release-escrows":
            for slot in arguments:
                self.pending_templates.remove(slot)
        else:
            self.fail(f"Unexpected bridge command {verb}")
        return snapshot

    def reward_readback(self, state, pawn, slot, weapon, ammo):
        return {"state": state, "map": self.host.last_game["map"], "pawn": pawn, "slot": slot,
                "weapon_guid": weapon, "ammo_guid": ammo, "weapon_mag": 6, "ammo_units": 9}

    async def test_ready_and_reconnecting_recipients_receive_transient_rewards_without_writing(self):
        self.host.native_loot_input = self.host.last_game["native_guest_save_retention"] = True
        self.step = 1
        receipt = await broker.commit(self.host, self.bridge, "scout", turning_in=True)
        self.assertEqual(receipt["recipients"], ["host", "reserve", "scout"])
        escrow = self.host.party[broker.REWARDS.key]
        self.assertTrue(escrow["escrow"]["pending"])
        slot = escrow["escrow"]["slot"]
        assigned = escrow["pending"]["reserve"]
        self.assertFalse(native_host_save.slot_path(self.profile, slot).exists())
        self.members["reserve"]["connected"] = True

        async def stale_guest(verb, *arguments, timeout=None):
            if verb == "native-meet-broker-grant":
                raise RuntimeError("wire_reward_exact_guest_required")
            return await self.command(verb, *arguments, timeout=timeout)

        self.bridge.command.side_effect = stale_guest
        await native_wire_quest.settle(self.host, self.bridge, broker.REWARDS)
        self.assertFalse(self.host.stopping or self.host.native_checkpoint_unsafe)
        self.assertEqual(self.host.party[broker.REWARDS.key]["pending"]["reserve"], assigned)
        self.assertEqual(self.guest_xp["exact reserve pawn"], 1)

        self.bridge.command.side_effect = self.command
        await native_wire_quest.settle(self.host, self.bridge, broker.REWARDS)
        self.assertEqual(self.created["exact reserve pawn"], tuple(assigned))
        self.assertEqual(self.guest_xp, {"exact scout pawn": 3, "exact reserve pawn": 2})
        self.assertFalse(self.pending_templates)
        self.assertNotIn(broker.REWARDS.key, self.host.party)
        self.assertIs(self.host.pending_host_save, True)
        self.host.checkpoint_native.assert_not_awaited()

    async def test_explicit_promotion_keeps_the_existing_reward_schema_and_restart_delivery(self):
        self.host.native_loot_input = self.host.last_game["native_guest_save_retention"] = True
        self.step = 1
        await broker.commit(self.host, self.bridge, "scout", turning_in=True)
        updated, records = await native_loot.flush_pending_escrows(self.host, self.bridge, self.host.party)
        pending = updated[broker.REWARDS.key]
        slot = pending["escrow"]["slot"]
        self.assertEqual(pending["escrow"], records[(broker.REWARDS.key, None)])
        self.assertTrue(self.host.party[broker.REWARDS.key]["escrow"]["pending"])
        checkpoint = {"world": {"party": updated}, "characters": {key: {"state": {}} for key in self.members}}
        self.assertEqual(native_host_save.references(checkpoint), [pending["escrow"]])
        native_host_save.verify_checkpoint(self.profile, checkpoint)

        await self.bridge.command("native-loot-release-escrows", slot)
        self.host.party = party.load_party(updated)
        self.host.pending_guest_saves.clear()
        self.members["reserve"]["connected"] = True
        self.host.last_game["map"] = CITY
        await native_wire_quest.settle(self.host, self.bridge, broker.REWARDS)
        self.assertEqual(self.created["exact reserve pawn"], tuple(pending["pending"]["reserve"]))
        self.assertEqual(self.guest_xp["exact reserve pawn"], 2)
        self.assertNotIn(broker.REWARDS.key, self.host.party)
        self.host.checkpoint_native.assert_not_awaited()

    async def test_starts_settles_once_and_keeps_the_reserved_guest_reward_for_reconnect(self):
        async def stock_action(verb):
            return await native_quest.action(self.host, self.bridge, "scout", verb, broker.QUEST_ID)

        started = await stock_action("native-quest-start")
        self.assertEqual((started["step"], self.xp), (1, 3))
        self.assertEqual((await stock_action("native-quest-start"))["effect"], "native_quest_present")
        self.assertIs(self.host.pending_host_save, False)
        self.host.checkpoint_native.assert_not_awaited()
        receipt = await stock_action("native-quest-turnin")
        self.assertEqual((receipt["step"], receipt["cash"], receipt["xp"], receipt["ammo_units"]), (-10, 0, 1, 9))
        self.assertEqual(receipt["freelancer_rep"], -4)
        self.assertEqual(receipt["recipients"], ["host", "reserve", "scout"])
        self.assertEqual(self.host.checkpoint_native.call_args.kwargs["require_guest_frames"], {"scout"})
        pending = self.host.party[broker.REWARDS.key]
        self.assertEqual(set(pending["pending"]), {"reserve"})
        checkpoint = {"world": {"party": self.host.party}, "characters": {key: {"state": {}} for key in self.members}}
        self.assertEqual(native_host_save.references(checkpoint), [pending["escrow"]])
        native_host_save.verify_checkpoint(self.profile, checkpoint)
        self.assertEqual(self.guest_xp, {"exact scout pawn": 3, "exact reserve pawn": 1})

        bridge_calls = self.bridge.command.call_count
        self.assertEqual((await stock_action("native-quest-turnin"))["effect"], "native_quest_already_settled")
        self.assertEqual(self.bridge.command.call_count, bridge_calls)
        self.host.party = party.load_party(self.host.party)
        self.host.last_game["map"] = CITY
        self.members["reserve"]["connected"] = True
        await native_wire_quest.settle(self.host, self.bridge, broker.REWARDS)
        self.assertNotIn(broker.REWARDS.key, self.host.party)
        self.assertEqual(self.host.checkpoint_native.call_args.kwargs["require_guest_frames"], {"reserve"})
        self.assertEqual(self.guest_xp, {"exact scout pawn": 3, "exact reserve pawn": 2})
        all_guids = {STOCK_WEAPON, TEMPLATE_AMMO, *self.created["exact scout pawn"], *self.created["exact reserve pawn"]}
        self.assertEqual(len(all_guids), 6)
        bridge_calls = self.bridge.command.call_count
        await native_wire_quest.settle(self.host, self.bridge, broker.REWARDS)
        self.assertEqual(self.bridge.command.call_count, bridge_calls)

    async def test_refuses_missing_quest_wrong_board_and_unbound_guest(self):
        with self.assertRaisesRegex(party.RuleError, "quest_not_ready"):
            await broker.commit(self.host, self.bridge, "scout", turning_in=True)
        self.host.checkpoint_native.assert_not_called()
        self.bridge.command.reset_mock()
        with self.assertRaisesRegex(party.RuleError, "interactor_unavailable"):
            await broker.commit(self.host, self.bridge, "reserve", turning_in=False)
        self.host.last_game["map"] = CITY
        with self.assertRaisesRegex(party.RuleError, "native_meet_broker_unavailable"):
            await broker.commit(self.host, self.bridge, "scout", turning_in=False)
        self.bridge.command.assert_not_called()

    async def test_mismatched_stock_turn_in_cannot_commit_or_issue_guest_rewards(self):
        self.step = 1

        async def inconsistent_readback(verb, *arguments, timeout):
            snapshot = await self.command(verb, *arguments, timeout=timeout)
            if verb == broker.TURN_IN:
                snapshot["native_meet_broker"]["cash_after"] = 31
            return snapshot

        self.bridge.command.side_effect = inconsistent_readback
        with self.assertRaisesRegex(RuntimeError, "authoritative preflight"):
            await broker.commit(self.host, self.bridge, "scout", turning_in=True)
        self.host.checkpoint_native.assert_awaited_once_with(self.bridge)
        self.assertTrue(self.host.native_checkpoint_unsafe)
        self.assertTrue(self.host.stopping)
        self.assertNotIn("native_quests", self.host.party)
        self.assertEqual(self.created, {})

    async def test_stock_hidden_offer_never_issues_a_quest(self):
        detail = "stock_meet_broker_stock_catalog_hidden:global_board=false,show_all=false,board=1,xp=0"
        self.bridge.command.side_effect = RuntimeError(detail)
        with self.assertRaisesRegex(party.RuleError, "stock_catalog_hidden"):
            await broker.commit(self.host, self.bridge, "scout", turning_in=False)
        self.bridge.command.assert_awaited_once_with(broker.PREFLIGHT, "exact scout pawn", timeout=5)
        self.host.checkpoint_native.assert_not_awaited()
        self.assertFalse(self.host.stopping)
        self.assertFalse(self.host.native_checkpoint_unsafe)
        self.assertNotIn(broker.QUEST_ID, self.host.party.get("native_quests", {}))

    async def test_manifest_redemption_queues_host_inventory_and_guest_xp_without_checkpoint(self):
        pawn, objective = self.members["scout"]["pawn"], "91" * 16
        self.host.authoritative_pawns = lambda roles: {"scout": pawn}
        self.host.role_pawn = lambda role: ("guest", None)
        self.host.last_game["pawns"]["guest"] = {"name": pawn}
        inspect = {
            "operation": "native-broker-inspect", "map": BLACK_MARKET, "pawn": pawn, "id": native_broker.QUEST_ID,
            "state": "ready", "step": 2, "final_step": 2, "cash": 10_000, "xp": 1,
            "manifest_guid": objective, "native_cash": 300, "native_xp": 3,
        }
        settled = dict(inspect, operation="native-broker-turn-in", state="completed", step=-10, manifest_guid="-",
                       native_cash=10_300, native_xp=4, changed=True, consumed_guid=objective)
        self.bridge.command.side_effect = [
            dict(self.host.last_game, native_broker=report) for report in (inspect, settled)
        ]

        result = await native_broker.action(self.host, self.bridge, "scout", "native-quest-turnin")
        self.assertEqual((result["step"], result["consumed_guid"], result["wallet"]), (-10, objective, 10_300))
        self.assertEqual(self.host.party["players"]["scout"][native_rewards.PENDING], 1)
        self.assertIs(self.host.pending_host_save, True)
        replay = await native_broker.action(self.host, self.bridge, "scout", "native-quest-turnin")
        self.assertEqual(replay["effect"], "native_quest_already_settled")
        self.assertEqual(self.bridge.command.await_count, 2)
        self.host.checkpoint_native.assert_not_awaited()

    async def test_resident_broker_station_settles_exact_guest_objective_in_memory(self):
        host, board = self.host, native_board_contract
        host.resident_native_host, host.zone_epoch = True, "a" * 32
        host.last_game["native_guest_save_retention"] = True
        pawn, objective = self.members["scout"]["pawn"], "91" * 16
        host.pending_guest_saves["scout"] = (pawn, {})
        target = f"{host.zone_epoch}|{native_broker.STATION}"

        async def command(action, verb, mode, actor, station, quest, *inspection, timeout, command_id=None):
            self.assertEqual((action, verb, actor, station), (board.BROKER_COMMAND, "turnin", pawn, native_broker.STATION))
            if quest == native_broker.DRILL_ID:
                raise RuntimeError("stock_board_contract_wrong_turnin")
            self.assertEqual(quest, native_broker.QUEST_ID)
            applying = mode == "apply"
            if applying:
                self.assertRegex(command_id, r"^[0-9a-f]{32}$")
                self.assertEqual(inspection, (objective, "1", "2|-10|10000|1|0"))
            else:
                self.assertIsNone(command_id)
            row = (board.COMMAND, verb, mode, BLACK_MARKET, pawn, station, quest,
                   "applied" if applying else "qualified", "2", "-10" if applying else "2", "-10",
                   "300", "10300" if applying else "300", "3", "4" if applying else "3",
                   "10000", "1", objective, "1", "0", objective if applying else "-")
            return {"state": "hosting", "map": BLACK_MARKET, board.MENU_REPLY: True, board.KEY: board.parse(row)}

        self.bridge.command.side_effect = command
        with self.assertRaisesRegex(party.RuleError, "stale_visit"):
            await native_broker.interact_resident(host, self.bridge, "scout", f"{'b' * 32}|{native_broker.STATION}")
        self.bridge.command.assert_not_awaited()

        result = await native_broker.interact_resident(host, self.bridge, "scout", target)
        self.assertEqual((result["step"], result["objective_owner"], result["consumed_guid"], result["wallet"]),
                         (-10, "scout", objective, 10_300))
        self.assertEqual(host.party["players"]["scout"][native_rewards.PENDING], 1)
        self.assertEqual(self.bridge.command.await_count, 3)
        self.assertFalse(host.native_checkpoint_unsafe)
        host.checkpoint_native.assert_not_awaited()

    async def test_resident_broker_station_does_not_pick_between_two_stock_offers(self):
        host, board = self.host, native_board_contract
        host.resident_native_host, host.zone_epoch = True, "a" * 32
        self.bridge.command.side_effect = None
        async def command(action, verb, mode, pawn, station, quest, *, timeout):
            self.assertEqual((action, verb, mode), (board.BROKER_COMMAND, "turnin", "inspect"))
            return {"state": "hosting", "map": BLACK_MARKET, board.MENU_REPLY: True, board.KEY: {
                "verb": verb, "mode": mode, "map": BLACK_MARKET, "pawn": pawn, "board": station, "quest": quest,
                "state": "qualified"}}
        self.bridge.command.side_effect = command
        with self.assertRaisesRegex(party.RuleError, "choose_exact_quest"):
            await native_broker.interact_resident(host, self.bridge, "scout", f"{host.zone_epoch}|{native_broker.STATION}")
        self.assertEqual(self.bridge.command.await_count, 2)
        self.assertEqual(host.party.get("native_quests", {}), {})
        host.checkpoint_native.assert_not_awaited()

    async def test_resident_broker_dialogue_preserves_source_and_never_reissues(self):
        host, board = self.host, native_board_contract
        host.resident_native_host, host.zone_epoch = True, "a" * 32
        pawn = self.members["scout"]["pawn"]
        speaker, quest = native_broker.BROKER, native_broker.DRILL_ID
        target = board.menu_target(host.zone_epoch, speaker, quest)
        step = None
        unlocked = False

        async def command(action, verb, mode, actor, source, selected, *inspection, timeout, command_id=None):
            nonlocal step
            self.assertEqual((action, verb, actor, source, selected),
                             (board.BROKER_OFFER_COMMAND, "start", pawn, speaker, quest))
            if not unlocked:
                raise RuntimeError("stock_board_contract_dialogue_predecessor_incomplete")
            before = step
            if mode == "apply":
                self.assertRegex(command_id, r"^[0-9a-f]{32}$")
                self.assertIsNone(before)
                self.assertEqual(inspection, ("-", "-", "-|1|0|0|-"))
                step = 1
            elif inspection:
                self.fail("Inspection supplied mutation parameters")
            else:
                self.assertIsNone(command_id)
            state = "already" if before else "applied" if step else "qualified"
            row = (board.COMMAND, verb, mode, BLACK_MARKET, pawn, speaker, quest, state,
                   str(before or "-"), str(step or "-"), "-" if before else "1",
                   "300", "300", "3", "3", "0", "0", "-", "-", "-", "-")
            return {"state": "hosting", "map": BLACK_MARKET, board.MENU_REPLY: True, board.KEY: board.parse(row)}

        self.bridge.command.side_effect = command
        with self.assertRaisesRegex(party.RuleError, "dialogue_selection_invalid"):
            await native_broker.accept_resident(host, self.bridge, "scout",
                board.menu_target(host.zone_epoch, native_broker.STATION, quest))
        with self.assertRaisesRegex(party.RuleError, "stale_visit"):
            await native_broker.accept_resident(host, self.bridge, "scout", board.menu_target("b" * 32, speaker, quest))
        self.bridge.command.assert_not_awaited()
        with self.assertRaisesRegex(party.RuleError, "predecessor_incomplete"):
            await native_broker.accept_resident(host, self.bridge, "scout", target)
        self.assertFalse(host.stopping)
        self.assertFalse(host.native_checkpoint_unsafe)

        unlocked = True
        result = await native_broker.accept_resident(host, self.bridge, "scout", target)
        self.assertEqual(result, {"effect": "native_quest_changed", "quest_id": quest, "step": 1, "actor": "scout"})
        replay = await native_broker.accept_resident(host, self.bridge, "scout", target)
        self.assertEqual(replay, {"effect": "native_quest_present", "quest_id": quest, "step": 1})
        self.assertEqual(self.bridge.command.await_count, 4)
        host.checkpoint_native.assert_not_awaited()

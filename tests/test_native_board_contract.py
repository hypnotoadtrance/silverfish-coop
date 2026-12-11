import tempfile
import time
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import AsyncMock, Mock, patch

from tools.silverfish import native_board_contract as board, native_broker, native_computer_board, native_dead_drop, native_quest, native_rewards, party, runtime
from tools.silverfish import native_mosby_tape, native_prototype_drill
from tools.silverfish.local_bridge import (
    LocalBridge, LocalCommandInvalidPayload, LocalCommandNotSubmitted, LocalCommandReplyUnavailable,
)
from tools.silverfish.travel import BLACK_MARKET, OBSERVATORY, SCIENTIST_SHOP, SHOPKEEP


EYE = "Clt_Eye_02"
UNREGISTERED_KILL = "Asn_EggHead"
GUID = "19" * 16
PAWN = "Player_FP_C ExactGuest"
BOARD = native_computer_board.BOARDS[SHOPKEEP]
VISIT = "12" * 16


def result(quest, verb, mode, before, expected, *, cash=0, xp=0, guid="-", board_name=BOARD,
           raw_units=1, remaining=0, consumed=None, additional="-", rewards="-", followups=None, area=SHOPKEEP,
           callback=(0, 0)):
    applied = mode == "apply" and expected is not None
    bonus_cash, bonus_xp = callback
    if consumed is None:
        consumed = guid if applied else "-"
    fields = (board.COMMAND, verb, mode, area, PAWN, board_name, quest,
              "already" if expected is None else "applied" if applied else "qualified", "-" if before is None else str(before),
              str(expected) if applied else "-" if before is None else str(before),
              "-" if expected is None else str(expected), "17", str(17 + cash + bonus_cash if applied else 17),
              "3", str(3 + xp + bonus_xp if applied else 3),
              str(cash), str(xp), guid, str(raw_units) if guid != "-" else "-",
              str(remaining) if guid != "-" else "-", consumed, additional, rewards)
    if followups is not None or callback != (0, 0):
        fields = (*fields, followups or "-")
    if callback != (0, 0):
        fields = (*fields, f"{bonus_cash},{bonus_xp}")
    return {"state": "hosting", "map": area, board.KEY: board.parse(fields)}


class ResidentRewardTests(unittest.IsolatedAsyncioTestCase):
    async def test_unconfirmed_xp_reuses_identity_and_preserves_later_rewards(self):
        award = native_rewards.PENDING
        player = {award: 1}
        host = SimpleNamespace(transitioning=False, native_checkpoint_unsafe=False, stopping=False,
                               last_game={"state": "hosting", "map": OBSERVATORY},
                               party={"players": {"guest": player}},
                               native_recipients=lambda: {"guest": {"connected": True, "pawn": PAWN}},
                               control=SimpleNamespace(event=Mock()))
        command = AsyncMock(side_effect=[TimeoutError(), (4, 5, 1), (5, 7, 3)])
        bridge = SimpleNamespace(command=command)
        rewards = native_rewards.ResidentRewards()
        with patch("tools.silverfish.native_inventory.retain_guest_save", new_callable=AsyncMock, return_value=True):
            await rewards.settle(host, bridge)
            rewards.retry_after.clear()
            native_rewards.queue(player, 2)
            await rewards.settle(host, bridge)
            self.assertEqual(player[award], 2)
            await rewards.settle(host, bridge)
        first, retry, later = (call.args for call in command.await_args_list)
        self.assertEqual(first, retry)
        self.assertNotEqual(first[-2], later[-2])
        self.assertEqual((first[-1], later[-1]), ("1", "2"))
        self.assertNotIn(award, player)
        self.assertEqual(rewards.earned, {"guest": 3})
        self.assertFalse(host.stopping)

    def test_native_xp_receipt_confirms_exact_recipient_and_amount(self):
        fields = ("a" * 32, native_rewards.RESIDENT, OBSERVATORY, PAWN, "guest", "b" * 32, "2")
        row = [native_rewards.RESIDENT_REPLY, "1", fields[0], *fields[2:6], "accepted", "", "4", "6", "1", "3"]
        self.assertEqual(native_rewards.parse_resident_reply("\t".join(row) + "\n", fields), (4, 6, 3))
        row[-1] = "7"
        with self.assertRaisesRegex(RuntimeError, "exact increase"):
            native_rewards.parse_resident_reply("\t".join(row) + "\n", fields)

    async def test_rejected_xp_keeps_the_award_queued_without_fencing_the_checkpoint(self):
        player = {native_rewards.PENDING: 1}
        host = SimpleNamespace(transitioning=False, native_checkpoint_unsafe=False, stopping=False,
                               last_game={"state": "hosting", "map": OBSERVATORY},
                               party={"players": {"guest": player}},
                               native_recipients=lambda: {"guest": {"connected": True, "pawn": PAWN}},
                               control=SimpleNamespace(event=Mock()))
        rewards = native_rewards.ResidentRewards()

        async def refuse(*args, **kwargs):
            fields = ("a" * 32, *args)
            reply = (native_rewards.RESIDENT_REPLY, "1", fields[0], *fields[2:6],
                     "error", "stock_quest_xp_scope_unavailable", "0", "0", "0", "0")
            return native_rewards.parse_resident_reply("\t".join(reply) + "\n", fields)

        with patch("tools.silverfish.native_inventory.retain_guest_save", new_callable=AsyncMock, return_value=True):
            await rewards.settle(host, SimpleNamespace(command=refuse))
        self.assertFalse(rewards.active)
        self.assertEqual(player[native_rewards.PENDING], 1)

    def test_guest_xp_projection_preserves_local_balance_and_rejects_extra_credit(self):
        fields = ("a" * 32, native_rewards.PROJECT, "b" * 32, VISIT, OBSERVATORY, "c" * 32, PAWN, "8")
        row = [native_rewards.PROJECT_REPLY, "1", fields[0], *fields[2:], "accepted", "", "3", "5", "6", "8"]
        self.assertEqual(native_rewards.parse_projection_reply("\t".join(row) + "\n", fields), 8)
        row[-4:] = ["2", "2", "9", "9"]
        self.assertEqual(native_rewards.parse_projection_reply("\t".join(row) + "\n", fields), 9)
        row[-3] = "3"
        with self.assertRaisesRegex(RuntimeError, "exact increase"):
            native_rewards.parse_projection_reply("\t".join(row) + "\n", fields)


class DynamicBoardTests(unittest.IsolatedAsyncioTestCase):
    def test_broker_station_receipt_identifies_the_discovered_contract(self):
        station = native_broker.STATION
        quest = "Clct_ECart_02"
        fields = (VISIT, board.BROKER_COMMAND, "turnin", "inspect", PAWN, station, "-")
        header = (board.MENU_REPLY, "1", VISIT, "hosting", BLACK_MARKET, "accepted", "inspected")
        row = (board.COMMAND, "turnin", "inspect", BLACK_MARKET, PAWN, station, quest,
               "qualified", "1", "1", "-10", "17", "17", "3", "3", "0", "1", GUID, "1", "0", "-", "-", "-", "-")
        reply = "\t".join(header) + "\n" + "\t".join(row) + "\n"
        self.assertEqual(runtime.Bridge._local_board_menu_reply(reply, fields)[board.KEY]["quest"], quest)
        for request in ((*fields[:-1], native_broker.QUEST_ID), (*fields[:3], "apply", *fields[4:])):
            with self.assertRaises(LocalCommandReplyUnavailable):
                runtime.Bridge._local_board_menu_reply(reply, request)

    def test_mosby_stock_offer_and_receipt_stay_bound_to_the_scientist(self):
        for quest in ("Clt_Tape_StoneMaze_01", "Clt_DrillHead", "Reverse_Drill"):
            offer = board.menu_target(VISIT, native_broker.MOSBY, quest)
            self.assertEqual(native_broker.offer_selection(offer), (VISIT, native_broker.MOSBY, quest))
            self.assertFalse(native_broker.stock_offer(BLACK_MARKET, native_broker.MOSBY, quest))
            with self.assertRaises(party.RuleError):
                native_broker.offer_selection(board.menu_target(VISIT, native_broker.BROKER, quest))
            fields = (VISIT, board.BROKER_OFFER_COMMAND, "start", "inspect", PAWN, native_broker.MOSBY, quest)
            header = (board.MENU_REPLY, "1", VISIT, "hosting", SCIENTIST_SHOP, "accepted", "inspected")
            row = (board.COMMAND, "start", "inspect", SCIENTIST_SHOP, PAWN, native_broker.MOSBY, quest,
                   "qualified", "-", "-", "1", "17", "17", "3", "3", "0", "0",
                   "-", "-", "-", "-", "-", "-")
            reply = "\t".join(header) + "\n" + "\t".join(row) + "\n"
            proof = runtime.Bridge._local_board_menu_reply(reply, fields)[board.KEY]
            self.assertEqual((proof["board"], proof["quest"], proof["expected_step"]), (native_broker.MOSBY, quest, 1))
            with self.assertRaises(RuntimeError):
                runtime.Bridge._local_board_menu_reply(reply.replace(quest, native_broker.QUEST_ID),
                                                       (*fields[:-1], native_broker.QUEST_ID))

    async def test_simmi_collection_offer_can_start_through_the_stock_board(self):
        host = self.host()
        host.zone_epoch = VISIT
        area = OBSERVATORY
        host.last_game["map"] = area
        stock_board = native_computer_board.BOARDS[area]
        quest = native_computer_board.BRANDY.quest_id
        selected = board.menu_target(VISIT, stock_board, quest)
        bridge = SimpleNamespace()
        with (patch.object(board, "scope", return_value=(area, PAWN, stock_board)),
              patch.object(board, "perform", new_callable=AsyncMock, return_value={"quest_id": quest, "step": 1}) as start):
            accepted = await native_quest.action(host, bridge, "guest", "native-quest-start", selected)
            start.assert_awaited_once_with(host, bridge, "guest", "start", quest, board=stock_board, visit=VISIT)
            self.assertEqual(accepted["step"], 1)
            with self.assertRaisesRegex(party.RuleError, "native_board_contract_requires_authored_board"):
                await native_quest.action(host, bridge, "guest", "native-quest-turnin", selected)

    def test_namespaced_id_preserves_selection_and_followup_delimiters(self):
        quest = "Workshop.Supply-Run"
        self.assertEqual(board.menu_selection(board.menu_target(VISIT, BOARD, quest)), (VISIT, BOARD, quest))
        proof = result(quest, "turnin", "inspect", 1, -10, followups="Workshop.Second-Run:1:0")
        self.assertEqual(proof[board.KEY]["followups"], [
            {"quest_id": "Workshop.Second-Run", "step": 1, "present": False},
        ])
        for invalid in ("None", "-", "Workshop|Other", "Workshop:Other", "Workshop,Other", "A" * 97):
            with self.subTest(invalid=invalid):
                self.assertFalse(board.quest_id(invalid))

    def host(self):
        saved = party.new_party()
        for character in ("host", "guest", "offline"):
            party.add_player(saved, character)
        return SimpleNamespace(
            native_profile=True, native_zones=True, native_guest=True, stopping=False, transitioning=False,
            allowed_maps={SHOPKEEP},
            native_checkpoint_unsafe=False, pending_host_save=False, party=saved,
            board_inventory=board.InventoryReceipts(), zone_epoch=VISIT,
            last_seen=time.monotonic(), last_game={"state": "hosting", "map": SHOPKEEP},
            checkpoint_native=AsyncMock(), checkpoint=Mock(), control=Mock(),
            roles=lambda: {"host": "host", "guest": "guest"},
            native_recipients=lambda: {"guest": {"pawn": PAWN, "connected": True}},
        )

    async def test_scoped_inventory_pages_project_the_deposit_and_reward_once(self):
        host = self.host()
        session = "73" * 16
        host.control.generation = session
        host.authenticated_guest = lambda sender: ("guest-role", "guest") if sender == "sender" else None
        reward_guid, spent = "21" * 16, "58" * 16
        bandage = "/Game/Classes/Items/Item_Bandage.Item_Bandage_C"
        objective = "/Game/Classes/Items/Item_Eye.Item_Eye_C"
        applied = result(EYE, "turnin", "apply", 1, board.COMPLETE, guid=GUID, raw_units=2,
                         remaining=1, consumed=spent, rewards=bandage)[board.KEY]
        rows = [
            (board.INVENTORY_TAG, "reduce", GUID, objective, "2", "(Remaining=1)"),
            (board.INVENTORY_TAG, "receive", reward_guid, bandage, "0", "(Reward=1)"),
        ]
        with self.assertRaises(ValueError):
            board.parse_inventory(rows[1:], applied)
        operations = board.parse_inventory(rows, applied)
        host.board_inventory.record(VISIT, "guest", SHOPKEEP, PAWN, operations)
        host.board_inventory.record(VISIT, "guest", SHOPKEEP, PAWN, operations)
        frame = host.board_inventory.frame(host, "guest", PAWN)
        ticket = frame["ticket"]
        self.assertIsNone(host.board_inventory.frame(host, "offline", PAWN))
        self.assertIsNone(host.board_inventory.frame(host, "guest", "Player_FP_C ReplacedGuest"))
        host.board_inventory.acknowledge(host, "offline", PAWN, ticket)
        self.assertEqual(host.board_inventory.frame(host, "guest", PAWN), frame)
        with self.assertRaises(ValueError):
            host.board_inventory.page(host, "other", "guest", ticket, f"{session}@{VISIT}@0")
        with self.assertRaises(ValueError):
            host.board_inventory.page(host, "sender", "guest", ticket, f"{session}@{VISIT}@2")

        scope = (session, VISIT, SHOPKEEP, PAWN)
        save = "45" * 16
        async def page(action, key, target):
            self.assertEqual(action, board.INVENTORY_PAGE)
            return {board.INVENTORY_KEY: host.board_inventory.page(host, "sender", "guest", key, target)}

        project = AsyncMock(side_effect=[None, TimeoutError(), None])
        client = SimpleNamespace(stock_interaction_scope=lambda: scope, last_game={"save_scope": save},
                                 gameplay_action=page, bridge=SimpleNamespace(command=project),
                                 invite={"character_id": "guest"}, gameplay={board.INVENTORY_KEY: frame},
                                 control=Mock(), guest_ui=Mock())
        inventory = board.GuestInventoryReceipts(client)
        await inventory.poll(True)
        await inventory.poll(True)
        self.assertIsNone(inventory.acknowledge())
        inventory.next_attempt = 0.
        await inventory.poll(True)
        await inventory.poll(True)
        self.assertEqual(inventory.acknowledge(), ticket)
        host.board_inventory.acknowledge(host, "guest", PAWN, ticket)
        with self.assertRaises(ValueError):
            host.board_inventory.page(host, "sender", "guest", ticket, f"{session}@{VISIT}@0")
        self.assertNotEqual(host.board_inventory.frame(host, "guest", PAWN)["ticket"], ticket)
        self.assertEqual(inventory.acknowledge(), ticket)  # A lost ACK can be sent again without replaying the item.
        debit, attempted, retry = (call.args[6:] for call in project.await_args_list)
        self.assertEqual(debit, ("reduce", GUID, objective, "1", "2", "(Remaining=1)"))
        self.assertEqual(attempted, ("receive", reward_guid, bandage, "1", "0", "(Reward=1)"))
        self.assertEqual(retry, attempted)
        client.guest_ui.queue_stock_inventory.assert_called_once_with(client)

    async def test_dead_drop_delivery_restarts_when_the_guest_save_changes_during_projection(self):
        session, save, replacement = ("73" * 16, "45" * 16, "67" * 16)
        scope = session, VISIT, BLACK_MARKET, PAWN
        ticket, reward = "32" * 16, "21" * 16
        bag = native_dead_drop.CROSSROADS_DROP.class_path
        armor = "/Game/Classes/Items/WorkshopArmor.WorkshopArmor_C"
        rows = [["remove", GUID, bag, 0, "-"], ["receive", reward, armor, 0, "(Ammo=0)"]]
        frame = {"ticket": ticket, "count": len(rows), "epoch": VISIT, "character": "guest", "map": BLACK_MARKET}

        for changed_page in range(len(rows)):
            with self.subTest(changed_page=changed_page):
                async def page(action, requested, target):
                    self.assertEqual((action, requested), (board.INVENTORY_PAGE, ticket))
                    index = int(target.rsplit("@", 1)[1])
                    return {board.INVENTORY_KEY: {"ticket": ticket, "index": index, "row": rows[index]}}

                async def project(*args, **options):
                    if args[4] == save and args[7] == rows[changed_page][1]:
                        client.last_game["save_scope"] = replacement

                command = AsyncMock(side_effect=project)
                client = SimpleNamespace(stock_interaction_scope=lambda: scope, last_game={"save_scope": save},
                                         gameplay_action=page, bridge=SimpleNamespace(command=command),
                                         invite={"character_id": "guest"}, gameplay={board.INVENTORY_KEY: frame},
                                         control=Mock(), guest_ui=Mock())
                inventory = board.GuestInventoryReceipts(client)
                for _ in range(changed_page + 1):
                    await inventory.poll(True)

                self.assertIsNone(inventory.acknowledge())
                client.guest_ui.queue_stock_inventory.assert_not_called()
                await inventory.poll(True)
                self.assertIsNone(inventory.acknowledge())
                await inventory.poll(True)
                self.assertEqual(inventory.acknowledge(), ticket)
                self.assertEqual([(call.args[4], call.args[6], call.args[7]) for call in command.await_args_list],
                                 [(save, row[0], row[1]) for row in rows[:changed_page + 1]] +
                                 [(replacement, row[0], row[1]) for row in rows])
                client.guest_ui.queue_stock_inventory.assert_called_once_with(client)

    async def test_scientist_board_uses_the_same_loss_recovery_for_both_stock_rewards(self):
        source = native_mosby_tape.BOARD
        cases = ((native_mosby_tape.MOSBY_QUEST, native_mosby_tape.READINGS_CLASS, native_mosby_tape.ARMOR_CLASS, 7500),
                 (native_prototype_drill.QUEST_ID, "/Game/Classes/Items/Artifacts/Art_DrillHead.Art_DrillHead_C",
                  native_prototype_drill.ARMOR_CLASS, 10000))
        for quest, objective, armor, cash in cases:
            with self.subTest(quest=quest):
                host = self.host()
                host.resident_native_host = True
                host.allowed_maps = {SCIENTIST_SHOP}
                host.last_game["map"] = SCIENTIST_SHOP
                inspected = result(quest, "turnin", "inspect", 2, -10, cash=cash, xp=3, guid=GUID,
                                   board_name=source, raw_units=0, rewards=armor, area=SCIENTIST_SHOP)
                ack = (board.MENU_REPLY, "1", VISIT, "hosting", SCIENTIST_SHOP, "accepted", "applied")
                receipt = (board.COMMAND, "turnin", "apply", SCIENTIST_SHOP, PAWN, source, quest, "applied",
                           "2", "-10", "-10", "17", str(17 + cash), "3", "6", str(cash), "3",
                           GUID, "0", "0", GUID, "-", armor, "-")
                reward_guid = "72" * 16
                debit = (board.INVENTORY_TAG, "remove", GUID, objective, "0", "-")
                grant = (board.INVENTORY_TAG, "receive", reward_guid, armor, "0", "(Ammo=0)")
                request = (VISIT, board.COMMAND, "turnin", "recover", PAWN, source, quest, "2", "-10", "0")
                raw = "\n".join("\t".join(row) for row in (ack, receipt, debit, grant)) + "\n"
                applied = runtime.Bridge._local_board_menu_reply(raw, request)
                with self.assertRaises(RuntimeError):
                    wrong_reward = raw.replace(f"{armor}\t0\t(Ammo=0)", f"{objective}\t0\t(Ammo=0)")
                    runtime.Bridge._local_board_menu_reply(wrong_reward, request)
                already = result(quest, "turnin", "inspect", -10, None, board_name=source, area=SCIENTIST_SHOP)
                bridge = SimpleNamespace(command=AsyncMock(side_effect=[inspected, applied, already]))
                target = board.menu_target(VISIT, source, quest)
                with patch.object(board.native_inventory, "retain_guest_save", new_callable=AsyncMock, return_value=True):
                    await native_quest.action(host, bridge, "guest", "native-quest-turnin", target)
                    frame = host.board_inventory.frame(host, "guest", PAWN)
                    self.assertEqual(frame["count"], 2)
                    self.assertIsNone(host.board_inventory.frame(host, "offline", PAWN))
                    repeated = await native_quest.action(host, bridge, "guest", "native-quest-turnin", target)
                    self.assertEqual(repeated["effect"], "native_quest_already_settled")
                self.assertEqual(host.board_inventory.frame(host, "guest", PAWN), frame)
                host.board_inventory.acknowledge(host, "guest", PAWN, frame["ticket"])
                self.assertIsNone(host.board_inventory.frame(host, "guest", PAWN))

    async def test_unregistered_collection_uses_selected_stock_recipe_then_replays_once(self):
        self.assertNotIn(EYE, native_computer_board.CONTRACTS)
        host = self.host()
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[
            result(EYE, "start", "inspect", None, 1),
            result(EYE, "start", "apply", None, 1),
            result(EYE, "turnin", "inspect", 1, -10, cash=801, xp=1, guid=GUID),
            result(EYE, "turnin", "apply", 1, -10, cash=801, xp=1, guid=GUID),
            result(EYE, "turnin", "inspect", board.COMPLETE, None),
        ]))
        started = await native_quest.action(host, bridge, "guest", "native-quest-start", EYE)
        self.assertEqual(started, {"effect": "native_quest_changed", "quest_id": EYE, "step": 1, "actor": "guest"})
        with patch.object(board.native_inventory, "retain_guest_save", new_callable=AsyncMock) as retain:
            retain.return_value = True
            paid = await native_quest.action(host, bridge, "guest", "native-quest-turnin", EYE)
            replay = await native_quest.action(host, bridge, "guest", "native-quest-turnin", EYE)
            retain.assert_awaited_once_with(host, bridge, "guest", PAWN)
        self.assertEqual((paid["step"], paid["cash"], paid["wallet"], paid["consumed_guid"], paid["objective_owner"]),
                         (-10, 801, 818, GUID, "guest"))
        self.assertEqual(paid["recipients"], ["guest", "host"])
        self.assertEqual(replay, {**paid, "effect": "native_quest_already_settled"})
        self.assertEqual(host.party["players"]["guest"][native_rewards.PENDING], 1)
        self.assertEqual(host.party["players"]["host"]["quest_xp"], 1)
        self.assertNotIn(native_rewards.PENDING, host.party["players"]["offline"])
        self.assertEqual(host.party["economy"]["wallet"], 818)
        self.assertIs(host.pending_host_save, False)
        self.assertFalse(host.native_checkpoint_unsafe)
        self.assertEqual(bridge.command.await_count, 5)
        host.checkpoint_native.assert_not_awaited()
        host.checkpoint.assert_not_called()

    async def test_board_callback_bonus_settles_with_stock_payout_and_replays_once(self):
        host = self.host()
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[
            result(EYE, "turnin", "inspect", 2, board.COMPLETE, cash=100, xp=1),
            result(EYE, "turnin", "apply", 2, board.COMPLETE, cash=100, xp=1, callback=(23, 2)),
            result(EYE, "turnin", "inspect", board.COMPLETE, None),
        ]))
        paid = await board.perform(host, bridge, "guest", "turnin", EYE)
        replay = await board.perform(host, bridge, "guest", "turnin", EYE)
        self.assertEqual((paid["step"], paid["cash"], paid["xp"], paid["wallet"]),
                         (board.COMPLETE, 123, 3, 140))
        self.assertEqual(replay, {**paid, "effect": "native_quest_already_settled"})
        self.assertEqual(host.party["economy"]["wallet"], 140)
        self.assertEqual(host.party["players"]["guest"][native_rewards.PENDING], 3)
        self.assertEqual(host.party["players"]["host"]["quest_xp"], 3)
        self.assertFalse(host.stopping or host.native_checkpoint_unsafe)
        self.assertEqual(bridge.command.await_count, 3)
        host.checkpoint_native.assert_not_awaited()

    async def test_board_callback_fee_can_exceed_the_stock_payout_without_replaying(self):
        host = self.host()
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[
            result(EYE, "turnin", "inspect", 2, board.COMPLETE, cash=100, xp=1),
            result(EYE, "turnin", "apply", 2, board.COMPLETE, cash=100, xp=1, callback=(-112, 2)),
            result(EYE, "turnin", "inspect", board.COMPLETE, None),
        ]))
        paid = await board.perform(host, bridge, "guest", "turnin", EYE)
        replay = await board.perform(host, bridge, "guest", "turnin", EYE)
        self.assertEqual((paid["cash"], paid["xp"], paid["wallet"]), (-12, 3, 5))
        self.assertEqual(host.party["economy"]["wallet"], 5)
        self.assertEqual(replay, {**paid, "effect": "native_quest_already_settled"})
        self.assertFalse(host.stopping or host.native_checkpoint_unsafe)
        host.checkpoint_native.assert_not_awaited()

    def test_board_callback_bonus_requires_an_applied_turnin_and_exact_balances(self):
        for verb, mode in (("turnin", "inspect"), ("start", "apply")):
            with self.subTest(verb=verb, mode=mode):
                with self.assertRaisesRegex(ValueError, "board callback reward"):
                    result(EYE, verb, mode, 2 if verb == "turnin" else None,
                           board.COMPLETE if verb == "turnin" else 1, callback=(23, 2))
        before = result(EYE, "turnin", "inspect", 2, board.COMPLETE, cash=100, xp=1)[board.KEY]
        applied = result(EYE, "turnin", "apply", 2, board.COMPLETE, cash=100, xp=1, callback=(23, 2))[board.KEY]
        with self.assertRaisesRegex(RuntimeError, "did not reconcile cash and XP"):
            board._receipt("guest", before, {**applied, "cash_after": applied["cash_after"] + 1})
        with self.assertRaisesRegex(RuntimeError, "differs from its inspected recipe"):
            board._receipt("guest", before, {**applied, "cash": applied["cash"] + 1})
        with self.assertRaisesRegex(ValueError, "Invalid board callback reward totals"):
            result(EYE, "turnin", "apply", 2, board.COMPLETE, cash=100, xp=1, callback=(-118, 2))

    async def test_black_market_turnin_checks_the_live_dead_drop_before_returning_a_retained_receipt(self):
        host = self.host()
        host.resident_native_host = True
        host.zone_epoch = VISIT
        host.allowed_maps = {BLACK_MARKET}
        host.last_game["map"] = BLACK_MARKET
        market_board = native_computer_board.BOARDS[BLACK_MARKET]
        quest = native_computer_board.DEAD_DROP.quest_id
        host.party["native_quests"] = {quest: {
            "quest_id": quest, "step": board.COMPLETE, "consumed_guid": "18" * 16, "wallet": 17,
        }}
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[
            result(quest, "turnin", "inspect", 1, board.COMPLETE, cash=300, xp=1, guid=GUID,
                   board_name=market_board, area=BLACK_MARKET),
            result(quest, "turnin", "apply", 1, board.COMPLETE, cash=300, xp=1, guid=GUID,
                   board_name=market_board, area=BLACK_MARKET),
            result(quest, "turnin", "inspect", board.COMPLETE, None, board_name=market_board, area=BLACK_MARKET),
        ]))
        target = board.menu_target(VISIT, market_board, quest)
        with patch.object(board.native_inventory, "retain_guest_save", return_value=True) as retain:
            paid = await native_quest.action(host, bridge, "guest", "native-quest-turnin", target)
            repeat = await native_quest.action(host, bridge, "guest", "native-quest-turnin", target)
            retain.assert_awaited_once_with(host, bridge, "guest", PAWN)
        self.assertEqual((paid["effect"], paid["consumed_guid"], paid["wallet"]),
                         ("native_quest_changed", GUID, 317))
        self.assertEqual(repeat, {**paid, "effect": "native_quest_already_settled"})
        self.assertEqual(host.party["players"]["host"]["quest_xp"], 1)
        self.assertEqual(host.party["players"]["guest"]["quest_xp"], 1)
        self.assertEqual([call.args[2] for call in bridge.command.await_args_list], ["inspect", "apply", "inspect"])
        host.checkpoint_native.assert_not_awaited()
        host.checkpoint.assert_not_called()

    async def test_fresh_dialogue_turnin_can_redeem_a_reactivated_quest(self):
        host = self.host()
        speaker = f"NPC_Guide_C {SHOPKEEP}.{SHOPKEEP.rsplit('/', 1)[-1]}:PersistentLevel.NPC_Guide_C_1"
        host.party.setdefault("native_quests", {})[EYE] = {"step": board.COMPLETE, "wallet": 17}
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[
            result(EYE, "turnin", "inspect", 2, board.COMPLETE, cash=100, xp=1, board_name=speaker),
            result(EYE, "turnin", "apply", 2, board.COMPLETE, cash=100, xp=1, board_name=speaker),
        ]))
        receipt = await board.perform(host, bridge, "guest", "turnin", EYE, board=speaker, command=board.DIALOGUE_COMMAND)
        self.assertEqual((receipt["effect"], receipt["step"], receipt["wallet"]),
                         ("native_quest_changed", board.COMPLETE, 117))
        self.assertEqual([call.args[2] for call in bridge.command.await_args_list], ["inspect", "apply"])
        self.assertEqual(host.party["players"]["host"]["quest_xp"], 1)
        host.checkpoint_native.assert_not_awaited()

    async def test_lost_dialogue_turnin_reply_retries_with_the_original_shared_reward(self):
        from uuid import UUID
        from tools.silverfish import native_inventory_layout, native_stock_quest_journal as journal

        host = self.host()
        session, save = "7a" * 16, "7b" * 16
        host.control.generation = session
        host.last_game["save_scope"] = save
        host.resident_native_host = True
        host.authenticated_guest = lambda sender: ("guest", "guest") if sender == "sender" else None
        host.stock_quest_journal = journal.HostView()
        room = "/CommunityMaps/Workshop-Room.Workshop:PersistentLevel"
        speaker = f"stream:NPC_Guide_C {room}.NPC_Guide_C_1"
        quest = "Workshop.Supply-Run"
        inspected = result(quest, "turnin", "inspect", 2, board.COMPLETE, cash=100, xp=1, board_name=speaker)
        inspected[board.MENU_REPLY] = True
        native_paid = result(quest, "turnin", "apply", 2, board.COMPLETE, cash=100, xp=1, board_name=speaker)
        unavailable = LocalCommandReplyUnavailable("native reply not available")
        bridge = SimpleNamespace(local_bridge=object(), command=AsyncMock(side_effect=[
            inspected, TimeoutError(), unavailable, unavailable, {**native_paid, "native_wallet": 117},
            inspected, native_paid,
        ]))

        record = journal.DialogueTurnIn((session, VISIT, save, SHOPKEEP, PAWN), 11, f"{speaker}|{quest}")
        relay = native_inventory_layout.GuestPersonalActions()

        async def send(action, operation, target):
            self.assertEqual(action, record.action)
            return await board.dialogue_turnin(host, bridge, "sender", "guest", operation, target)

        namespace = UUID(int=7)
        guest = SimpleNamespace(
            last_game={"native_resident_guest_status": True, "save_scope": save},
            stock_interaction_scope=lambda: (session, VISIT, SHOPKEEP, PAWN),
            invite={"character_id": "guest"}, control=Mock(),
            stock_quest_journal=SimpleNamespace(applied=True),
            bridge=SimpleNamespace(input_namespace=namespace), gameplay_action=AsyncMock(side_effect=send),
        )
        self.assertTrue(await relay._send(guest, record))
        pending = host.pending_board_contract
        self.assertIsNotNone(pending)
        await board.reconcile(host, bridge)
        self.assertIsNone(host.pending_board_contract)
        self.assertFalse(await relay._send(guest, record))
        operation = record.operation(namespace)
        self.assertEqual(guest.gameplay_action.await_args_list[0], guest.gameplay_action.await_args_list[1])
        replay = await send(record.action, operation, record.target)
        self.assertTrue(record.verifies(replay[record.result_key], "guest", operation))
        self.assertEqual((replay["cash"], replay["xp"], replay["wallet"]), (100, 1, 117))
        self.assertEqual(host.party["players"]["guest"]["quest_xp"], 1)

        reactivated = journal.DialogueTurnIn(record.scope, record.sequence + 1, record.body)
        with self.assertRaisesRegex(party.RuleError, "operation_id_conflict"):
            await send(record.action, operation, reactivated.target)
        self.assertEqual(bridge.command.await_count, 5)
        self.assertFalse(await relay._send(guest, reactivated))
        self.assertEqual(host.party["players"]["guest"]["quest_xp"], 2)
        calls = bridge.command.await_args_list
        self.assertEqual([call.args[2] for call in calls],
                         ["inspect", "apply", "recover", "recover", "recover", "inspect", "apply"])
        self.assertEqual({call.kwargs["command_id"] for call in calls[1:5]}, {pending.command_id})
        self.assertFalse(host.native_checkpoint_unsafe or host.stopping)
        host.checkpoint_native.assert_not_awaited()

    def test_board_receipt_counts_repeated_reward_classes_by_distinct_item(self):
        reward = "/Game/Classes/Items/Item_Bandage.Item_Bandage_C"
        proof = result("RepeatedReward", "turnin", "apply", 2, board.COMPLETE,
                       rewards=f"{reward},{reward}")[board.KEY]
        self.assertEqual(proof["item_rewards"], [reward, reward])
        rows = [(board.INVENTORY_TAG, "receive", guid * 32, reward, "0", "(Reward=1)") for guid in ("A", "B", "C")]
        self.assertEqual([item[1] for item in board.parse_inventory(rows[:2], proof)], ["A" * 32, "B" * 32])
        merged = (board.INVENTORY_TAG, "receive", "D" * 32, reward, "2", "(Reward=2)")
        self.assertEqual(board.parse_inventory([merged], proof), [("receive", "D" * 32, reward, 0, "(Reward=2)")])
        for wrong in (rows[:1], rows, [rows[0], rows[0]], [*rows[:1], merged]):
            with self.assertRaises(ValueError):
                board.parse_inventory(wrong, proof)

    async def test_reward_only_contract_retains_the_guest_and_checks_live_receipt(self):
        quest = "WorkshopReward"
        reward = "/FrontierPack/Items/Waterskin.Waterskin_C"
        host = self.host()
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[
            result(quest, "turnin", "inspect", 2, -10, cash=500, xp=1, rewards=reward),
            result(quest, "turnin", "apply", 2, -10, cash=500, xp=1, rewards=reward),
        ]))
        with patch.object(board.native_inventory, "retain_guest_save", new_callable=AsyncMock, return_value=True) as retain:
            paid = await board.perform(host, bridge, "guest", "turnin", quest)
        retain.assert_awaited_once_with(host, bridge, "guest", PAWN)
        self.assertEqual(bridge.command.await_args.args[-1], reward)
        self.assertEqual((paid["item_rewards"], paid["item_reward_owner"]), ([reward], "guest"))
        self.assertEqual(paid["recipients"], ["guest", "host"])
        self.assertFalse(host.pending_host_save or host.native_checkpoint_unsafe)
        host.checkpoint_native.assert_not_awaited()
        invalid = result(quest, "turnin", "apply", 2, -10, rewards=reward)[board.KEY]
        before = result(quest, "turnin", "inspect", 2, -10)[board.KEY]
        with self.assertRaisesRegex(RuntimeError, "inspected item rewards"):
            board._receipt("guest", before, invalid)

    async def test_prepared_bounty_cannot_settle_after_the_guest_disconnects(self):
        host = self.host()
        guest = {"pawn": PAWN, "connected": True}
        host.native_recipients = lambda: {"guest": guest}
        quest, reward = "WorkshopReward", "/FrontierPack/Items/Waterskin.Waterskin_C"
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[
            result(quest, "turnin", "inspect", 2, -10, cash=500, xp=1, rewards=reward),
            result(quest, "turnin", "apply", 2, -10, cash=500, xp=1, rewards=reward),
        ]))

        async def retain(*args):
            guest["connected"] = False
            return True

        with patch.object(board.native_inventory, "retain_guest_save", side_effect=retain):
            with self.assertRaisesRegex(party.RuleError, "native_board_interactor_unavailable"):
                await board.perform(host, bridge, "guest", "turnin", quest, visit=VISIT)

        self.assertEqual([request.args[2] for request in bridge.command.await_args_list], ["inspect"])
        self.assertFalse(host.transitioning or host.stopping or host.native_checkpoint_unsafe)
        self.assertEqual(host.party.get("native_quests", {}), {})
        host.checkpoint_native.assert_not_awaited()

    async def test_multiple_objectives_bind_every_debit_and_pay_once(self):
        armor = "Clct_Armor_Simmi"
        helmet, split = "34" * 16, "23" * 16
        inspected = f"{helmet}:0:0:-"
        applied = f"{helmet}:0:0:{helmet}"
        host = self.host()
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[
            result(armor, "turnin", "inspect", 1, -10, cash=8000, xp=1, guid=GUID,
                   raw_units=2, remaining=1, additional=inspected.replace(":0:0:", ":-1:0:")),
            result(armor, "turnin", "apply", 1, -10, cash=8000, xp=1, guid=GUID,
                   raw_units=2, remaining=1, consumed=split, additional=applied.replace(":0:0:", ":-1:0:")),
            result(armor, "turnin", "inspect", board.COMPLETE, None),
        ]))
        with patch.object(board.native_inventory, "retain_guest_save", return_value=True) as retain:
            paid = await board.perform(host, bridge, "guest", "turnin", armor)
            retain.assert_awaited_once()
        self.assertTrue(bridge.command.await_args.args[-1].endswith(f"|{helmet}:-1:0"))
        self.assertEqual([(row["objective_guid"], row["objective_units_remaining"], row["consumed_guid"])
                          for row in paid["objective_deposits"]], [(GUID, 1, split), (helmet, 0, helmet)])
        self.assertEqual((paid["cash"], paid["wallet"]), (8000, 8017))
        self.assertEqual((await board.perform(host, bridge, "guest", "turnin", armor))["effect"],
                         "native_quest_already_settled")
        self.assertEqual(bridge.command.await_count, 3)

    def test_invalid_additional_objectives_are_rejected(self):
        with self.assertRaisesRegex(ValueError, "Unqualified additional"):
            result(EYE, "turnin", "inspect", 1, -10, guid=GUID, additional=f"{GUID}:1:0:-")
        with self.assertRaisesRegex(ValueError, "Unexpected additional"):
            result(EYE, "start", "inspect", None, 1, additional=f"{GUID}:1:0:-")

    async def test_stock_quest_followups_are_bound_to_the_turnin_and_replay(self):
        next_quests = "NewQuest:1:0,ExistingQuest:-10:1"
        before = result(EYE, "turnin", "inspect", 2, -10, cash=801, followups=next_quests)
        applied = result(EYE, "turnin", "apply", 2, -10, cash=801, followups=next_quests)
        host = self.host()
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[
            before, applied, result(EYE, "turnin", "inspect", board.COMPLETE, None),
        ]))
        paid = await board.perform(host, bridge, "guest", "turnin", EYE)
        self.assertTrue(bridge.command.await_args.args[-1].endswith(f"|followups={next_quests}"))
        self.assertEqual(paid["followups"], [
            {"quest_id": "NewQuest", "step": 1, "present": False},
            {"quest_id": "ExistingQuest", "step": -10, "present": True},
        ])
        replay = await board.perform(host, bridge, "guest", "turnin", EYE)
        self.assertEqual(replay, {**paid, "effect": "native_quest_already_settled"})
        self.assertEqual(bridge.command.await_count, 3)
        host.checkpoint_native.assert_not_awaited()
        wrong = result(EYE, "turnin", "apply", 2, -10, cash=801, followups="OtherQuest:1:0")[board.KEY]
        with self.assertRaisesRegex(RuntimeError, "inspected follow-ups"):
            board._receipt("guest", before[board.KEY], wrong)
        for invalid in (f"{EYE}:1:0", "NewQuest:01:0", "NewQuest:0:0", "None:1:0",
                        "NewQuest:1:0,NewQuest:2:1", "NewQuest:1:2"):
            with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                result(EYE, "turnin", "inspect", 2, -10, followups=invalid)

    async def test_mounted_followup_proofs_bind_table_paths_and_reach_the_bridge(self):
        source = "/Content-Pack/Quest-Data/Followups.Market-Followups"
        entries = ",".join(f"MountedQuestFollowup_{index:02}:1:0:{source}" for index in range(board.MAX_FOLLOWUPS))
        before = result(EYE, "turnin", "inspect", 2, -10, followups=entries)[board.KEY]
        applied = result(EYE, "turnin", "apply", 2, -10, followups=entries)[board.KEY]
        self.assertEqual(board._receipt("guest", before, applied)["followups"][0], {
            "quest_id": "MountedQuestFollowup_00", "step": 1, "present": False, "template": source,
        })
        changed = entries.replace(source, source + "Replacement", 1)
        with self.assertRaisesRegex(RuntimeError, "inspected follow-ups"):
            board._receipt("guest", before, result(EYE, "turnin", "apply", 2, -10, followups=changed)[board.KEY])
        for invalid in (f"Next:1:1:{source}", "Next:1:0:/ContentPack/Invalid", f"Next:1:0:{source}:extra"):
            with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                result(EYE, "turnin", "inspect", 2, -10, followups=invalid)

        arguments = board.apply_arguments(before)
        self.assertGreater(len(arguments[2]), 1024)
        self.assertTrue(arguments[2].endswith("|followups=" + entries))
        bridge = runtime.Bridge(Path("unused"), None)
        bridge.local_bridge = SimpleNamespace(command=AsyncMock(side_effect=RuntimeError("received by native bridge")))
        with self.assertRaisesRegex(RuntimeError, "received by native bridge"):
            await bridge.command(board.COMMAND, "turnin", "apply", PAWN, BOARD, EYE, *arguments)
        bridge.local_bridge.command.assert_awaited_once()

    def test_largest_supported_objective_receipt_survives_parsing(self):
        deposited = ",".join(f"{index:032X}:2147483647:2147483646:{index + 100:032X}"
                             for index in range(1, board.MAX_OBJECTIVES))
        self.assertGreater(len(deposited), 1200)
        proof = result(EYE, "turnin", "apply", 1, -10, guid=GUID, additional=deposited)
        self.assertEqual(len(proof[board.KEY]["additional_deposits"]), board.MAX_OBJECTIVES - 1)

    async def test_selected_board_cannot_be_substituted_by_another_board_in_the_same_map(self):
        host = self.host()
        host.zone_epoch = VISIT
        second = BOARD.removesuffix("_1") + "_2"
        bridge = SimpleNamespace(command=AsyncMock())
        selection = board.menu_target(VISIT, second, EYE)

        specialist = native_computer_board.MOLASSES.quest_id
        specialist_selection = board.menu_target(VISIT, second, specialist)
        with self.assertRaisesRegex(party.RuleError, "native_board_contract_requires_authored_board"):
            await native_quest.action(host, bridge, "guest", "native-quest-turnin", specialist_selection)
        bridge.command.assert_not_awaited()
        bridge.command.side_effect = (
            result(specialist, "start", "inspect", None, 1, board_name=second),
            result(specialist, "start", "apply", None, 1, board_name=second),
        )
        started = await native_quest.action(host, bridge, "guest", "native-quest-start", specialist_selection)
        self.assertEqual(started["step"], 1)
        self.assertEqual([call.args[4] for call in bridge.command.await_args_list], [second, second])
        bridge.command.reset_mock()
        bridge.command.side_effect = None

        with self.assertRaisesRegex(party.RuleError, "native_board_contract_stale_visit"):
            await native_quest.action(
                host, bridge, "guest", "native-quest-start", board.menu_target("34" * 16, BOARD, EYE))
        bridge.command.assert_not_awaited()

        bridge.command.return_value = result(EYE, "start", "inspect", None, 1, board_name=BOARD)
        with self.assertRaisesRegex(RuntimeError, "did not identify the current actor and board"):
            await native_quest.action(host, bridge, "guest", "native-quest-start", selection)
        bridge.command.assert_awaited_once_with(board.COMMAND, "start", "inspect", PAWN, second, EYE, timeout=5)
        self.assertEqual(set(host.party["native_quests"]), {specialist})
        self.assertFalse(host.pending_host_save or host.native_checkpoint_unsafe)

        bridge.command.reset_mock()
        bridge.command.side_effect = (
            result(EYE, "start", "inspect", None, 1, board_name=second),
            result(EYE, "start", "apply", None, 1, board_name=second),
        )
        started = await native_quest.action(host, bridge, "guest", "native-quest-start", selection)
        self.assertEqual(started["step"], 1)
        self.assertEqual([call.args[4] for call in bridge.command.await_args_list], [second, second])

    async def test_current_board_visit_is_rechecked_after_awaiting_inspection(self):
        host = self.host()
        host.zone_epoch = VISIT

        async def inspect(*_arguments, **_options):
            host.zone_epoch = "34" * 16
            return result(EYE, "start", "inspect", None, 1)

        bridge = SimpleNamespace(command=AsyncMock(side_effect=inspect))
        with self.assertRaisesRegex(party.RuleError, "native_board_contract_stale_visit"):
            await native_quest.action(
                host, bridge, "guest", "native-quest-start", board.menu_target(VISIT, BOARD, EYE))
        self.assertEqual(bridge.command.await_count, 1)
        self.assertFalse(host.native_checkpoint_unsafe or host.stopping)
        self.assertEqual(host.party.get("native_quests", {}), {})

    async def test_stock_terminal_without_deposit_uses_native_progress_and_no_retention(self):
        host = self.host()
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[
            RuntimeError("stock_board_contract_objective_not_complete"),
            result(UNREGISTERED_KILL, "turnin", "inspect", 2, -10, cash=3000, xp=1),
            result(UNREGISTERED_KILL, "turnin", "apply", 2, -10, cash=3000, xp=1),
        ]))
        with patch.object(board.native_inventory, "retain_guest_save", new_callable=AsyncMock) as retain:
            with self.assertRaisesRegex(party.RuleError, "objective_not_complete"):
                await board.perform(host, bridge, "guest", "turnin", UNREGISTERED_KILL)
            self.assertFalse(host.pending_host_save)
            paid = await board.perform(host, bridge, "guest", "turnin", UNREGISTERED_KILL)
            retain.assert_not_awaited()
        self.assertEqual((paid["step"], paid["cash"]), (-10, 3000))
        self.assertNotIn("consumed_guid", paid)
        self.assertIs(host.pending_host_save, False)
        host.checkpoint_native.assert_not_awaited()

    async def test_unchanged_receipt_can_report_concurrent_stock_completion(self):
        host = self.host()
        already = result(UNREGISTERED_KILL, "turnin", "apply", -10, -10)
        already[board.KEY].update(state="already", expected_step=None, cash_before=50, cash_after=50)
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[
            result(UNREGISTERED_KILL, "turnin", "inspect", 2, -10, cash=3000, xp=1),
            already,
        ]))
        reply = await board.perform(host, bridge, "guest", "turnin", UNREGISTERED_KILL)
        self.assertEqual(reply, {"effect": "native_quest_present", "quest_id": UNREGISTERED_KILL, "step": -10})
        self.assertEqual(host.party.get("native_quests", {}), {})
        self.assertFalse(host.native_checkpoint_unsafe or host.stopping or host.transitioning)
        host.checkpoint_native.assert_not_awaited()

    async def test_refusal_can_retry_and_settle_against_the_current_wallet(self):
        host = self.host()
        inspected = result(UNREGISTERED_KILL, "turnin", "inspect", 2, -10, cash=3000, xp=1)
        paid = result(UNREGISTERED_KILL, "turnin", "apply", 2, -10, cash=3000, xp=1)
        paid[board.KEY].update(cash_before=25, cash_after=3025, xp_before=7, xp_after=8)
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[
            inspected, RuntimeError("stock_board_contract_inspection_changed"), inspected, paid,
        ]))
        with self.assertRaisesRegex(party.RuleError, "inspection_changed"):
            await board.perform(host, bridge, "guest", "turnin", UNREGISTERED_KILL)
        self.assertEqual(host.party.get("native_quests", {}), {})
        self.assertFalse(host.native_checkpoint_unsafe or host.stopping or host.transitioning)
        reply = await board.perform(host, bridge, "guest", "turnin", UNREGISTERED_KILL)
        self.assertEqual((reply["wallet"], reply["cash"], reply["xp"]), (3025, 3000, 1))
        self.assertEqual(host.party["economy"]["wallet"], 3025)
        host.checkpoint_native.assert_not_awaited()

    async def test_unsubmitted_dead_drop_turnin_keeps_session_open_and_can_be_retried(self):
        for refused_before_queue in (True, False):
            with self.subTest(refused_before_queue=refused_before_queue):
                host = self.host()
                host.resident_native_host = True
                host.zone_epoch = VISIT
                host.allowed_maps = {BLACK_MARKET}
                host.last_game["map"] = BLACK_MARKET
                market_board = native_computer_board.BOARDS[BLACK_MARKET]
                quest = native_computer_board.DEAD_DROP.quest_id
                selected = board.menu_target(VISIT, market_board, quest)
                recipe = dict(cash=300, xp=1, guid=GUID, board_name=market_board, area=BLACK_MARKET)
                inspected = result(quest, "turnin", "inspect", 1, board.COMPLETE, **recipe)
                paid = result(quest, "turnin", "apply", 1, board.COMPLETE, **recipe)
                already = result(quest, "turnin", "inspect", board.COMPLETE, None,
                                 board_name=market_board, area=BLACK_MARKET)
                library = Mock()
                library.SilverfishBridgeSubmitV1.return_value = 0 if refused_before_queue else 19
                library.SilverfishBridgeWaitV1.return_value = -2
                mailbox = LocalBridge(library)

                async def command(*fields, timeout):
                    mode = fields[2]
                    if mode == "apply" and not rejected:
                        return await mailbox.command("\t".join(fields).encode(), timeout)
                    if mode == "apply":
                        return paid
                    return already if completed else inspected

                rejected = completed = False
                bridge = SimpleNamespace(command=AsyncMock(side_effect=command))
                with patch.object(board.native_inventory, "retain_guest_save", new=AsyncMock(return_value=True)):
                    with self.assertRaisesRegex(party.RuleError, "native_board_bridge_busy"):
                        await native_quest.action(host, bridge, "guest", "native-quest-turnin", selected)
                    self.assertEqual(host.party.get("native_quests", {}), {})
                    self.assertFalse(host.native_checkpoint_unsafe or host.stopping or host.transitioning)
                    rejected = True
                    receipt = await native_quest.action(host, bridge, "guest", "native-quest-turnin", selected)
                    completed = True
                    replay = await native_quest.action(host, bridge, "guest", "native-quest-turnin", selected)

                self.assertEqual((receipt["cash"], receipt["xp"], receipt["consumed_guid"]), (300, 1, GUID))
                self.assertEqual(host.party["economy"]["wallet"], 317)
                self.assertEqual(host.party["players"]["guest"][native_rewards.PENDING], 1)
                self.assertEqual(replay, {**receipt, "effect": "native_quest_already_settled"})
                self.assertEqual(library.SilverfishBridgeCancelV1.call_count, int(not refused_before_queue))
                host.checkpoint_native.assert_not_awaited()

    async def test_same_board_operation_returns_original_receipt_without_inspecting_stock_again(self):
        host = self.host()
        host.resident_native_host = True
        host.zone_epoch = VISIT
        quest = UNREGISTERED_KILL
        selected = board.menu_target(VISIT, native_computer_board.BOARDS[host.last_game["map"]], quest)
        inspected = result(quest, "turnin", "inspect", 2, board.COMPLETE, cash=300, xp=1)
        paid = result(quest, "turnin", "apply", 2, board.COMPLETE, cash=300, xp=1)
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[inspected, paid]))
        operation = "9" * 32
        args = host, bridge, "guest"
        receipt = await native_quest.action(*args, "native-quest-turnin", selected, operation=operation)
        self.assertEqual(await native_quest.action(*args, "native-quest-turnin", selected, operation=operation), receipt)
        with self.assertRaisesRegex(party.RuleError, "operation_id_conflict"):
            await native_quest.action(*args, "native-quest-start", selected, operation=operation)
        self.assertEqual(bridge.command.await_count, 2)
        self.assertEqual((host.party["economy"]["wallet"], host.party["players"]["guest"][native_rewards.PENDING]), (317, 1))
        host.checkpoint_native.assert_not_awaited()

    async def test_lost_board_reply_recovers_the_exact_settlement_without_reapplying(self):
        for lost in (TimeoutError("mailbox expired"), LocalCommandReplyUnavailable("reply copy failed")):
            with self.subTest(lost=type(lost).__name__):
                host = self.host()
                quest = UNREGISTERED_KILL
                inspected = result(quest, "turnin", "inspect", 2, board.COMPLETE, cash=300, xp=1)
                paid = result(quest, "turnin", "apply", 2, board.COMPLETE, cash=300, xp=1)
                already = result(quest, "turnin", "inspect", board.COMPLETE, None)
                bridge = SimpleNamespace(local_bridge=object(), command=AsyncMock(side_effect=[
                    inspected, lost, paid, already,
                ]))

                receipt = await board.perform(host, bridge, "guest", "turnin", quest)
                replay = await board.perform(host, bridge, "guest", "turnin", quest)

                inspect_call, apply, recover, repeat = bridge.command.await_args_list
                self.assertEqual(inspect_call.args[2], "inspect")
                self.assertEqual(apply.args[2], "apply")
                self.assertRegex(apply.kwargs["command_id"], party.REQUEST_ID)
                self.assertEqual(recover.args, (board.COMMAND, "turnin", "recover", PAWN, BOARD, quest))
                self.assertEqual(recover.kwargs["command_id"], apply.kwargs["command_id"])
                self.assertEqual(repeat.args[2], "inspect")
                self.assertEqual((receipt["cash"], receipt["xp"], host.party["economy"]["wallet"]), (300, 1, 317))
                self.assertEqual(replay, {**receipt, "effect": "native_quest_already_settled"})
                self.assertEqual(host.party["players"]["guest"][native_rewards.PENDING], 1)
                self.assertFalse(host.native_checkpoint_unsafe or host.stopping or host.transitioning)
                host.checkpoint_native.assert_not_awaited()

    async def test_missing_board_reply_recovers_in_background_without_repeating_the_reward(self):
        for missing in (LocalCommandNotSubmitted("readback was never claimed"),
                        RuntimeError("native_board_contract_receipt_unavailable")):
            with self.subTest(missing=type(missing).__name__):
                host = self.host()
                host.last_game["save_scope"] = "current-save"
                operation = "52" * 16
                attempts = 2 if isinstance(missing, LocalCommandNotSubmitted) else 1
                inspected = result(EYE, "turnin", "inspect", 1, board.COMPLETE, cash=100, xp=1)
                inspected[board.MENU_REPLY] = True
                paid = result(EYE, "turnin", "apply", 1, board.COMPLETE, cash=100, xp=1, callback=(-112, 2))
                bridge = SimpleNamespace(local_bridge=object(), command=AsyncMock(side_effect=[
                    inspected, TimeoutError("mailbox expired after claim"), *([missing] * attempts),
                    TimeoutError("one more unreadable receipt"), {**paid, "native_wallet": 25},
                ]))
                with self.assertRaisesRegex(party.RuleError, board.PENDING):
                    await board.perform(host, bridge, "guest", "turnin", EYE, operation=operation, visit=VISIT)
                self.assertEqual(host.party.get("native_quests", {}), {})
                self.assertFalse(host.native_checkpoint_unsafe or host.stopping or host.transitioning)
                with self.assertRaisesRegex(party.RuleError, board.PENDING):
                    await board.perform(host, bridge, "guest", "start", UNREGISTERED_KILL)
                host.last_game["save_scope"] = "other-save"
                await board.reconcile(host, bridge)
                self.assertEqual(bridge.command.await_count, attempts + 2)
                host.last_game["save_scope"] = "current-save"
                pending = host.pending_board_contract
                await board.reconcile(host, bridge)
                self.assertIs(host.pending_board_contract, pending)
                pending.retry_at = 0.
                host.party["players"]["guest"]["quest_xp"] = 5
                await board.reconcile(host, bridge)
                self.assertIsNone(host.pending_board_contract)
                receipt = await board.perform(host, bridge, "guest", "turnin", EYE, operation=operation, visit=VISIT)
                self.assertEqual((receipt["cash"], receipt["xp"], receipt["wallet"]), (-12, 3, 5))
                self.assertEqual(host.party["economy"]["wallet"], 25)
                self.assertEqual(host.party["players"]["guest"]["quest_xp"], 8)
                self.assertEqual(host.party["players"]["guest"][native_rewards.PENDING], 3)
                self.assertEqual([call.args[2] for call in bridge.command.await_args_list],
                                 ["inspect", "apply"] + ["recover"] * (attempts + 2))
                self.assertEqual({call.kwargs["command_id"] for call in bridge.command.await_args_list[1:]},
                                 {pending.command_id})
                host.checkpoint_native.assert_not_awaited()

    def test_recovered_board_receipt_requires_the_matching_apply_identity(self):
        header = (board.MENU_REPLY, "1", VISIT, "hosting", SHOPKEEP, "accepted", "applied")
        row = (board.COMMAND, "start", "apply", SHOPKEEP, PAWN, BOARD, EYE,
               "applied", "-", "1", "1", "17", "17", "3", "3", "0", "0",
               "-", "-", "-", "-", "-", "-")
        reply = "\t".join(header) + "\n" + "\t".join(row) + "\nwallet\t25\n"
        fields = (VISIT, board.COMMAND, "start", "recover", PAWN, BOARD, EYE)
        verified = runtime.Bridge._local_board_menu_reply(reply, fields)
        proof = verified[board.KEY]
        self.assertEqual(verified["native_wallet"], 25)
        self.assertEqual((proof["quest"], proof["state"], proof["step_after"]), (EYE, "applied", 1))
        for field, value in ((0, GUID), (4, "Player_FP_C AnotherGuest"), (6, UNREGISTERED_KILL)):
            wrong = (*fields[:field], value, *fields[field + 1:])
            with self.assertRaisesRegex(RuntimeError, "did not match"):
                runtime.Bridge._local_board_menu_reply(reply, wrong)

    async def test_unsubmitted_board_apply_payload_does_not_stop_the_campaign(self):
        host = self.host()
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[
            result(EYE, "start", "inspect", None, 1),
            LocalCommandInvalidPayload("Invalid game bridge command value"),
        ]))
        with self.assertRaisesRegex(party.RuleError, "native_board_contract_payload_invalid"):
            await board.perform(host, bridge, "guest", "start", EYE)
        self.assertEqual(host.party.get("native_quests", {}), {})
        self.assertFalse(host.native_checkpoint_unsafe or host.stopping or host.transitioning)

    async def test_guest_deposit_preserves_the_original_stack_and_counts_one_unit(self):
        host = self.host()
        split_guid = "37" * 16
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[
            result(EYE, "turnin", "inspect", 1, -10, cash=801, xp=1, guid=GUID, raw_units=2, remaining=1),
            result(EYE, "turnin", "apply", 1, -10, cash=801, xp=1, guid=GUID, raw_units=2,
                   remaining=1, consumed=split_guid),
            result(EYE, "turnin", "inspect", board.COMPLETE, None),
        ]))
        with patch.object(board.native_inventory, "retain_guest_save", new_callable=AsyncMock) as retain:
            retain.return_value = True
            paid = await board.perform(host, bridge, "guest", "turnin", EYE)
        self.assertEqual((paid["objective_guid"], paid["consumed_guid"]), (GUID, split_guid))
        self.assertEqual((paid["objective_units_before"], paid["objective_units_consumed"],
                          paid["objective_units_remaining"]), (2, 1, 1))
        self.assertEqual(bridge.command.await_args.args[-3:], (GUID, "2", "1|-10|801|1|1"))
        bridge.command.reset_mock()
        replay = await board.perform(host, bridge, "guest", "turnin", EYE)
        self.assertEqual(replay["objective_units_remaining"], 1)
        bridge.command.assert_awaited_once_with(board.COMMAND, "turnin", "inspect", PAWN, BOARD, EYE, timeout=5)
        host.checkpoint_native.assert_not_awaited()

    async def test_split_receipt_cannot_consume_the_original_remainder_guid(self):
        host = self.host()
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[
            result(EYE, "turnin", "inspect", 1, -10, cash=801, xp=1, guid=GUID, raw_units=2, remaining=1),
            result(EYE, "turnin", "apply", 1, -10, cash=801, xp=1, guid=GUID, raw_units=2,
                   remaining=1, consumed=GUID),
        ]))
        with patch.object(board.native_inventory, "retain_guest_save", new_callable=AsyncMock) as retain:
            retain.return_value = True
            with self.assertRaisesRegex(RuntimeError, "wrong consumed or remaining item"):
                await board.perform(host, bridge, "guest", "turnin", EYE)
        self.assertEqual(host.party.get("native_quests", {}), {})
        self.assertTrue(host.native_checkpoint_unsafe and host.stopping)
        host.checkpoint_native.assert_not_awaited()

    async def test_partial_host_deposit_keeps_guid_for_typed_checkpoint(self):
        host = self.host()
        host.last_game["pawns"] = {"local": {"name": PAWN}}
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[
            result(EYE, "turnin", "inspect", 1, -10, cash=801, xp=1, guid=GUID, raw_units=3, remaining=2),
            result(EYE, "turnin", "apply", 1, -10, cash=801, xp=1, guid=GUID, raw_units=3,
                   remaining=2, consumed="-"),
        ]))
        paid = await board.perform(host, bridge, "host", "turnin", EYE)
        self.assertEqual((paid["objective_guid"], paid["objective_units_remaining"]), (GUID, 2))
        self.assertNotIn("consumed_guid", paid)
        self.assertIs(host.pending_host_save, True)
        host.checkpoint_native.assert_not_awaited()

    async def test_refuses_wrong_board_and_missing_retention_without_mutation(self):
        host = self.host()
        bridge = SimpleNamespace(command=AsyncMock(return_value=
            result(EYE, "turnin", "inspect", 1, -10, cash=801, xp=1, guid=GUID)))
        with self.assertRaisesRegex(party.RuleError, "unavailable"):
            await board.perform(host, bridge, "guest", "turnin", EYE, board="wrong board")
        bridge.command.assert_not_awaited()
        with patch.object(board.native_inventory, "retain_guest_save", new_callable=AsyncMock) as retain:
            retain.return_value = False
            with self.assertRaisesRegex(party.RuleError, "retention_unavailable"):
                await board.perform(host, bridge, "guest", "turnin", EYE)
        self.assertEqual(bridge.command.await_count, 1)
        self.assertFalse(host.native_checkpoint_unsafe or host.stopping or host.pending_host_save)
        host.checkpoint_native.assert_not_awaited()

    async def test_mismatched_native_mutation_cannot_publish_a_receipt(self):
        host = self.host()
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[
            result(UNREGISTERED_KILL, "turnin", "inspect", 2, -10, cash=3000, xp=1),
            result(UNREGISTERED_KILL, "turnin", "apply", 2, -10, cash=3001, xp=1),
        ]))
        with self.assertRaisesRegex(RuntimeError, "differs from"):
            await board.perform(host, bridge, "guest", "turnin", UNREGISTERED_KILL)
        self.assertEqual(host.party.get("native_quests", {}), {})
        self.assertTrue(host.native_checkpoint_unsafe and host.stopping)
        host.checkpoint_native.assert_not_awaited()

    async def test_resident_turnin_recovers_an_unverified_reply_after_the_guest_rebinds(self):
        for mismatch in ("pawn", "cash"):
            with self.subTest(mismatch=mismatch):
                host = self.host()
                host.control.generation = "73" * 16
                host.last_game["save_scope"] = "a4" * 16
                selection = EYE
                operation = "5b" * 16
                inspected = result(selection, "turnin", "inspect", 2, board.COMPLETE, cash=300, xp=1)
                verified = result(selection, "turnin", "apply", 2, board.COMPLETE, cash=300, xp=1)
                bad = {**verified, board.KEY: {**verified[board.KEY], mismatch: "OtherPawn" if mismatch == "pawn" else 301}}
                for frame in (inspected, bad, verified):
                    frame[board.MENU_REPLY] = True
                bridge = SimpleNamespace(local_bridge=object(), command=AsyncMock(side_effect=[
                    inspected, bad, {**bad, "native_wallet": 317}, {**verified, "native_wallet": 317},
                ]))
                with self.assertRaisesRegex(party.RuleError, board.PENDING):
                    await board.perform(host, bridge, "guest", "turnin", selection, visit=VISIT, operation=operation)
                pending = host.pending_board_contract
                self.assertIsNotNone(pending)
                self.assertEqual(host.party.get("native_quests", {}), {})
                self.assertFalse(host.stopping or host.transitioning or host.native_checkpoint_unsafe)

                host.native_recipients = lambda: {"guest": {"pawn": "Player_FP_C Replacement", "connected": True}}
                await board.reconcile(host, bridge)
                self.assertIs(host.pending_board_contract, pending)
                self.assertEqual(host.party.get("native_quests", {}), {})
                pending.retry_at = 0.
                await board.reconcile(host, bridge)
                self.assertIsNone(host.pending_board_contract)
                receipt = await board.perform(host, bridge, "guest", "turnin", selection, visit=VISIT,
                                              operation=operation)
                self.assertEqual((receipt["cash"], receipt["xp"], host.party["economy"]["wallet"]), (300, 1, 317))
                self.assertEqual(host.party["players"]["guest"]["quest_xp"], 1)
                calls = bridge.command.await_args_list
                self.assertEqual([call.args[2] for call in calls], ["inspect", "apply", "recover", "recover"])
                self.assertEqual({call.kwargs["command_id"] for call in calls[1:]}, {pending.command_id})
                host.checkpoint_native.assert_not_awaited()

    async def test_host_objective_only_marks_deferred_typed_inventory_capture(self):
        host = self.host()
        host.last_game["pawns"] = {"local": {"name": PAWN}}
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[
            result(EYE, "turnin", "inspect", 1, -10, cash=801, xp=1, guid=GUID),
            result(EYE, "turnin", "apply", 1, -10, cash=801, xp=1, guid=GUID),
        ]))
        paid = await board.perform(host, bridge, "host", "turnin", EYE)
        self.assertEqual(paid["objective_owner"], "host")
        self.assertIs(host.pending_host_save, True)
        host.checkpoint_native.assert_not_awaited()

    async def test_catalog_binds_both_sets_to_exact_board_and_actor(self):
        host = self.host()
        fields = (board.CATALOG, SHOPKEEP, PAWN, BOARD, "1", "1", UNREGISTERED_KILL, EYE)
        view = board.parse_catalog(fields)
        bridge = SimpleNamespace(command=AsyncMock(return_value={
            "state": "hosting", "map": SHOPKEEP, board.CATALOG_KEY: view,
        }))
        self.assertEqual(await board.catalog(host, bridge, "guest", BOARD), {board.CATALOG_KEY: {
            "map": SHOPKEEP, "pawn": PAWN, "board": BOARD, "offers": [UNREGISTERED_KILL], "turnins": [EYE],
        }})
        bridge.command.assert_awaited_once_with(board.CATALOG, PAWN, BOARD, "-", "-", timeout=5)
        host.checkpoint_native.assert_not_awaited()
        with self.assertRaisesRegex(ValueError, "both offered and ready"):
            board.parse_catalog((*fields[:-1], UNREGISTERED_KILL))
        with self.assertRaisesRegex(ValueError, "Invalid stock board catalog entries"):
            board.parse_catalog((*fields[:4], "2", *fields[5:]))

    def test_catalog_keeps_exact_templates_for_offered_rows(self):
        source = "/ContentPack/QuestData/Contracts.MarketContracts"
        offers = UNREGISTERED_KILL + "|" + source
        fields = (board.CATALOG, SHOPKEEP, PAWN, BOARD, "1", "1", offers, EYE)
        catalog = board.parse_catalog(fields)
        self.assertEqual(catalog["templates"], {UNREGISTERED_KILL: source})
        self.assertEqual(board.catalog_wire(catalog["offers"], catalog["turnins"], catalog["templates"]), (offers, EYE))
        for other in (EYE + "|" + source, UNREGISTERED_KILL.lower()):
            with self.subTest(entry=other), self.assertRaises(ValueError):
                board.parse_catalog((*fields[:-1], other))
        with self.assertRaises(ValueError):
            board.catalog_wire([UNREGISTERED_KILL], [EYE], {EYE: source})

    def test_catalog_round_trips_a_runtime_only_quote_with_a_mounted_offer(self):
        source = "~2;Custom%3B title;Guide;-;1;Description;0;0^1;2;123;4;0"
        path = "/ContentPack/QuestData/Contracts.MarketContracts"
        offers = f"RuntimeBounty|{source},{UNREGISTERED_KILL}|{path}{source},StockBounty"
        fields = (board.CATALOG, SHOPKEEP, PAWN, BOARD, "3", "1", offers, EYE)
        catalog = board.parse_catalog(fields)
        self.assertEqual(catalog["displays"], {"RuntimeBounty": source})
        self.assertEqual(catalog["templates"], {UNREGISTERED_KILL: path})
        self.assertEqual(catalog["fallbacks"], {UNREGISTERED_KILL: source})
        self.assertEqual(board.catalog_wire(catalog["offers"], catalog["turnins"], catalog["templates"],
                                            catalog["displays"], fallbacks=catalog["fallbacks"]), (offers, EYE))
        for displays in ({"RuntimeBounty": source + "\tinvalid"}, {UNREGISTERED_KILL: source}, {EYE: source}):
            with self.subTest(displays=displays), self.assertRaises(ValueError):
                board.catalog_wire(catalog["offers"], catalog["turnins"], catalog["templates"], displays)
        for fallbacks in ({UNREGISTERED_KILL: "~"}, {"RuntimeBounty": source}, {EYE: source}):
            with self.subTest(fallbacks=fallbacks), self.assertRaises(ValueError):
                board.catalog_wire(catalog["offers"], catalog["turnins"], catalog["templates"],
                                   catalog["displays"], fallbacks=fallbacks)

    async def test_resident_stock_menu_sends_the_large_catalog_as_a_body(self):
        bridge = runtime.Bridge(Path("unused"), None)
        offer_ids = [f"Unregistered_Quest_Number_{index}" for index in range(100)]
        source = "/ContentPack/Imported/Content/QuestData/Spring/Contracts.MarketContracts"
        offers, ready = board.catalog_wire(offer_ids, [EYE], {name: source for name in offer_ids})
        body = f"{offers}\t{ready}\n".encode("ascii")
        self.assertGreater(len(body), 8192)

        async def reply(request, timeout):
            header, remainder = request.split(b"\n", 1)
            nonce, *fields = header.decode("ascii").split("\t")
            self.assertEqual(fields, [board.MENU_OPEN, "12", SHOPKEEP, PAWN, "@", "@"])
            self.assertEqual(remainder, body)
            return (f"{board.MENU_REPLY}\t1\t{nonce}\tconnected\t{SHOPKEEP}\taccepted\tverified\n"
                    f"native-wire-board-stock\t{SHOPKEEP}\t{PAWN}\t{BOARD}\t-\tvisible\t12\t12\n")

        bridge.local_bridge = SimpleNamespace(command=AsyncMock(side_effect=reply))
        answer = await bridge.command(board.MENU_OPEN, "12", SHOPKEEP, PAWN, "@", "@", catalog_body=body)
        self.assertEqual(answer[board.MENU_KEY]["open"], 12)
        with self.assertRaisesRegex(ValueError, "Invalid native bounty board catalog body"):
            await bridge.command(board.MENU_OPEN, "12", SHOPKEEP, PAWN, "@", "@", catalog_body=b"a\tb\tc\n")
        bridge.local_bridge.command.assert_awaited_once()

    async def test_gunsmith_catalog_requires_an_allowed_map_and_reads_the_exact_board(self):
        host = self.host()
        area = "/Game/Classes/Maps/Maps_SafeZones/Shop_Gunsmith_P"
        actor = f"BountyBoard_BP_C {area}.Shop_Gunsmith_P:PersistentLevel.BountyBoard_BP_C_0"
        host.last_game["map"] = area
        proof = {"map": area, "pawn": PAWN, "board": actor, "offers": [UNREGISTERED_KILL], "turnins": []}
        bridge = SimpleNamespace(command=AsyncMock(return_value={
            "state": "hosting", "map": area, board.CATALOG_KEY: proof,
        }))
        with self.assertRaisesRegex(party.RuleError, "native_board_contract_unavailable"):
            await board.catalog(host, bridge, "guest", actor)
        bridge.command.assert_not_awaited()
        host.allowed_maps.add(area)
        self.assertEqual(await board.catalog(host, bridge, "guest", actor), {board.CATALOG_KEY: proof})
        bridge.command.assert_awaited_once_with(board.CATALOG, PAWN, actor, "-", "-", timeout=5)

    async def test_catalog_uses_unregistered_board_and_contract_identities(self):
        host = self.host()
        actor = f"Community-Bounties_C {SHOPKEEP}.Shop_ShopKeep_P:PersistentLevel.SideBoard_1"
        quest = "Community_Missing_Supplies"
        proof = {"map": SHOPKEEP, "pawn": PAWN, "board": actor, "offers": [quest], "turnins": []}
        bridge = SimpleNamespace(command=AsyncMock(return_value={
            "state": "hosting", "map": SHOPKEEP, board.CATALOG_KEY: proof,
        }))
        self.assertEqual(await board.catalog(host, bridge, "guest", actor), {board.CATALOG_KEY: proof})
        bridge.command.assert_awaited_once_with(board.CATALOG, PAWN, actor, "-", "-", timeout=5)
        self.assertIsNone(board.board_map(actor.replace(".Shop_ShopKeep_P", ".Other")))
        area = "/CommunityWorld/Maps/Shop_ShopKeep_P"
        self.assertEqual(board.board_map(actor.replace(SHOPKEEP, area)), area)
        self.assertIsNone(board.board_map(actor.replace(SHOPKEEP, "/CommunityWorld//Shop_ShopKeep_P")))

    async def test_resident_catalog_receipt_does_not_replace_world_status(self):
        host = self.host()
        original = host.last_game, host.last_seen
        bridge = runtime.Bridge(Path("unused"), None)
        bridge._local_status = host.last_game

        async def reply(request, timeout):
            nonce = request.split(b"\t", 1)[0].decode()
            return (f"{board.MENU_REPLY}\t1\t{nonce}\thosting\t{SHOPKEEP}\taccepted\tverified\n"
                    f"{board.CATALOG}\t{SHOPKEEP}\t{PAWN}\t{BOARD}\t1\t1\t{UNREGISTERED_KILL}\t{EYE}\n")

        bridge.local_bridge = SimpleNamespace(command=reply)
        answer = await board.catalog(host, bridge, "guest", BOARD)
        self.assertEqual(answer[board.CATALOG_KEY]["offers"], [UNREGISTERED_KILL])
        self.assertEqual(answer[board.CATALOG_KEY]["turnins"], [EYE])
        self.assertIs(bridge._local_status, original[0])
        self.assertIs(host.last_game, original[0])
        self.assertEqual(host.last_seen, original[1])
        with self.assertRaisesRegex(RuntimeError, "did not match the current world"):
            await bridge.command(board.CATALOG, "Player_FP_C Other", BOARD, "-", "-")

    async def test_compact_turnin_recovers_after_a_malformed_reply_and_busy_readback(self):
        host = self.host()
        original = host.last_game, host.last_seen
        bridge = runtime.Bridge(Path("unused"), None)
        bridge._local_status = host.last_game
        commands = []

        async def reply(request, timeout):
            nonce, command, verb, mode, pawn, actor, *_ = request.decode().rstrip("\n").split("\t")
            self.assertEqual((command, verb, pawn, actor), (board.COMMAND, "turnin", PAWN, BOARD))
            commands.append((nonce, mode))
            advance = mode in ("apply", "recover")
            header = f"{board.MENU_REPLY}\t1\t{nonce}\thosting\t{SHOPKEEP}\taccepted\tverified\n"
            if mode == "apply":
                return header
            if mode == "recover" and sum(prior == "recover" for _, prior in commands) == 1:
                raise LocalCommandNotSubmitted("readback was never claimed")
            values = [command, verb, "apply" if advance else mode, SHOPKEEP, pawn, actor, "Workshop.Supply-Run",
                      "applied" if advance else "qualified", "1", "-10" if advance else "1", "-10",
                      "17", "154" if advance else "17", "3", "4" if advance else "3", "137", "1",
                      "-", "-", "-", "-", "-", "-", "-"]
            return header + "\t".join(values) + "\n"

        bridge.local_bridge = SimpleNamespace(command=reply)
        answer = await board.perform(host, bridge, "guest", "turnin", "Workshop.Supply-Run", board=BOARD)
        self.assertEqual([mode for _, mode in commands], ["inspect", "apply", "recover", "recover"])
        self.assertEqual({nonce for nonce, _ in commands[1:]}, {commands[1][0]})
        self.assertEqual((answer["step"], answer["cash"], answer["wallet"]), (-10, 137, 154))
        self.assertEqual(host.party["players"]["guest"][native_rewards.PENDING], 1)
        self.assertLess(host.control.event.call_args.kwargs["bridge_reply_bytes"], 1024)
        self.assertIs(bridge._local_status, original[0])
        self.assertIs(host.last_game, original[0])
        self.assertEqual(host.last_seen, original[1])
        self.assertFalse(host.native_checkpoint_unsafe or host.stopping or host.transitioning)
        host.checkpoint_native.assert_not_awaited()
        with self.assertRaisesRegex(RuntimeError, "action receipt did not match"):
            await bridge.command(board.COMMAND, "turnin", "inspect", PAWN, BOARD, EYE)

    def test_streamed_board_identity_is_explicit_and_current_map_remains_separate(self):
        area = SHOPKEEP
        raw = "BountyBoard_BP_C /ContentPack/Maps/MarketInstance.Market:PersistentLevel.BountyBoard_BP_C_3"
        target = "stream:" + raw
        self.assertTrue(board.board_matches_map(target, area))
        self.assertFalse(board.board_matches_map(raw, area))
        self.assertFalse(board.board_matches_map(target, "/ContentPack/Maps/MarketInstance"))
        self.assertFalse(board.board_matches_map(target, "/Game/Classes/Maps/MainMenu_P"))
        visit = "a" * 32
        self.assertEqual(board.menu_selection(board.menu_target(visit, target, "Clt_Example")), (visit, target, "Clt_Example"))

    async def test_resident_stock_menu_accepts_full_catalog_and_rejects_a_stale_readback(self):
        bridge = runtime.Bridge(Path("unused"), None)
        options = ",".join(f"Unregistered_Quest_Number_{index}" for index in range(64))
        self.assertGreater(len(options), 1024)
        original = {"state": "connected", "map": SHOPKEEP}
        bridge._local_status = original

        async def reply(request, timeout):
            nonce, action, _, area, pawn, offered, ready = request.decode().rstrip("\n").split("\t")
            self.assertEqual((action, area, pawn, offered, ready), (board.MENU_OPEN, SHOPKEEP, PAWN, options, "-"))
            return (f"{board.MENU_REPLY}\t1\t{nonce}\tconnected\t{area}\taccepted\tverified\n"
                    f"native-wire-board-stock\t{area}\t{pawn}\t{BOARD}\t-\tvisible\t12\t12\n")

        bridge.local_bridge = SimpleNamespace(command=reply)
        answer = await bridge.command(board.MENU_OPEN, "12", SHOPKEEP, PAWN, options, "-")
        self.assertEqual(answer[board.MENU_KEY]["open"], 12)
        self.assertIs(bridge._local_status, original)
        with self.assertRaisesRegex(RuntimeError, "did not verify the requested menu"):
            await bridge.command(board.MENU_OPEN, "13", SHOPKEEP, PAWN, options, "-")

    def test_repeated_proof_rows_are_rejected(self):
        with tempfile.TemporaryDirectory() as directory:
            bridge = runtime.Bridge(Path(directory), None)
            valid = f"{board.COMMAND}\tstart\tinspect\t{SHOPKEEP}\t{PAWN}\t{BOARD}\t{EYE}\tqualified\t-\t-\t1\t17\t17\t3\t3\t0\t0\t-\t-\t-\t-"
            prefix = f"schema\t1\nsession\thost\thosting\t{SHOPKEEP}\t1\t0\n"
            self.assertEqual(bridge._parse_status(prefix + valid + "\n")[board.KEY]["quest"], EYE)
            self.assertIsNone(bridge._parse_status(prefix + valid + "\n" + valid + "\n"))

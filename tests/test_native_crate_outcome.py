import asyncio
from copy import deepcopy
from types import SimpleNamespace
import time
import unittest
from unittest.mock import AsyncMock, MagicMock, call, patch
import uuid

from tools.silverfish import link, native_crate_outcome as transfer, native_guest_ui, native_inventory_grant
from tools.silverfish import native_loot, native_world_loot, party, runtime, service
from tools.silverfish.local_bridge import CRATE_OUTCOME_INPUT_LIMIT, LocalCommandNotSubmitted, LocalCommandReplyUnavailable
from tools.silverfish.runtime import NATIVE_RESIDENT_GUEST_STATUS, _read_crate_state, split_crate_input_outcomes
from tools.silverfish.travel import CROSSROADS, OBSERVATORY


STREAM_LEVEL = "/Game/Classes/Maps/Maps_Dungeons/CoopCrateDock.Tut_Dock_P:PersistentLevel"


def runtime_crate(number):
    actor_class = "/Game/Classes/Actors/Lootables/LootCrate_Small_BP.LootCrate_Small_BP_C"
    return f"LootCrate_Small_BP_C {actor_class} runtime:{OBSERVATORY}:{number}"


class CrateOutcomeTests(unittest.IsolatedAsyncioTestCase):
    crate = next(name for name, area in native_loot.CRATES.items()
                 if area == OBSERVATORY and name.endswith(":PersistentLevel.LootCrate_Small_BP_C_1"))
    epoch = "e" * 32
    item = {"actor": f"Item_Bandage_C {OBSERVATORY}.Observitory_P:PersistentLevel.Item_Bandage_C_11",
            "class_path": "/Game/Classes/Items/Item_Bandage.Item_Bandage_C", "guid": "B" * 32, "ammo": 1,
            "transform": {"position": [12, 30, 50], "rotation": [0, 0, 0], "scale": [1, 1, 1]}}

    def setUp(self):
        self.host = SimpleNamespace(
            last_game={"state": "hosting", "map": OBSERVATORY}, zone_epoch=self.epoch,
            runtime_crate_sweep=(self.epoch, ()),
            native_loot_input=True, native_profile=object(), stopping=False, transitioning=False,
            native_checkpoint_unsafe=False, party=party.new_party(), control=MagicMock(),
            native_recipients=lambda: {"guest": {"connected": True, "pawn": "guest pawn"},
                                       "friend": {"connected": True, "pawn": "friend pawn"}},
        )
        party.add_player(self.host.party, "guest")
        party.add_player(self.host.party, "friend")
        self.bridge = SimpleNamespace(local_bridge=object(), command=AsyncMock(side_effect=self.adopt))
        self.outcome = {"lucky_looter": True, "trait_source": "permanent", "trait_calls": 0,
                        "items": [deepcopy(self.item)], "typed": ["(Ammo=1)"]}

    async def adopt(self, action, pawn, crate, slot, *rows, **options):
        self.assertEqual((action, crate, pawn), (transfer.ADOPT, self.crate, "guest pawn"))
        self.assertEqual(rows, (self.item["guid"], self.item["class_path"], "(Ammo=1)"))
        return {"map": OBSERVATORY, "state": "hosting", "crate": crate, "scope": slot, "message": "adopted"}

    def test_only_resident_lane_accepts_lockable_crate_rolls(self):
        stock = next(name for name, area in native_loot.CRATES.items() if area == OBSERVATORY
                     and name.endswith(":PersistentLevel.LootLocker_Small_BP_C_0"))
        family, actor = stock.split(" ", 1)
        asset = "/Game/Classes/Actors/Lootables/LootLocker_Small_BP.LootLocker_Small_BP_C"
        discovered = f"{family} {asset} {actor.removesuffix('_0')}_9"
        for crate in (stock, discovered):
            body = transfer.report_body(self.epoch, crate, {**self.outcome, "trait_calls": 1})
            self.assertTrue(transfer.supported(crate, OBSERVATORY, resident=True))
            self.assertEqual(transfer.decode_report(body, OBSERVATORY, resident=True)["crate"], crate)
            with self.assertRaisesRegex(party.RuleError, "outcome_invalid"):
                transfer.decode_report(body, OBSERVATORY)

    def test_streamed_runtime_roll_qualifies_its_exact_stock_output_level(self):
        crate = f"{runtime_crate(3)}|{STREAM_LEVEL}"
        item = {**self.item, "actor": f"Item_Bandage_C {STREAM_LEVEL}.Item_Bandage_C_11"}
        outcome = {**self.outcome, "items": [item]}
        self.assertTrue(transfer.supported(crate, OBSERVATORY, resident=True))
        self.assertEqual(transfer.decode_report(transfer.report_body(self.epoch, crate, outcome),
                                                OBSERVATORY, resident=True)["items"], [item])
        for source in (item["actor"].replace("CoopCrateDock", "OtherCrateDock"),
                       item["actor"].replace(":PersistentLevel.", ":OtherLevel.")):
            with self.assertRaisesRegex(party.RuleError, "outcome_invalid"):
                body = transfer.report_body(self.epoch, crate, {**outcome, "items": [{**item, "actor": source}]})
                transfer.decode_report(body, OBSERVATORY, resident=True)
        for invalid in (f"{crate}.NotALevel", f"{crate}|{STREAM_LEVEL}",
                        f"{runtime_crate(3)}|{OBSERVATORY}.Observitory_P:PersistentLevel"):
            self.assertFalse(transfer.supported(invalid, OBSERVATORY, resident=True), invalid)

    def test_long_streamed_runtime_identity_survives_status_and_roll_decoding(self):
        parent = "/Mod/Campaign/" + "WorldAssets" * 10 + "/Town"
        sublevel = "/Mod/Campaign/" + "StreamAssets" * 10 + "/Workshop-A"
        stock_family = "LootCrate_Small_BP_C"
        actor_class = "/Mod/Containers/" + "ContainerCatalog" * 12 + "/SpecialSupply.SpecialSupply_C"
        source = f"runtime:{parent}:69|{sublevel}.Workshop-A:PersistentLevel"
        crate = f"{stock_family} {actor_class} {source}"
        self.assertGreater(len(crate), 512)
        self.assertEqual(native_loot.crate_area(crate), parent)
        item = {**self.item, "actor": f"Item_Bandage_C {sublevel}.Workshop-A:PersistentLevel.Item_Bandage_C_11"}
        outcome = {**self.outcome, "items": [item]}
        body = transfer.report_body(self.epoch, crate, outcome)
        self.assertEqual(transfer.decode_report(body, parent, resident=True)["items"], [item])
        ready = {"map": parent, "state": "connected"}
        _read_crate_state(ready, ["native-loot-crate-state", crate, "ready", "0", "-", "-"])
        self.assertEqual(ready["native_loot_crates"][crate]["state"], "ready")

    def test_resident_dumpster_accepts_a_shared_roll_without_a_lid_angle(self):
        crate, = (name for name, area in native_loot.CRATES.items() if area == CROSSROADS
                  and name.startswith("Loot_Dumpster_BP_C ") and name.endswith(".Loot_Dumpster_BP_C_1"))
        outcome = {**self.outcome, "items": [], "typed": [], "trait_calls": 6}
        body = transfer.report_body(self.epoch, crate, outcome)
        self.assertEqual(transfer.decode_report(body, CROSSROADS, resident=True)["items"], [])
        self.assertFalse(transfer.supported(crate, OBSERVATORY, resident=True))
        self.assertFalse(transfer.supported(crate, CROSSROADS))

    async def test_discovered_dumpster_roll_uses_the_stock_family_and_exact_streamed_level(self):
        family = "Loot_Dumpster_BP_C"
        subclass = "/Game/CoopFixtures/CoopDumpster.CoopDumpster_C"
        placed = f"{family} {subclass} {OBSERVATORY}|{STREAM_LEVEL}.CoopDumpster_C_4"
        spawned = f"{family} {subclass} runtime:{OBSERVATORY}:4|{STREAM_LEVEL}"
        self.assertNotIn(placed, native_loot.CRATES)
        item = {**self.item, "actor": f"Item_Bandage_C {STREAM_LEVEL}.Item_Bandage_C_11"}
        outcome = {**self.outcome, "items": [item], "trait_calls": 6}
        for crate in (placed, spawned):
            body = transfer.report_body(self.epoch, crate, outcome)
            self.assertEqual(transfer.decode_report(body, OBSERVATORY, resident=True)["items"], [item])
            self.assertEqual(native_loot.loot_capacity(crate), 6)
            self.assertFalse(transfer.supported(crate, CROSSROADS, resident=True))
            self.assertFalse(transfer.supported(crate, OBSERVATORY))
            with self.assertRaisesRegex(party.RuleError, "outcome_invalid"):
                extra = transfer.report_body(self.epoch, crate, {**outcome, "lid_roll": 100})
                transfer.decode_report(extra, OBSERVATORY, resident=True)

        async def adopt(action, pawn, crate, slot, character, *rows, **options):
            self.assertEqual((action, pawn, crate, character), (transfer.ADOPT, "guest pawn", placed, "guest"))
            self.assertEqual(rows, (item["guid"], item["class_path"], "(Ammo=1)"))
            return {"map": OBSERVATORY, "state": "hosting", "crate": crate, "scope": slot, "message": "adopted"}

        self.bridge.command.side_effect = adopt
        operation = "7" * 32
        body = transfer.report_body(self.epoch, placed, outcome)
        result = await transfer.accept(self.host, self.bridge, "guest", body, operation, resident=True)
        self.assertEqual(result["native_loot_roll"]["items"], [item])
        self.assertEqual(await transfer.accept(self.host, self.bridge, "guest", body, operation, resident=True), result)
        self.bridge.command.assert_awaited_once()

    async def test_expired_streamed_crate_replaces_its_roll_before_the_host_room_returns(self):
        crate = ("LootCrate_Small_BP_C /Game/Classes/Actors/Lootables/LootCrate_Small_BP.LootCrate_Small_BP_C "
                 f"{OBSERVATORY}|{STREAM_LEVEL}.LootCrate_Small_BP_C_1")
        item = {**self.item, "actor": f"Item_Bandage_C {STREAM_LEVEL}.Item_Bandage_C_11"}
        body = transfer.report_body(self.epoch, crate, {**self.outcome, "items": [item]})
        old_id, operation, save_scope = "a" * 32, "b" * 32, "c" * 32
        old_slot = "SFCoop_" + "d" * 32
        old_roll = {"id": old_id, "map": OBSERVATORY, "crate": crate, "opener": "friend", "items": [],
                    "escrow": {"slot": old_slot, "map": OBSERVATORY, "pending": True}}
        self.host.last_game.update(save_scope=save_scope, pawns={"local": {"name": "host pawn"}})
        self.host.party[native_loot.STATE_KEY] = {crate: old_roll}
        previous = self.host.party
        ticket = None
        status = "unavailable"

        async def command(action, *args, command_id=None, **options):
            nonlocal ticket, status
            if action == native_loot.REPLENISHMENT_CHECK:
                self.assertEqual(args, (OBSERVATORY, save_scope, self.epoch, "host pawn", "project:" + crate))
                return {native_loot.REPLENISHMENT_RESULTS: {args[-1]: status}}
            if action == "native-loot-release-escrows":
                self.assertEqual(args, (old_slot,))
                self.assertEqual(self.host.party[native_loot.STATE_KEY][crate]["id"], operation)
                self.assertEqual(self.host.party[native_loot.RETIRED], {old_id: crate})
                return {"ack": {"message": "stock loot escrows released"}}
            pawn, label, slot, character, *rows = args
            self.assertEqual((pawn, label, character), ("guest pawn", crate, "guest"))
            self.assertIs(self.host.party, previous)
            identity = command_id, pawn, label, slot, character
            if action == transfer.ADOPT:
                self.assertIsNone(ticket)
                ticket = identity
                self.assertEqual(rows, ["rollover", item["guid"], item["class_path"], "(Ammo=1)"])
                raise LocalCommandReplyUnavailable("The stock rollover settled before the reply was lost")
            self.assertEqual(action, transfer.RECOVER)
            self.assertEqual(identity, ticket)
            status = "retained"
            return {"map": OBSERVATORY, "state": "hosting", "crate": crate, "scope": slot, "message": "adopted"}

        self.bridge.command.side_effect = command
        with self.assertRaisesRegex(party.RuleError, native_loot.REPLENISHMENT_PENDING):
            await transfer.accept(self.host, self.bridge, "guest", body, operation, resident=True)
        self.assertEqual(self.host.party[native_loot.STATE_KEY], {crate: old_roll})
        status = "expired"
        result = await transfer.accept(self.host, self.bridge, "guest", body, operation, resident=True)
        self.assertEqual(result["native_loot_roll"]["items"], [item])
        self.assertEqual(await transfer.accept(self.host, self.bridge, "guest", body, operation, resident=True), result)
        self.assertEqual(await transfer.accept(self.host, self.bridge, "friend", body, "9" * 32, resident=True), result)
        self.assertEqual([call.args[0] for call in self.bridge.command.await_args_list], [
            native_loot.REPLENISHMENT_CHECK, native_loot.REPLENISHMENT_CHECK, transfer.ADOPT, transfer.RECOVER,
            "native-loot-release-escrows", native_loot.REPLENISHMENT_CHECK,
        ])
        self.assertFalse(self.host.native_checkpoint_unsafe)

    async def test_resident_trunk_reports_preserve_the_first_exact_lid_and_escrow(self):
        crate, = (name for name, area in native_loot.CRATES.items() if area == CROSSROADS
                  and name.endswith(":PersistentLevel.StaticMeshActor_1937"))
        self.host.last_game["map"] = CROSSROADS
        item = {**self.item, "actor": f"Item_Bandage_C {CROSSROADS}.CrossRoads_P:PersistentLevel.Item_Bandage_C_11"}
        outcome = {**self.outcome, "items": [item], "trait_calls": 1, "lid_roll": 87.125}
        operation = "a" * 32
        body = transfer.report_body(self.epoch, crate, outcome)

        async def adopt(action, pawn, target, slot, character, lid, *rows, **options):
            self.assertEqual((action, pawn, target, character, lid), (
                transfer.ADOPT, "guest pawn", crate, "guest", "lid=87.125000"))
            self.assertEqual(rows, (item["guid"], item["class_path"], "(Ammo=1)"))
            return {"map": CROSSROADS, "state": "hosting", "crate": crate, "scope": slot, "message": "adopted"}

        self.bridge.command.side_effect = adopt
        first = await transfer.accept(self.host, self.bridge, "guest", body, operation, resident=True)
        self.assertEqual(first["native_loot_roll"]["lid_roll"], outcome["lid_roll"])
        self.assertEqual(first["native_loot_roll"]["items"], [item])
        self.assertTrue(self.host.party[native_loot.STATE_KEY][crate]["escrow"]["pending"])
        self.assertEqual(await transfer.accept(self.host, self.bridge, "guest", body, operation, resident=True), first)
        contender = transfer.report_body(self.epoch, crate, {**outcome, "lid_roll": 89.0})
        self.assertEqual(await transfer.accept(self.host, self.bridge, "friend", contender, "b" * 32, resident=True), first)
        with self.assertRaisesRegex(party.RuleError, "operation_id_conflict"):
            await transfer.accept(self.host, self.bridge, "guest", contender, operation, resident=True)
        for invalid in (None, 91.01, True, "87.125"):
            with self.assertRaisesRegex(party.RuleError, "outcome_invalid"):
                transfer.decode_report(transfer.report_body(self.epoch, crate, {**outcome, "lid_roll": invalid}),
                                       CROSSROADS, resident=True)
        self.bridge.command.assert_awaited_once()

    async def test_resident_adoption_recovers_a_lost_reply_without_running_the_stock_roll_again(self):
        operation = "a" * 32
        body = transfer.report_body(self.epoch, self.crate, self.outcome)
        receipt = None

        async def command(action, pawn, crate, slot, character, *rows, command_id=None, **_options):
            nonlocal receipt
            identity = (command_id, pawn, crate, slot, character)
            if action == transfer.ADOPT:
                self.assertIsNone(receipt, "The native adoption was invoked twice")
                receipt = identity
                raise LocalCommandReplyUnavailable("The stock container opened but its reply was lost")
            self.assertEqual(action, transfer.RECOVER)
            self.assertEqual(receipt, identity)
            self.assertIsNotNone(command_id)
            self.assertFalse(rows)
            return {"map": OBSERVATORY, "state": "hosting", "crate": crate, "scope": slot, "message": "adopted"}

        self.bridge.command.side_effect = command
        result = await transfer.accept(self.host, self.bridge, "guest", body, operation, resident=True)
        self.assertEqual(result["native_loot_roll"]["items"], [self.item])
        self.assertFalse(self.host.native_checkpoint_unsafe)
        self.assertEqual(await transfer.accept(self.host, self.bridge, "guest", body, operation, resident=True), result)
        self.assertEqual(self.bridge.command.await_count, 2)

    async def test_first_report_wins_and_a_retry_does_not_import_twice(self):
        operation = "a" * 32
        body = transfer.report_body(self.epoch, self.crate, self.outcome)
        accepted = await transfer.accept(self.host, self.bridge, "guest", body, operation)
        roll = accepted["native_loot_roll"]
        self.assertEqual(roll["items"], [self.item])
        self.assertEqual(roll["opener"], "guest")
        self.assertNotIn("typed", roll)
        self.assertTrue(self.host.party[native_loot.STATE_KEY][self.crate]["escrow"]["pending"])
        self.assertEqual(await transfer.accept(self.host, self.bridge, "guest", body, operation), accepted)

        self.outcome["items"][0]["guid"] = "C" * 32
        contender = transfer.report_body(self.epoch, self.crate, self.outcome)
        self.assertEqual(await transfer.accept(self.host, self.bridge, "friend", contender, "c" * 32), accepted)
        with self.assertRaisesRegex(party.RuleError, "operation_id_conflict"):
            await transfer.accept(self.host, self.bridge, "guest", contender, operation)
        self.bridge.command.assert_awaited_once()

    async def test_lost_contender_reply_cannot_become_the_next_replenished_roll(self):
        winning, losing, fresh = ("a" * 32, "b" * 32, "c" * 32)
        def report(guid):
            return transfer.report_body(self.epoch, self.crate, {
                **self.outcome, "items": [{**self.item, "guid": guid}],
            })

        async def adopt(action, pawn, crate, slot, owner, *rows, **options):
            self.assertEqual((action, crate), (transfer.ADOPT, self.crate))
            return {"map": OBSERVATORY, "state": "hosting", "crate": crate, "scope": slot, "message": "adopted"}

        self.bridge.command.side_effect = adopt
        first = await transfer.accept(self.host, self.bridge, "guest", report("A" * 32), winning, resident=True)
        # The friend saw a different local roll. Model the host reaching the
        # settle point but losing the reply on its way back.
        contender = report("B" * 32)
        self.assertEqual(await transfer.accept(self.host, self.bridge, "friend", contender, losing, resident=True),
                         first)
        self.assertEqual(await transfer.accept(self.host, self.bridge, "friend", contender, losing, resident=True),
                         first)
        with self.assertRaisesRegex(party.RuleError, "operation_id_conflict"):
            await transfer.accept(self.host, self.bridge, "friend", report("C" * 32), losing, resident=True)

        candidate = native_loot.copy_pending_loot(self.host.party, native_loot.STATE_KEY, native_loot.RETIRED)
        removed, _ = native_loot.remove_replenished_rolls(candidate, candidate[native_loot.STATE_KEY].copy())
        self.assertEqual(removed, {self.crate: winning})
        self.host.party = candidate
        # The retry arrives before anyone has opened the new generation.
        with self.assertRaisesRegex(party.RuleError, "roll_replenished"):
            await transfer.accept(self.host, self.bridge, "friend", contender, losing, resident=True)
        self.bridge.command.assert_awaited_once()
        self.assertNotIn(self.crate, self.host.party[native_loot.STATE_KEY])

        current = await transfer.accept(self.host, self.bridge, "friend", report("C" * 32), fresh, resident=True)
        self.assertEqual(current["native_loot_roll"]["id"], fresh)
        with self.assertRaisesRegex(party.RuleError, "roll_replenished"):
            await transfer.accept(self.host, self.bridge, "friend", contender, losing, resident=True)
        self.assertEqual(self.bridge.command.await_count, 2)

    async def test_resident_physics_junk_is_only_submitted_with_the_winning_typed_roll(self):
        proposal = {**self.outcome, "junk": [[1, "Prop_Bottle_Plastic_C"]]}
        body = transfer.report_body(self.epoch, self.crate, proposal)
        operation = "a" * 32

        async def adopted_without_prop(action, pawn, crate, slot, *rows, **options):
            self.assertEqual((action, pawn, crate), (transfer.ADOPT, "guest pawn", self.crate))
            self.assertEqual(rows, ("guest", "junk=1:Prop_Bottle_Plastic_C",
                                    self.item["guid"], self.item["class_path"], "(Ammo=1)"))
            # Native typed adoption succeeds independently of unavailable prop placement.
            return {"map": OBSERVATORY, "state": "hosting", "crate": crate, "scope": slot, "message": "adopted"}

        self.bridge.command.side_effect = adopted_without_prop
        first = await transfer.accept(self.host, self.bridge, "guest", body, operation, resident=True)
        self.assertEqual(first["native_loot_roll"]["items"], [self.item])
        self.assertNotIn("junk", first["native_loot_roll"])
        self.assertNotIn("junk", self.host.party[native_loot.STATE_KEY][self.crate])
        self.assertFalse(self.host.native_checkpoint_unsafe)
        self.assertEqual(await transfer.accept(self.host, self.bridge, "guest", body, operation, resident=True), first)
        other = transfer.report_body(self.epoch, self.crate, {**proposal, "junk": [[1, "Prop_Bottle_Glass_C"]]})
        self.assertEqual(await transfer.accept(self.host, self.bridge, "friend", other, "b" * 32, resident=True), first)
        with self.assertRaisesRegex(party.RuleError, "operation_id_conflict"):
            await transfer.accept(self.host, self.bridge, "guest", other, operation, resident=True)
        self.bridge.command.assert_awaited_once()

    def test_resident_physics_junk_codec_bounds_slots_and_keeps_stock_class_names_only(self):
        sequence = "12"
        request = (sequence, transfer.LOCAL_ROLL, self.crate, sequence)
        frame = "\t".join((transfer.REPLY, "1", sequence, "connected", OBSERVATORY, self.crate,
                           sequence, "accepted", "rolled")) + "\nloot-traits\t1\tpermanent\t0\n"
        reply = runtime._parse_crate_outcome(frame + "loot-junk\t1\tProp_Bottle_Plastic_C\n", request)
        self.assertEqual(reply["outcome"]["junk"], [[1, "Prop_Bottle_Plastic_C"]])
        self.assertEqual(reply["outcome"]["items"], [])
        body = transfer.report_body(self.epoch, self.crate, reply["outcome"])
        self.assertEqual(transfer.decode_report(body, OBSERVATORY, resident=True)["junk"],
                         [[1, "Prop_Bottle_Plastic_C"]])
        with self.assertRaisesRegex(party.RuleError, "outcome_invalid"):
            transfer.decode_report(body, OBSERVATORY)
        for junk in ([], [[True, "Prop_Bottle_Plastic_C"]], [[2, "Prop_Bottle_Plastic_C"]],
                     [[0, "/Game/Props.Prop_Bottle_Plastic_C"]], [[0, "Prop_Bottle_Plastic_C;1:Other_C"]],
                     [[0, "A_C"], [0, "B_C"]], [[1, "A_C"], [0, "B_C"]]):
            with self.subTest(junk=junk), self.assertRaisesRegex(party.RuleError, "outcome_invalid"):
                transfer.decode_report(transfer.report_body(self.epoch, self.crate,
                                                            {**reply["outcome"], "junk": junk}),
                                       OBSERVATORY, resident=True)
        with self.assertRaisesRegex(party.RuleError, "outcome_invalid"):
            transfer.decode_report(transfer.report_body(self.epoch, self.crate, {
                **self.outcome, "junk": [[0, "A_C"], [1, "B_C"]]}), OBSERVATORY, resident=True)

    async def test_trunk_refusal_only_blocks_checkpoints_after_unverified_mutation(self):
        crate, = (name for name, area in native_loot.CRATES.items() if area == CROSSROADS
                  and name.endswith(":PersistentLevel.StaticMeshActor_1937"))
        self.host.last_game["map"] = CROSSROADS
        body = transfer.report_body(self.epoch, crate, {
            **self.outcome, "items": [], "typed": [], "trait_calls": 1, "lid_roll": 87.125,
        })
        for message, unsafe in (
            ("native_loot_outcome_vehicle_projection_unavailable", False),
            ("mutation_unverified_native_loot_outcome_vehicle", True),
            ("mutation_unverified_native_loot_outcome_respawn", True),
            ("mutation_unverified_native_loot_outcome_escrow_release", True),
        ):
            with self.subTest(message=message):
                self.host.native_checkpoint_unsafe = False

                def reject(action, pawn, target, slot, *args, **options):
                    request = ("1", action, pawn, target, slot, *args)
                    reply = (transfer.REPLY, "1", "1", "hosting", CROSSROADS, target, slot, "error", message)
                    return runtime._parse_crate_outcome("\t".join(reply) + "\n", request)

                self.bridge.command = AsyncMock(side_effect=reject)
                with self.assertRaisesRegex(party.RuleError, message):
                    await transfer.accept(self.host, self.bridge, "guest", body, "a" * 32, resident=True)
                self.assertIs(self.host.native_checkpoint_unsafe, unsafe)
                self.assertNotIn(crate, self.host.party.get(native_loot.STATE_KEY, {}))
                self.assertNotIn("guest", self.host.party["receipts"])
                self.bridge.command.assert_awaited_once()

    async def test_wrong_visit_and_ambiguous_items_do_not_touch_the_host_crate(self):
        body = transfer.report_body("f" * 32, self.crate, self.outcome)
        with self.assertRaisesRegex(party.RuleError, "scope_unavailable"):
            await transfer.accept(self.host, self.bridge, "guest", body, "a" * 32)
        self.outcome["items"] *= 2
        self.outcome["typed"] *= 2
        body = transfer.report_body(self.epoch, self.crate, self.outcome)
        with self.assertRaisesRegex(party.RuleError, "outcome_invalid"):
            await transfer.accept(self.host, self.bridge, "guest", body, "a" * 32)
        self.bridge.command.assert_not_awaited()

    async def test_replenished_guest_roll_refuses_old_operation_even_with_a_replay_receipt(self):
        operation = "a" * 32
        body = transfer.report_body(self.epoch, self.crate, self.outcome)
        await transfer.accept(self.host, self.bridge, "guest", body, operation)
        self.host.party[native_loot.RETIRED] = {operation: self.crate}
        del self.host.party[native_loot.STATE_KEY][self.crate]
        with self.assertRaisesRegex(party.RuleError, "roll_replenished"):
            await transfer.accept(self.host, self.bridge, "guest", body, operation)
        self.bridge.command.assert_awaited_once()

    async def test_guest_first_open_holds_the_old_roll_until_stock_revisit_is_resolved(self):
        observer = native_loot.ResidentCrateReplenishment()
        self.host.resident_crate_replenishment = observer
        self.host.resident_native_host = True
        self.host.last_game.update(save_scope="5" * 32, pawns={"local": {"name": "host pawn"}})
        old = transfer.observed_roll(self.crate, OBSERVATORY, "host", "a" * 32, self.outcome)
        self.host.party[native_loot.STATE_KEY] = {self.crate: old}
        self.assertEqual(native_loot.published_for_host(self.host, OBSERVATORY), {})

        statuses = iter((None, {self.crate: "unavailable"}, {self.crate: "replenished"}))

        async def native(action, *args, **options):
            if action == native_loot.REPLENISHMENT_CHECK:
                self.assertEqual(args[-1], self.crate)
                return {native_loot.REPLENISHMENT_RESULTS: next(statuses)}
            self.assertEqual(action, transfer.ADOPT)
            pawn, crate, slot, character, *rows = args
            self.assertEqual(character, "guest")
            return await self.adopt(action, pawn, crate, slot, *rows)

        self.bridge.command.side_effect = native
        body = transfer.report_body(self.epoch, self.crate, self.outcome)
        operation = "b" * 32
        await observer.sync(self.host, self.bridge)
        with self.assertRaisesRegex(party.RuleError, native_loot.REPLENISHMENT_PENDING):
            await transfer.accept(self.host, self.bridge, "guest", body, operation, resident=True)
        self.assertEqual(native_loot.published_for_host(self.host, OBSERVATORY), {})
        self.assertEqual(self.host.party[native_loot.STATE_KEY][self.crate], old)
        result = await transfer.accept(self.host, self.bridge, "guest", body, operation, resident=True)
        self.assertEqual(result["native_loot_roll"]["id"], operation)
        self.assertEqual(self.host.party[native_loot.RETIRED], {old["id"]: self.crate})
        self.assertEqual(native_loot.published_for_host(self.host, OBSERVATORY), {self.crate: result["native_loot_roll"]})
        self.assertEqual([call.args[0] for call in self.bridge.command.await_args_list],
                         [native_loot.REPLENISHMENT_CHECK] * 3 + [transfer.ADOPT])
        self.assertEqual([call.kwargs.get("skip_if_busy") for call in self.bridge.command.await_args_list],
                         [True, False, False, None])

    async def test_resident_crate_adoption_and_claim_settle_once_in_memory(self):
        await self.check_resident_adoption_and_claim()

    async def test_resident_crate_claim_recovers_the_typed_item_after_a_lost_reply(self):
        await self.check_resident_adoption_and_claim(lose_claim_reply=True)

    async def test_resident_discovered_crate_claim_survives_the_checkpoint_view(self):
        self.crate = (f"LootCrate_Small_BP_C /ExampleMod/Containers/SupplyCrate.SupplyCrate_C "
                      f"{OBSERVATORY}.Observitory_P:PersistentLevel.SupplyCrate_1")
        self.assertNotIn(self.crate, native_loot.CRATES)
        await self.check_resident_adoption_and_claim()
        checkpoint = native_loot.checkpoint_party(self.host.party)[native_loot.STATE_KEY][self.crate]
        self.assertNotIn("runtime_visit", checkpoint)
        self.assertTrue(checkpoint["items"][0]["claimed_by"])

    async def test_resident_runtime_crate_adoption_and_claim_settle_once_in_memory(self):
        self.crate = runtime_crate(3)
        self.assertFalse(transfer.supported(self.crate, "/Game/Maps/Intro/Intro_P", resident=True))
        await self.check_resident_adoption_and_claim()
        state = self.host.party
        self.assertEqual(state[native_loot.STATE_KEY][self.crate]["runtime_visit"], self.epoch)
        self.assertNotIn(self.crate, native_loot.checkpoint_party(state)[native_loot.STATE_KEY])
        self.host.last_game[native_loot.RUNTIME_ENDED] = {self.crate: True}
        body = transfer.report_body(self.epoch, self.crate, self.outcome)
        with self.assertRaisesRegex(party.RuleError, "runtime_crate_ended"):
            await transfer.accept(self.host, self.bridge, "friend", body, "c" * 32, resident=True)

    async def check_resident_adoption_and_claim(self, *, lose_claim_reply=False):
        character = str(uuid.UUID(int=1))
        operation = "a" * 32
        party.add_player(self.host.party, character)
        self.host.native_recipients = lambda: {character: {"connected": True, "pawn": "guest pawn"},
                                              "friend": {"connected": True, "pawn": "friend pawn"}}
        self.host.native_zones = True
        self.host.fixtures = False
        self.host.last_seen = time.monotonic()
        self.host.last_game.update(native_guest_save_retention=True, pawns={"guest": {"name": "guest pawn"}})
        self.host.checkpoint_native = AsyncMock()
        self.host.queue_guest_save = MagicMock()
        submitted = None

        async def command(action, pawn, crate, *arguments, **options):
            nonlocal submitted
            self.assertEqual((pawn, crate), ("guest pawn", self.crate))
            if action == transfer.ADOPT:
                slot, owner, guid, class_path, text = arguments
                self.assertEqual((owner, guid, class_path, text),
                                 (character, self.item["guid"], self.item["class_path"], "(Ammo=1)"))
                return {"map": OBSERVATORY, "state": "hosting", "crate": crate, "scope": slot, "message": "adopted"}
            guid, slot, x, y, z, mode, owner = arguments
            self.assertEqual((owner, guid, x, y, z, mode),
                             (character, self.item["guid"], "12", "30", "50", "defer-save"))
            if lose_claim_reply:
                identity = options.get("command_id"), pawn, crate, arguments
                if action == native_loot.CLAIM:
                    self.assertIsNone(submitted, "A lost reply must not run the claim again")
                    submitted = identity
                    raise LocalCommandReplyUnavailable("The stock pickup completed but its reply was lost")
                self.assertEqual(action, native_loot.CLAIM_RECOVER)
                self.assertEqual(submitted, identity)
                self.assertIsNotNone(identity[0])
            else:
                self.assertEqual(action, native_loot.CLAIM)
            return {"map": OBSERVATORY, "state": "hosting", native_loot.CLAIM_REPLY_BYTES: 1,
                    native_inventory_grant.PICKUP: {"guid": guid, "text": "(Ammo=1)"},
                    "native_loot": {"action": "claim", "map": OBSERVATORY, "pawn": pawn, "crate": crate,
                                    "escrow_slot": slot, "ok": True, "invoked": True, "status": "claimed",
                                    "retained": True}}

        self.bridge.command.side_effect = command
        body = transfer.report_body(self.epoch, self.crate, self.outcome)
        accepted = await transfer.accept(self.host, self.bridge, character, body, operation, resident=True)
        self.assertEqual(await transfer.accept(self.host, self.bridge, character, body, operation, resident=True), accepted)
        self.assertEqual(await transfer.accept(self.host, self.bridge, "friend", body, "c" * 32, resident=True), accepted)
        guid = self.item["guid"]
        identity = native_world_loot.crate_identity(operation, guid)
        target = f"{guid}@{self.crate}@item:{identity}@{self.epoch}"
        for wrong in (target[:-32] + "f" * 32, target.rsplit("@", 2)[0], target.replace(identity, "bad")):
            with self.assertRaisesRegex(party.RuleError, "native_loot_claim_visit_unavailable"):
                await native_loot.perform(self.host, self.bridge, character, "claim", wrong, "d" * 32,
                                          defer_save=True, resident=True)
        claimed = await native_loot.perform(self.host, self.bridge, character, "claim", target, "d" * 32,
                                            defer_save=True, resident=True)
        self.assertEqual(claimed["native_loot_claim"]["claimed_by"], character)
        self.assertEqual(await native_loot.perform(self.host, self.bridge, character, "claim", target, "d" * 32,
                                                   defer_save=True, resident=True), claimed)
        typed = claimed[native_inventory_grant.PICKUP]
        self.assertEqual((typed["guid"], typed["text"], typed["owner"], typed["epoch"]),
                         (self.item["guid"], "(Ammo=1)", character, self.epoch))
        self.assertNotIn(native_inventory_grant.PICKUP, self.host.party["receipts"][character][-1]["result"])
        self.assertEqual(self.bridge.command.await_count, 3 if lose_claim_reply else 2)
        self.assertFalse(self.host.stopping)
        self.assertFalse(self.host.native_checkpoint_unsafe)
        self.host.checkpoint_native.assert_not_awaited()
        self.host.queue_guest_save.assert_called_once_with(character, "guest pawn", game=self.host.last_game)

    async def test_runtime_projection_skips_missing_actor_and_rotates_past_a_stale_actor(self):
        missing, stale, ready = (runtime_crate(serial) for serial in (1, 2, 3))
        rolls = {crate: {"crate": crate, "map": OBSERVATORY} for crate in (ready, stale, missing)}
        game = {"state": "connected", "map": OBSERVATORY, "pawns": {"local": {"name": "guest pawn"}},
                "native_loot_crates": {crate: {"state": "ready"} for crate in (ready, stale)}}
        projected = {**game, "native_loot_crates": {ready: {"state": "exhausted", "map": OBSERVATORY, "crate": ready}}}
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[
            RuntimeError("native_loot_crate_input_scope_unavailable"), projected,
        ]))
        projection = native_world_loot.ResidentCrateProjection()
        old = await projection.sync(bridge, game, rolls, "scope")
        self.assertIs(old, game)
        self.assertEqual(bridge.command.await_count, 1)
        snapshot = await projection.sync(bridge, game, rolls, "scope")
        self.assertIs(snapshot, projected)
        self.assertEqual(bridge.command.await_count, 2)
        self.assertEqual([call.args[-1] for call in bridge.command.await_args_list], [stale, ready])

    async def test_runtime_projection_backs_off_until_fresh_readiness_or_roll(self):
        crate = runtime_crate(1)
        rolls = {crate: {"map": OBSERVATORY, "crate": crate, "id": "a" * 32}}
        game = {"state": "connected", "map": OBSERVATORY, "pawns": {"local": {"name": "guest pawn"}},
                "native_loot_crates": {crate: {"state": "ready"}}}
        bridge = SimpleNamespace(command=AsyncMock(
            side_effect=RuntimeError("native_loot_crate_input_scope_unavailable")))
        projection = native_world_loot.ResidentCrateProjection()
        clock = SimpleNamespace(now=0.)
        with patch.object(native_world_loot, "time", SimpleNamespace(monotonic=lambda: clock.now)):
            for tick in range(120):
                clock.now = tick / 20
                self.assertIs(await projection.sync(bridge, game, rolls, "scope"), game)
            self.assertEqual(bridge.command.await_count, 5)

            absent = {**game, "native_loot_crates": {}}
            self.assertIs(await projection.sync(bridge, absent, rolls, "scope"), absent)
            self.assertEqual(bridge.command.await_count, 5)
            self.assertIs(await projection.sync(bridge, game, rolls, "scope"), game)
            self.assertEqual(bridge.command.await_count, 6)

            projected = {**game, "native_loot_crates": {
                crate: {"state": "exhausted", "map": OBSERVATORY, "crate": crate}}}
            bridge.command.side_effect = None
            bridge.command.return_value = projected
            next_roll = {crate: {**rolls[crate], "id": "b" * 32}}
            self.assertIs(await projection.sync(bridge, game, next_roll, "scope"), projected)
            self.assertEqual(bridge.command.await_count, 7)

    async def test_resident_projection_exhausts_only_the_matching_persistent_stock_roll(self):
        recorded = self.crate
        untouched = next(crate for crate, area in native_loot.CRATES.items() if area == OBSERVATORY and crate != recorded)
        game = {"state": "connected", "map": OBSERVATORY, "pawns": {"local": {"name": "guest pawn"}},
                "native_loot_crates": {name: {"state": "ready"} for name in (untouched, recorded)}}
        reply = {**game, "native_loot_crates": {recorded: {"state": "exhausted", "map": OBSERVATORY, "crate": recorded}}}
        bridge = SimpleNamespace(command=AsyncMock(return_value=reply))
        rolls = {recorded: {"map": OBSERVATORY, "crate": recorded, "id": "a" * 32}}
        projection = native_world_loot.ResidentCrateProjection()
        self.assertIs(await projection.sync(bridge, game, rolls, "scope", local_crates={recorded}), game)
        bridge.command.assert_not_awaited()
        self.assertIs(await projection.sync(bridge, game, rolls, "scope"), reply)
        bridge.command.assert_awaited_once_with("native-resident-crate-project", OBSERVATORY, "scope", recorded,
                                                timeout=1, update_status=False, skip_if_busy=True)

        fresh_roll = {recorded: {**rolls[recorded], "id": "b" * 32}}
        self.assertIs(await projection.sync(bridge, game, fresh_roll, "scope"), reply)
        self.assertIs(await projection.sync(bridge, reply, fresh_roll, "scope"), reply)
        self.assertEqual(bridge.command.await_count, 2)

    async def test_remote_crate_frame_can_retry_on_the_next_update_after_a_lost_reply(self):
        client, scope = self.confirmed_pickup_client()
        game = client.last_game
        game["pawns"]["local"]["location"] = [12, 30, 50]
        metadata = client.resident_world_loot_metadata(scope)
        roll = transfer.observed_roll(self.crate, OBSERVATORY, "host", "a" * 32, self.outcome)
        rolls = {self.crate: roll}
        identity = native_world_loot.crate_identity(roll["id"], self.item["guid"])
        exhausted = {**game, "native_loot_crates": {
            self.crate: {"state": "exhausted", "map": OBSERVATORY, "crate": self.crate}}}
        submitted = []

        async def command(action, area, *args, **options):
            if action == "native-resident-crate-project":
                return exhausted
            self.assertEqual(action, native_world_loot.FRAME)
            epoch, scoped, row = args
            self.assertEqual(scoped, metadata)
            self.assertTrue(row.startswith(identity + "|"))
            submitted.append(args)
            if len(submitted) == 1:
                raise LocalCommandReplyUnavailable("missed remote item frame")
            return {native_world_loot.FRAME_REPLY: ("connected", area, scope[3]),
                    native_world_loot.KEY: {identity: {"id": identity, "epoch": epoch}},
                    native_world_loot.ERROR_KEY: {}, native_world_loot.PHYSICS: {}}

        bridge = SimpleNamespace(command=AsyncMock(side_effect=command))
        projection = native_world_loot.Projection()
        clock = SimpleNamespace(now=10.)
        with patch.object(native_world_loot, "time", SimpleNamespace(monotonic=lambda: clock.now)):
            with self.assertRaisesRegex(LocalCommandReplyUnavailable, "missed remote item frame"):
                await projection.sync(bridge, game, rolls, scope[0], self.epoch, active=True, resident=metadata)
            clock.now += .05
            projected = await projection.sync(bridge, game, rolls, scope[0], self.epoch, active=True, resident=metadata)
            self.assertIn(identity, projected[native_world_loot.KEY])
            clock.now += .05
            self.assertIn(identity, (await projection.sync(
                bridge, projected, rolls, scope[0], self.epoch, active=True, resident=metadata))[native_world_loot.KEY])
        self.assertEqual(len(submitted), 2)
        self.assertEqual(submitted[0], submitted[1])
        self.assertEqual(bridge.command.await_count, 3)

    async def test_rejoined_stock_connection_reapplies_crate_and_discards_an_old_item_frame(self):
        owner = uuid.UUID(int=1)
        pawn = f"Player_FP_C {OBSERVATORY}.Observitory_P:PersistentLevel.Player_FP_C_1"
        scope = "c" * 32, self.epoch, OBSERVATORY, pawn
        game = {"state": "connected", "map": OBSERVATORY, "save_scope": owner.hex, "sequence": 4,
                "pawns": {"local": {"name": pawn, "location": [12, 30, 50]}}, NATIVE_RESIDENT_GUEST_STATUS: True}
        transport = SimpleNamespace(address=("127.0.0.1", 7780), connected=True, game_access=True,
                                    take_loot_motion=lambda: ())
        bridge = SimpleNamespace(command=AsyncMock())
        client = service.Client(MagicMock(), transport, {"native_zones": True, "native_loot_input": True}, bridge)
        client.host_session, client.zone_epoch, client.expected_zone = scope[:3]
        client.stock_interaction_scope = lambda: scope
        client._complete_game_link(game)
        client.gameplay_seen = time.monotonic()
        roll = transfer.observed_roll(self.crate, OBSERVATORY, "host", "a" * 32, self.outcome)
        client.gameplay[native_loot.STATE_KEY] = {self.crate: roll}
        identity = native_world_loot.crate_identity(roll["id"], self.item["guid"])
        next_connection = {**game, "sequence": 8}
        latest_connection = {**game, "sequence": 12}
        replace_during = None

        async def command(action, area, *args, **options):
            previous = client.last_game
            if action == replace_during:
                client._complete_game_link(latest_connection)
            if action == "native-resident-crate-project":
                return {**previous, "native_loot_crates": {
                    self.crate: {"state": "exhausted", "map": OBSERVATORY, "crate": self.crate}}}
            self.assertEqual(action, native_world_loot.FRAME)
            return {native_world_loot.FRAME_REPLY: ("connected", area, pawn),
                    native_world_loot.KEY: {identity: {"actor": self.item["actor"], "epoch": args[0]}},
                    native_world_loot.ERROR_KEY: {}, native_world_loot.PHYSICS: {}}

        bridge.command.side_effect = command
        with patch.object(native_world_loot, "time", SimpleNamespace(monotonic=lambda: 100.)):
            await client.project_world_loot()
            await client.project_world_loot()
            self.assertIn(identity, client.last_game[native_world_loot.KEY])
            self.assertEqual(bridge.command.await_count, 2)
            collected = native_world_loot.crate_identity(roll["id"], "F" * 32)
            client.world_loot._remember_retirement(collected)

            client._complete_game_link(next_connection)
            carry = client.world_loot.with_resident_readbacks
            self.assertIs(carry(next_connection, scope[0], self.epoch), next_connection)
            replace_during = native_world_loot.FRAME
            await client.project_world_loot()
            self.assertIs(client.last_game, latest_connection)
            self.assertIs(carry(latest_connection, scope[0], self.epoch), latest_connection)

            replace_during = "native-resident-crate-project"
            latest_connection = {**game, "sequence": 16}
            await client.project_world_loot()
            self.assertIs(client.last_game, latest_connection)
            self.assertEqual(bridge.command.await_count, 5)

            replace_during = None
            await client.project_world_loot()
            self.assertIn(identity, client.last_game[native_world_loot.KEY])
            self.assertIn(collected, client.world_loot.retired)
        self.assertEqual([entry.args[0] for entry in bridge.command.await_args_list],
                         ["native-resident-crate-project", native_world_loot.FRAME] * 2
                         + ["native-resident-crate-project"] * 2 + [native_world_loot.FRAME])

    async def test_discovered_stream_roll_projects_again_after_its_actor_unloads(self):
        variant = "/ExampleMod/Containers/SupplyCrate.SupplyCrate_C"
        crate = f"LootCrate_Small_BP_C {variant} {OBSERVATORY}|{STREAM_LEVEL}.SupplyCrate_1"
        item = {**self.item, "actor": f"Item_Bandage_C {STREAM_LEVEL}.Item_Bandage_C_11"}
        outcome = {**self.outcome, "items": [item]}
        body = transfer.report_body(self.epoch, crate, outcome)
        self.assertEqual(transfer.decode_report(body, OBSERVATORY, resident=True)["items"], [item])
        with self.assertRaisesRegex(party.RuleError, "outcome_invalid"):
            transfer.decode_report(body, CROSSROADS, resident=True)
        with self.assertRaisesRegex(party.RuleError, "outcome_invalid"):
            transfer.decode_report(body.replace(".Item_Bandage_C_11", ".Item_Bandage_C_11:Invalid"),
                                   OBSERVATORY, resident=True)
        rolls = {crate: transfer.observed_roll(crate, OBSERVATORY, "guest", "a" * 32, outcome)}
        game = {"state": "connected", "map": OBSERVATORY, "pawns": {"local": {"name": "guest pawn"}}}
        opened = {**game, "native_loot_crates": {crate: {"state": "exhausted", "map": OBSERVATORY, "crate": crate}}}
        self.assertEqual(list(native_world_loot._crate_items(rolls, OBSERVATORY, {})), [])
        self.assertEqual(len(list(native_world_loot._crate_items(rolls, OBSERVATORY, opened["native_loot_crates"]))), 1)
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[opened,
            RuntimeError("native_loot_crate_input_scope_unavailable"), opened]))
        projection = native_world_loot.ResidentCrateProjection()
        self.assertIs(await projection.sync(bridge, game, rolls, "scope"), opened)
        self.assertIs(await projection.sync(bridge, opened, rolls, "scope"), opened)
        self.assertIs(await projection.sync(bridge, game, rolls, "scope"), game)
        projection.retry[crate] = (0., .25, (rolls[crate]["id"], None))
        self.assertIs(await projection.sync(bridge, game, rolls, "scope"), opened)
        self.assertEqual([call.args[-1] for call in bridge.command.await_args_list], [crate] * 3)

    async def test_resident_vehicle_projects_the_confirmed_lid_and_open_lock(self):
        crate = next(name for name, area in native_loot.CRATES.items()
                     if area == CROSSROADS and name.startswith("Loot_Car_02_BP_C "))
        self.assertTrue(transfer.supported(crate, CROSSROADS, resident=True))
        self.assertFalse(transfer.supported(crate, CROSSROADS))
        game = {"state": "connected", "map": CROSSROADS, "pawns": {"local": {"name": "guest pawn"}}}
        frame = {**game, "native_loot_crates": {crate: {"state": "exhausted", "map": CROSSROADS,
                                                     "crate": crate, "lid_roll": 89.0}}}
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[
            frame, {**frame, native_loot.VEHICLE_LOCKS: {crate: False}},
        ]))
        projection = native_world_loot.ResidentCrateProjection()
        roll = {"map": CROSSROADS, "crate": crate, "id": "a" * 32}
        for invalid in (None, 93.0):
            self.assertIs(await projection.sync(bridge, game, {crate: dict(roll, lid_roll=invalid)}, "scope"), game)
        bridge.command.assert_not_awaited()
        rolls = {crate: dict(roll, lid_roll=89.0)}
        with self.assertRaisesRegex(RuntimeError, "trunk lock"):
            await projection.sync(bridge, game, rolls, "scope")
        reply = await projection.sync(bridge, game, rolls, "scope")
        self.assertEqual(reply[native_loot.VEHICLE_LOCKS], {crate: False})
        self.assertEqual(bridge.command.await_count, 2)
        bridge.command.assert_awaited_with("native-resident-crate-project", CROSSROADS, "scope", crate, "89.0",
                                          timeout=1, update_status=False, skip_if_busy=True)

    async def test_contested_stock_trunk_replaces_the_earlier_provisional_lid(self):
        crate = next(name for name, area in native_loot.CRATES.items()
                     if area == CROSSROADS and name.startswith("Loot_Car_02_BP_C "))
        game = {"state": "connected", "map": CROSSROADS, "pawns": {"local": {"name": "guest pawn"}}}
        projection = native_world_loot.ResidentCrateProjection()

        async def command(_action, area, _scope, target, angle, **_options):
            return {**game, native_loot.VEHICLE_LOCKS: {target: False},
                    "native_loot_crates": {target: {"map": area, "crate": target, "state": "exhausted",
                                                    "lid_roll": float(angle)}}}

        bridge = SimpleNamespace(command=AsyncMock(side_effect=command))
        stock = {"map": CROSSROADS, "crate": crate, "items": []}
        local = {crate: {**stock, "id": "a" * 32, "opener": "guest", "lid_roll": 86.0}}
        winner = {crate: {**stock, "id": "b" * 32, "opener": "friend", "lid_roll": 89.0}}
        await projection.sync(bridge, game, local, "scope")
        await projection.sync(bridge, game, winner, "scope")
        self.assertIs(await projection.sync(bridge, game, winner, "scope"), game)
        self.assertEqual([call.args[-1] for call in bridge.command.await_args_list], ["86.0", "89.0"])

    async def test_discovered_trunk_uses_the_same_roll_and_lid_after_its_level_returns(self):
        family = "Loot_Car_02_BP_C"
        asset = "/Game/CoopFixtures/DeliveryCar.DeliveryCar_C"
        path = f"{OBSERVATORY}|{STREAM_LEVEL}.DeliveryCar_C_4"
        crate = f"{family} {asset} {path}"
        self.assertTrue(native_loot.resident_vehicle(crate, OBSERVATORY))
        self.assertTrue(native_loot.lockable_container(crate, OBSERVATORY))
        self.assertFalse(native_loot.resident_vehicle(crate, CROSSROADS))
        self.assertFalse(native_loot.resident_vehicle(f"{family} {asset} runtime:{OBSERVATORY}:4", OBSERVATORY))
        outcome = {**self.outcome, "items": [], "typed": [], "lid_roll": 88.0}
        body = transfer.report_body(self.epoch, crate, outcome)
        result = transfer.decode_report(body, OBSERVATORY, resident=True)
        self.assertEqual(result["lid_roll"], 88.0)
        with self.assertRaisesRegex(party.RuleError, "outcome_invalid"):
            invalid = transfer.report_body(self.epoch, crate, {**outcome, "lid_roll": 92.0})
            transfer.decode_report(invalid, OBSERVATORY, resident=True)

        game = {"state": "connected", "map": OBSERVATORY, "pawns": {"local": {"name": "guest pawn"}}}
        ready = {**game, "native_loot_crates": {crate: {"map": OBSERVATORY, "crate": crate, "state": "ready"}}}
        opened = {**game, native_loot.VEHICLE_LOCKS: {crate: False},
                  "native_loot_crates": {crate: {"map": OBSERVATORY, "crate": crate, "state": "exhausted",
                                                "lid_roll": 88.0}}}
        bridge = SimpleNamespace(command=AsyncMock(return_value=opened))
        projection = native_world_loot.ResidentCrateProjection()
        rolls = {crate: transfer.observed_roll(crate, OBSERVATORY, "friend", "a" * 32, result)}
        self.assertIs(await projection.sync(bridge, ready, rolls, "scope"), opened)
        self.assertIs(await projection.sync(bridge, opened, rolls, "scope"), opened)
        self.assertIs(await projection.sync(bridge, game, rolls, "scope"), game)
        self.assertIs(await projection.sync(bridge, ready, rolls, "scope"), opened)
        self.assertEqual(bridge.command.await_args_list, [call(
            "native-resident-crate-project", OBSERVATORY, "scope", crate, "88.0",
            timeout=1, update_status=False, skip_if_busy=True,
        )] * 2)

    async def test_resident_press_reads_cached_outcome_only_for_the_exact_current_visit(self):
        session, character = "d" * 32, uuid.UUID(int=1)
        pawn = f"Player_FP_C {OBSERVATORY}.Observitory_P:PersistentLevel.Player_FP_C_1"
        scope = session, self.epoch, OBSERVATORY, pawn
        client = service.Client.__new__(service.Client)
        client.invite = {"native_loot_input": True, "character_id": str(character)}
        client.host_session, client.zone_epoch = session, self.epoch
        client.last_game = {"state": "connected", "map": OBSERVATORY, "save_scope": character.hex,
                            NATIVE_RESIDENT_GUEST_STATUS: True}
        client.control = MagicMock()
        client.trace_crate_timing = False
        client.stock_interaction_scope = lambda: scope
        client.provisional_crate_rolls = {}
        client.world_loot_wake = asyncio.Event()
        client.gameplay = {}
        client.bridge = runtime.Bridge(None, None)
        client.bridge.command = AsyncMock(return_value={"outcome": self.outcome})
        client.world_loot = native_world_loot.Projection()
        client.stack_drop_projection = SimpleNamespace(admission=0)
        records = []
        client.bridge.local_bridge = SimpleNamespace(
            input_ready=lambda: bool(records),
            read_input=lambda limit: [records.pop(0) for _ in range(min(limit, len(records)))],
        )
        prefix = "\t".join(("native-resident-crate-press", session, self.epoch, character.hex,
                            OBSERVATORY, pawn, "7", self.crate)).encode()
        header = f"{transfer.REPLY}\t1\t7\tconnected\t{OBSERVATORY}\t{self.crate}\t7".encode()
        accepted = (header + b"\taccepted\trolled\nloot-traits\t1\tpermanent\t0\n"
                    + f"native-loot-item\t{self.item['actor']}\t{self.item['class_path']}\t{self.item['guid']}"
                      f"\t1\t12\t30\t50\t0\t0\t0\t1\t1\t1\nloot-typed\t{self.item['guid']}\t(Ammo=1)".encode())
        refused = header + b"\terror\tnative_loot_stock_refused"

        async def report(action, operation, body):
            self.assertEqual((action, transfer.decode_report(body, OBSERVATORY)["epoch"]),
                             (transfer.REPORT, self.epoch))
            return {"native_loot_roll": transfer.observed_roll(self.crate, OBSERVATORY, str(character),
                                                              operation, self.outcome)}

        client.gameplay_action = AsyncMock(side_effect=report)
        for label, reply, source in (
            ("inline", accepted, "memory_input"),
            ("refused", refused, None),
            ("absent", b"", "bridge_command"),
            ("oversized", refused + b"x" * CRATE_OUTCOME_INPUT_LIMIT, "bridge_command"),
            ("wrong nonce", accepted.replace(b"\t1\t7\tconnected", b"\t1\t6\tconnected"), "bridge_command"),
            ("wrong press", accepted.replace(b"\t7\taccepted", b"\t6\taccepted"), "bridge_command"),
            ("invalid refusal", refused + b"\nloot-traits\t0\tnone\t0", "bridge_command"),
            ("unknown status", refused.replace(b"\terror\t", b"\tbroken\t"), "bridge_command"),
            ("invalid encoding", accepted + b"\xff", "bridge_command"),
            ("invalid typed item", accepted.replace(b"(Ammo=1)", b"(Ammo=1"), "bridge_command"),
        ):
            with self.subTest(label=label):
                client.bridge.command.reset_mock()
                client.gameplay_action.reset_mock()
                client.control.event.reset_mock()
                records.extend([
                    stale + b"\n" + accepted
                    for stale in (prefix.replace(self.epoch.encode(), b"f" * 32),
                                  prefix.replace(character.hex.encode(), b"c" * 32),
                                  prefix.replace(pawn.encode(), pawn.replace("_1", "_2").encode()))
                ])
                records.append(prefix + b"\n" + reply if reply else prefix)
                await client.service_crate_interaction(scope)
                if source == "bridge_command":
                    client.bridge.command.assert_awaited_once_with(transfer.LOCAL_ROLL, self.crate, "7",
                                                                  timeout=3, update_status=False)
                else:
                    client.bridge.command.assert_not_awaited()
                if source is None:
                    client.gameplay_action.assert_not_awaited()
                    self.assertEqual(client.control.event.call_args.kwargs["reason"], "native_loot_stock_refused")
                else:
                    client.gameplay_action.assert_awaited_once()
                    rolled = next(call for call in client.control.event.call_args_list
                                  if call.args == ("native_loot_locally_rolled",))
                    self.assertEqual(rolled.kwargs["outcome_source"], source)
                self.assertEqual(client.provisional_crate_rolls, {})
        client.gameplay_action.reset_mock()
        client.bridge.command.return_value = {"message": "unavailable"}
        with self.assertRaisesRegex(party.RuleError, "native_loot_outcome_unavailable"):
            await client.open_stock_crate(scope, "b" * 32, self.crate, 8)
        client.gameplay_action.assert_not_awaited()

        operation = "c" * 32
        receipt = {"native_loot_roll": transfer.observed_roll(self.crate, OBSERVATORY, str(character),
                                                             operation, self.outcome)}
        client.bridge.command.reset_mock()
        client.gameplay_action.side_effect = [party.RuleError(native_loot.REPLENISHMENT_PENDING), receipt]
        self.assertEqual(await client.open_stock_crate(scope, operation, self.crate, 9, {"outcome": self.outcome}), receipt)
        first, second = client.gameplay_action.await_args_list
        self.assertEqual(first, second)
        self.assertEqual(first.args[:2], (transfer.REPORT, operation))
        client.bridge.command.assert_not_awaited()

    async def test_ordinary_crate_reuses_its_roll_after_busy_bridge_and_lost_host_reply(self):
        client, scope = self.confirmed_pickup_client()
        client.bridge.local_bridge = object()
        client.provisional_crate_rolls = {}
        client.trace_crate_timing = False
        client.world_loot_wake = asyncio.Event()
        client.world_loot = native_world_loot.Projection()
        client.stack_drop_projection = SimpleNamespace(admission=0)
        client.gameplay = {}
        owner = client.invite["character_id"]
        party.add_player(self.host.party, owner)
        self.host.native_recipients = lambda: {owner: {"connected": True, "pawn": "guest pawn"}}
        operation = "a" * 32
        adopted = False

        async def adopt(action, pawn, crate, slot, character, *items, **options):
            nonlocal adopted
            self.assertEqual((action, pawn, crate, character), (transfer.ADOPT, "guest pawn", self.crate, owner))
            if self.bridge.command.await_count == 1:
                raise LocalCommandNotSubmitted("host bridge occupied")
            self.assertFalse(adopted)
            adopted = True
            return {"map": OBSERVATORY, "state": "hosting", "crate": crate, "scope": slot, "message": "adopted"}

        self.bridge.command.side_effect = adopt
        issued = []

        async def send(action, nonce, report):
            issued.append((action, nonce, report))
            _, local, settlement = client.provisional_crate_rolls[self.crate]
            self.assertEqual((local["id"], local["items"]), (operation, self.outcome["items"]))
            self.assertFalse(settlement.done())
            result = await transfer.accept(self.host, self.bridge, owner, report, nonce, resident=True)
            if len(issued) == 2:
                raise link.ActionTimeout("host reply lost after adoption")
            client.gameplay[native_loot.STATE_KEY] = {self.crate: result["native_loot_roll"]}
            return result

        client.gameplay_action = AsyncMock(side_effect=send)
        result = await client.open_stock_crate(scope, operation, self.crate, 9, {"outcome": self.outcome})
        self.assertEqual(issued, [(transfer.REPORT, operation, issued[0][2])] * 3)
        self.assertEqual(result["native_loot_roll"], client.gameplay[native_loot.STATE_KEY][self.crate])
        self.assertEqual([row["id"] for row in self.host.party["receipts"][owner]], [operation])
        self.assertFalse(self.host.native_checkpoint_unsafe)
        self.assertFalse(client.provisional_crate_rolls)
        client.bridge.command.assert_not_awaited()
        self.assertEqual(self.bridge.command.await_count, 2)

    async def test_early_pickup_resumes_on_exact_roll_reply_before_the_world_snapshot(self):
        client, scope = self.confirmed_pickup_client()
        client.bridge.local_bridge = object()
        client.provisional_crate_rolls = {}
        client.trace_crate_timing = False
        client.world_loot_wake = asyncio.Event()
        client.world_loot = native_world_loot.Projection()
        client.gameplay = {}
        client.stock_pickup_slots = asyncio.Semaphore(1)
        client.suspended = False
        client._same_stock_input_visit = lambda *_: True
        opening = "a" * 32
        claim = "b" * 32
        guid = self.item["guid"]
        identity = native_world_loot.crate_identity(opening, guid)
        owner = client.invite["character_id"]
        roll = transfer.observed_roll(self.crate, OBSERVATORY, owner, opening, self.outcome)
        reported = asyncio.Event()
        requested = asyncio.Event()
        finish = asyncio.Event()
        claims = []

        async def send(action, operation, target, **options):
            if action == transfer.REPORT:
                self.assertEqual(operation, opening)
                reported.set()
                await finish.wait()
                return {"native_loot_roll": roll}
            self.assertEqual((action, operation, target), (
                native_loot.CLAIM, claim, f"{guid}@{self.crate}@{opening}@{scope[1]}"))
            claims.append(operation)
            if not requested.is_set():
                requested.set()
                raise ValueError(native_loot.CLAIM_ORIGIN_PENDING)
            self.assertEqual(client.gameplay, {})
            return {"picked": guid}

        client.gameplay_action = AsyncMock(side_effect=send)
        async with asyncio.timeout(2), asyncio.TaskGroup() as group:
            group.create_task(client.open_stock_crate(scope, opening, self.crate, 2, {"outcome": self.outcome}))
            await reported.wait()
            pickup = group.create_task(client.claim_world_loot(
                scope, claim, (scope[1], identity), native_loot.CLAIM, f"{guid}@{self.crate}"))
            await requested.wait()
            finish.set()
        self.assertEqual(pickup.result(), {"picked": guid})
        self.assertEqual(claims, [claim, claim])
        client.bridge.command.assert_not_awaited()

    def test_resident_crate_and_pickup_inputs_keep_separate_scoped_queues(self):
        bridge = runtime.Bridge(None, None)
        session, scope, projection, identity = "c" * 32, "d" * 32, "1" * 32, "2" * 32
        pawn = f"Player_FP_C {OBSERVATORY}.Observitory_P:PersistentLevel.Player_FP_C_1"
        owner = (session, self.epoch, scope, OBSERVATORY, pawn)
        body = "\t".join(owner)
        crate = f"native-resident-crate-press\t{body}\t7\t{self.crate}".encode()
        host = f"native-resident-crate-host\t{scope}\t{OBSERVATORY}\t{pawn}\t9\t{self.crate}".encode()
        pickup = f"native-resident-world-loot-press\t{body}\t{projection}\t{identity}\t8".encode()
        heard = pickup.rsplit(b"\t", 1)[0] + b"\t11:heard"
        records = [crate, pickup, heard, heard + b":heard", crate.replace(b"Pawn", b"Wrong").replace(b"_FP_", b"_AI_"),
                   pickup.replace(b"\t8", b"\t0"), host, host.replace(b"\t9\t", b"\t0\t"),
                   host.replace(scope.encode(), b"0" * 32), b"interact\t3"]
        bridge.local_bridge = SimpleNamespace(input_ready=lambda: bool(records),
                                             read_input=lambda limit: [records.pop(0) for _ in range(min(limit, len(records)))])
        self.assertEqual(bridge.resident_crate_presses(), [(*owner, 7, self.crate, None)])
        self.assertTrue(bridge.stock_interaction_ready())
        self.assertEqual(bridge.resident_world_loot_presses(), [
            (*owner, projection, identity, 8, False), (*owner, projection, identity, 11, True),
        ])
        self.assertTrue(bridge.resident_host_crate_ready())
        self.assertEqual(bridge.resident_host_crate_presses(), [(scope, OBSERVATORY, pawn, 9, self.crate)])
        self.assertFalse(bridge.resident_host_crate_ready())
        self.assertEqual(len(bridge.interactions()), 1)
        self.assertFalse(bridge.stock_interaction_ready())

    async def test_confirmed_local_crate_keeps_its_first_item_frame_ahead_of_other_lids(self):
        client, scope = self.confirmed_pickup_client()
        client.invite["native_loot_input"] = True
        client.last_game["pawns"]["local"]["location"] = [3000, 30, 50]
        client.bridge.local_bridge = object()
        client.transport = SimpleNamespace(connected=True, game_access=True, take_loot_motion=lambda: ())
        client.stopping = client.needs_travel = client.server_transitioning = client.trace_crate_timing = False
        client.gameplay_seen, client.world_loot_wake = time.monotonic(), asyncio.Event()
        client.stack_drop_projection = SimpleNamespace(admission=0)
        client.provisional_crate_rolls = {}
        client.loot_motion_playback = SimpleNamespace(frame=lambda *args, **kwargs: None)
        client.world_loot = native_world_loot.Projection()
        metadata = client.resident_world_loot_metadata(scope)
        other = next(crate for crate, area in native_loot.CRATES.items()
                     if area == OBSERVATORY and crate.startswith("LootCabnet_Large_BP_C "))
        operation, owner = "a" * 32, client.invite["character_id"]
        local = transfer.observed_roll(self.crate, OBSERVATORY, owner, operation, self.outcome)
        remote = transfer.observed_roll(other, OBSERVATORY, "host", "b" * 32, {**self.outcome, "items": []})
        client.gameplay = {native_loot.STATE_KEY: {other: remote}}

        async def confirm(action, nonce, target):
            self.assertEqual((action, nonce), (transfer.REPORT, operation))
            client.gameplay[native_loot.STATE_KEY][self.crate] = local
            return {"native_loot_roll": local}

        client.gameplay_action = AsyncMock(side_effect=confirm)
        await client.open_stock_crate(scope, operation, self.crate, 1, {"outcome": self.outcome})
        self.assertFalse(client.provisional_crate_rolls)
        identity = native_world_loot.crate_identity(operation, self.item["guid"])
        submitted = []

        async def command(action, area, *args, **options):
            self.assertEqual(area, OBSERVATORY)
            submitted.append(action)
            if action == native_world_loot.FRAME:
                epoch, scoped, row = args
                self.assertEqual(scoped, metadata)
                self.assertTrue(row.startswith(identity + "|"))
                if len(submitted) == 1:
                    raise LocalCommandReplyUnavailable("missed first item frame")
                return {native_world_loot.FRAME_REPLY: ("connected", area, scope[3]),
                        native_world_loot.KEY: {identity: {"id": identity, "epoch": epoch}},
                        native_world_loot.ERROR_KEY: {}, native_world_loot.PHYSICS: {}}
            self.assertEqual((action, args), ("native-resident-crate-project", (metadata, other)))
            return {**client.last_game, "native_loot_crates": {
                other: {"state": "exhausted", "map": OBSERVATORY, "crate": other}}}

        client.bridge.command.side_effect = command
        await client.project_world_loot()
        await client.project_world_loot()
        self.assertIn(identity, client.last_game[native_world_loot.KEY])
        await client.project_world_loot()
        self.assertEqual(submitted, [native_world_loot.FRAME, native_world_loot.FRAME, "native-resident-crate-project"])

    async def test_winning_remote_roll_and_new_admission_ignore_old_local_crate_receipt(self):
        client, scope = self.confirmed_pickup_client()
        game = client.last_game
        game["pawns"]["local"]["location"] = [12, 30, 50]
        metadata = client.resident_world_loot_metadata(scope)
        roll = transfer.observed_roll(self.crate, OBSERVATORY, client.invite["character_id"], "a" * 32, self.outcome)

        async def command(action, area, *args, **options):
            if action == "native-resident-crate-project":
                self.assertEqual((area, args), (OBSERVATORY, (metadata, self.crate)))
                return {**game, "native_loot_crates": {
                    self.crate: {"state": "exhausted", "map": OBSERVATORY, "crate": self.crate}}}
            self.assertEqual(action, native_world_loot.FRAME)
            return {native_world_loot.FRAME_REPLY: ("connected", area, scope[3]),
                    native_world_loot.KEY: {}, native_world_loot.ERROR_KEY: {}, native_world_loot.PHYSICS: {}}

        client.bridge.command.side_effect = command
        for generation, winner in (("admission", {**roll, "id": "b" * 32, "opener": "host"}),
                                   ("new-admission", roll)):
            with self.subTest(generation=generation):
                world_loot = native_world_loot.Projection()
                world_loot.note_local_crate_open("admission", metadata, roll)
                client.bridge.command.reset_mock()
                await world_loot.sync(client.bridge, game, {self.crate: winner}, generation, self.epoch,
                                      active=True, resident=metadata)
                self.assertEqual([call.args[0] for call in client.bridge.command.await_args_list],
                                 ["native-resident-crate-project", native_world_loot.FRAME])

    async def test_vehicle_roll_shows_local_items_before_confirmed_lid_readback(self):
        client, scope = self.confirmed_pickup_client()
        game = client.last_game
        game["pawns"]["local"]["location"] = [3000, 30, 50]
        metadata = client.resident_world_loot_metadata(scope)
        trunk = next(crate for crate, area in native_loot.CRATES.items()
                     if area == OBSERVATORY and native_loot.resident_vehicle(crate, area))
        outcome = {**self.outcome, "lid_roll": 86.0}
        local = transfer.observed_roll(trunk, OBSERVATORY, client.invite["character_id"], "a" * 32, outcome)
        identity = native_world_loot.crate_identity(local["id"], self.item["guid"])
        world_loot = native_world_loot.Projection()
        world_loot.note_local_crate_open("admission", metadata, local)

        async def command(action, area, *args, **options):
            if action == native_world_loot.FRAME:
                epoch, scoped, row = args
                self.assertEqual(scoped, metadata)
                self.assertTrue(row.startswith(identity + "|"))
                return {native_world_loot.FRAME_REPLY: ("connected", area, scope[3]),
                        native_world_loot.KEY: {identity: {"id": identity, "epoch": epoch}},
                        native_world_loot.ERROR_KEY: {}, native_world_loot.PHYSICS: {}}
            self.assertEqual((action, args), ("native-resident-crate-project", (metadata, trunk, "86.0")))
            return {**game, native_loot.VEHICLE_LOCKS: {trunk: False}, "native_loot_crates": {
                trunk: {"state": "exhausted", "map": OBSERVATORY, "crate": trunk, "lid_roll": 86.0}}}

        client.bridge.command.side_effect = command
        first = await world_loot.sync(client.bridge, game, {trunk: local}, "admission", self.epoch,
                                      active=True, resident=metadata)
        self.assertEqual([entry.args[0] for entry in client.bridge.command.await_args_list], [native_world_loot.FRAME])
        self.assertIn(identity, first[native_world_loot.KEY])
        await world_loot.sync(client.bridge, first, {trunk: local}, "admission", self.epoch,
                              active=True, resident=metadata)
        self.assertEqual([entry.args[0] for entry in client.bridge.command.await_args_list],
                         [native_world_loot.FRAME, "native-resident-crate-project"])

    async def test_local_crate_preview_survives_stale_position_and_newer_same_visit_status(self):
        session, owner, operation = "c" * 32, uuid.UUID(int=1), "a" * 32
        pawn = f"Player_FP_C {OBSERVATORY}.Observitory_P:PersistentLevel.Player_FP_C_1"
        scope = session, self.epoch, OBSERVATORY, pawn
        metadata = "@".join((session, self.epoch, owner.hex, pawn))
        game = {"state": "connected", "map": OBSERVATORY, "save_scope": owner.hex, "sequence": 4,
                "pawns": {"local": {"name": pawn, "location": [3000, 30, 50]}}, NATIVE_RESIDENT_GUEST_STATUS: True}
        next_frame = {**game, "sequence": 5, "native_health": {"current": 14}}
        roll = transfer.observed_roll(self.crate, OBSERVATORY, str(owner), operation, self.outcome)
        identity = native_world_loot.crate_identity(operation, self.item["guid"])
        submitted, resume = asyncio.Event(), asyncio.Event()

        async def command(payload, timeout, **options):
            nonce, action, area, projected, scoped, row = payload.decode().strip().split("\t")
            self.assertEqual((action, area, scoped), (native_world_loot.FRAME, OBSERVATORY, metadata))
            self.assertTrue(row.startswith(identity + "|"))
            submitted.set()
            await resume.wait()
            return (f"{native_world_loot.FRAME_REPLY}\t1\t{nonce}\tconnected\t{area}\t{pawn}\t{projected}\t"
                    f"accepted\tstock world loot synchronized\n{native_world_loot.ROW}\t{area}\t{projected}\t{identity}\t"
                    f"{pawn}\t{self.item['actor']}\t0\t{self.item['class_path']}\n")

        bridge = runtime.Bridge(None, None)
        bridge.local_bridge = SimpleNamespace(command=AsyncMock(side_effect=command))
        client = service.Client.__new__(service.Client)
        client.last_game, client.bridge = game, bridge
        client.invite = {"native_loot_input": True}
        client.host_session, client.zone_epoch, client.expected_zone = scope[:3]
        client.transport = SimpleNamespace(connected=True, game_access=True, take_loot_motion=lambda: ())
        client.stopping = client.needs_travel = client.server_transitioning = client.trace_crate_timing = False
        client.gameplay, client.gameplay_seen = {}, time.monotonic()
        client.guest_inventory_bootstrap = SimpleNamespace(ready=lambda _: True)
        client.loot_motion_playback = SimpleNamespace(frame=lambda *args, **kwargs: None)
        client.stack_drop_projection = SimpleNamespace(admission=0)
        client.world_loot = native_world_loot.Projection()
        settling = asyncio.get_running_loop().create_future()
        client.provisional_crate_rolls = {self.crate: (scope, roll, settling)}

        projection = asyncio.create_task(client.project_world_loot())
        try:
            await asyncio.wait_for(submitted.wait(), timeout=1)
            client.last_game = next_frame
        finally:
            resume.set()
            await projection

        observed = client.last_game
        self.assertEqual(observed["sequence"], 5)
        self.assertEqual(observed["native_health"], next_frame["native_health"])
        self.assertEqual(observed[native_world_loot.KEY][identity]["actor"], self.item["actor"])
        bridge.local_bridge.command.assert_awaited_once()

        raw_status = {**next_frame, "sequence": 6}
        carry = client.world_loot.with_resident_readbacks
        generation = session
        expected = {**raw_status, native_world_loot.KEY: observed[native_world_loot.KEY]}
        self.assertEqual(carry(raw_status, generation, self.epoch), expected)
        settling.set_result(roll)
        self.assertEqual(carry(raw_status, generation, self.epoch), expected)
        client.world_loot._remember_retirement(identity)
        self.assertIs(carry(raw_status, generation, self.epoch), raw_status)

    async def test_resident_projected_pickup_reuses_exact_typed_claim_after_link_timeout(self):
        session, owner, operation = "c" * 32, uuid.UUID(int=1), "a" * 32
        pawn = f"Player_FP_C {OBSERVATORY}.Observitory_P:PersistentLevel.Player_FP_C_1"
        scope = session, self.epoch, OBSERVATORY, pawn
        metadata = "@".join((session, self.epoch, owner.hex, pawn))
        game = {"state": "connected", "map": OBSERVATORY, "save_scope": owner.hex, "sequence": 4,
                "pawns": {"local": {"name": pawn, "location": [12, 30, 50]}}, NATIVE_RESIDENT_GUEST_STATUS: True}
        roll = transfer.observed_roll(self.crate, OBSERVATORY, str(owner), operation, self.outcome)
        guid = self.item["guid"]
        identity = native_world_loot.crate_identity(operation, guid)
        bridge = runtime.Bridge(None, None)
        bridge.resident_guest_native_status = True

        async def command(payload, timeout, **options):
            nonce, action, *arguments = payload.decode().strip().split("\t")
            if action == "native-resident-crate-project":
                self.assertEqual(arguments, [OBSERVATORY, metadata, self.crate])
                self.assertTrue(options["skip_if_busy"])
                return (f"schema\t1\nseq\t5\nack\t{nonce}\taccepted\tstock crate projected\n"
                        f"session\tclient\tconnected\t{OBSERVATORY}\t0\t1\n"
                        f"pawn\tlocal\t{pawn}\t10\t12\t30\t50\tPC\n"
                        f"native-save-scope\t{owner.hex}\nnative-resident-guest-status\t1\n"
                        f"native-loot-crate-state\t{self.crate}\texhausted\t0\t-\t-\n")
            if action == native_world_loot.FRAME:
                area, projected, scoped, row = arguments
                self.assertEqual((area, scoped), (OBSERVATORY, metadata))
                self.assertEqual(row.split("|")[:3], [identity, self.item["class_path"], "carry"])
                return (f"{native_world_loot.FRAME_REPLY}\t1\t{nonce}\tconnected\t{area}\t{pawn}\t{projected}\t"
                        f"accepted\tstock world loot synchronized\n{native_world_loot.ROW}\t{area}\t{projected}\t{identity}\t"
                        f"{pawn}\t{self.item['actor']}\t0\t{self.item['class_path']}\n")
            self.assertEqual(action, native_world_loot.PRESENT_CLAIM)
            self.assertEqual(arguments, [projection.epoch, identity, OBSERVATORY, self.epoch, metadata, "-",
                                         guid, self.item["class_path"], "(Ammo=1)", "-"])
            return f"pickup-presentation-ack\t{nonce}\taccepted\tretired||added\n"

        bridge.local_bridge = SimpleNamespace(command=AsyncMock(side_effect=command))
        projection = native_world_loot.Projection()
        projected = await projection.sync(bridge, game, {self.crate: roll}, session, self.epoch, active=True,
                                          resident=metadata)
        self.assertIn(identity, projected[native_world_loot.KEY])
        client = service.Client.__new__(service.Client)
        client.last_game = projected
        client.host_session, client.zone_epoch, client.expected_zone = session, self.epoch, OBSERVATORY
        client.invite = {"character_id": str(owner)}
        client.control = MagicMock()
        client.bridge, client.world_loot, client.guest_ui = bridge, projection, native_guest_ui.GuestView()
        client.stock_interaction_scope = lambda: scope
        client.provisional_crate_rolls = {}
        client.stock_pickup_slots = asyncio.Semaphore(1)
        client.stopping = client.needs_travel = client.suspended = False
        result = {"native_loot_claim": {**self.item, "claimed_by": str(owner)}, "native_loot_crate": self.crate,
                  native_inventory_grant.PICKUP: {"guid": guid, "text": "(Ammo=1)", "owner": str(owner),
                                                  "epoch": self.epoch, "map": OBSERVATORY, "revision": 1}}
        client.gameplay_action = AsyncMock(side_effect=[link.LinkError("lost response"),
                                                        link.LinkError("lost replay response"), result])
        target = f"world-loot:{projection.epoch}:{identity}:1"
        applied = await client.apply_stock_interaction(scope, operation, target)
        self.assertEqual(applied["native_loot_claim"]["guid"], guid)
        self.assertEqual(client.gameplay_action.await_count, 3)
        attempt = call(native_loot.CLAIM, operation, f"{guid}@{self.crate}@item:{identity}@{self.epoch}",
                       defer_pickup_cue=True)
        self.assertEqual(client.gameplay_action.await_args_list, [attempt] * 3)
        self.assertIn(identity, projection.retired)
        self.assertNotIn(identity, client.last_game[native_world_loot.KEY])
        self.assertEqual(client.guest_ui.pickup_revisions[guid], 1)

    async def test_projected_pickup_rejects_a_replenished_roll_even_with_the_same_guid(self):
        client, scope = self.confirmed_pickup_client()
        client.provisional_crate_rolls = {}
        client.stock_pickup_slots = asyncio.Semaphore(1)
        client.suspended = False
        client._same_stock_input_visit = lambda *_: True
        owner = client.invite["character_id"]
        party.add_player(self.host.party, owner)
        self.host.native_recipients = lambda: {owner: {"connected": True, "pawn": "guest pawn"}}
        self.host.native_zones = True
        self.host.fixtures = False
        self.host.last_seen = time.monotonic()
        self.host.last_game["native_guest_save_retention"] = True

        old_roll, new_roll = "a" * 32, "b" * 32
        guid = self.item["guid"]
        self.host.party[native_loot.STATE_KEY] = {self.crate: {
            **transfer.observed_roll(self.crate, OBSERVATORY, "friend", new_roll, self.outcome),
            "escrow": {"map": OBSERVATORY, "pending": True, "slot": "SFCoop_" + "3" * 32},
        }}
        self.host.party[native_loot.RETIRED] = {old_roll: self.crate}
        self.bridge.command = AsyncMock(side_effect=AssertionError("The stale pickup reached the game thread"))

        async def send(action, operation, target, **_):
            self.assertEqual(action, native_loot.CLAIM)
            return await native_loot.perform(self.host, self.bridge, owner, "claim", target, operation,
                                             defer_save=True, resident=True)

        client.gameplay_action = AsyncMock(side_effect=send)
        pickup = scope[1], native_world_loot.crate_identity(old_roll, guid), 12
        with self.assertRaisesRegex(party.RuleError, "native_loot_origin_changed"):
            await client.claim_world_loot(scope, "c" * 32, pickup, native_loot.CLAIM, f"{guid}@{self.crate}")
        self.bridge.command.assert_not_awaited()
        self.assertFalse(self.host.party[native_loot.STATE_KEY][self.crate]["items"][0].get("claimed_by"))
        self.assertFalse(self.host.native_checkpoint_unsafe)

    def confirmed_pickup_client(self):
        owner = uuid.UUID(int=1)
        pawn = f"Player_FP_C {OBSERVATORY}.Observitory_P:PersistentLevel.Player_FP_C_1"
        scope = "c" * 32, self.epoch, OBSERVATORY, pawn
        client = service.Client.__new__(service.Client)
        client.last_game = {"state": "connected", "map": OBSERVATORY, "save_scope": owner.hex,
                            "pawns": {"local": {"name": pawn}}, NATIVE_RESIDENT_GUEST_STATUS: True}
        client.host_session, client.zone_epoch, client.expected_zone = scope[:3]
        client.invite = {"character_id": str(owner)}
        client.bridge = SimpleNamespace(command=AsyncMock())
        client.control = MagicMock()
        client.guest_ui = native_guest_ui.GuestView()
        client.stock_interaction_scope = lambda: scope
        client.world_loot = SimpleNamespace(present_claim=AsyncMock(), retire_claim=AsyncMock(), pending_previews=set())
        return client, scope

    async def test_confirmed_stack_pickups_retry_after_predecessor_arrives(self):
        client, scope = self.confirmed_pickup_client()
        metadata = client.resident_world_loot_metadata(scope)
        owner = client.invite["character_id"]
        guid, item_class = self.item["guid"], self.item["class_path"]
        predecessor_needed = asyncio.Event()
        count = 1

        async def present(seat, bridge, loot, operation, cue, *, inventory, **options):
            nonlocal count
            _, _, row, before = inventory
            if count != int(before):
                predecessor_needed.set()
                raise RuntimeError("native_inventory_grant_refused_stack")
            count = int(row.removeprefix("(Ammo=").removesuffix(")"))
            return {**client.last_game, "pickup_inventory_result": "merged"}

        client.world_loot.present_claim.side_effect = present
        source = SimpleNamespace(class_path=item_class)

        async def pickup(after):
            operation = str(after) * 32
            claim = {**self.item, "claimed_by": owner, "stack_merge": {"before": after - 1}}
            row = {"guid": guid, "text": f"(Ammo={after})", "owner": owner, "epoch": self.epoch,
                   "map": OBSERVATORY, "revision": after, "previous_pickup": 0 if after == 2 else 2}
            await client.present_confirmed_resident_pickup(
                scope, operation, ("d" * 32, operation), source, metadata, claim, row)

        later = asyncio.create_task(pickup(3))
        try:
            await asyncio.wait_for(predecessor_needed.wait(), timeout=1)
            await pickup(2)
        finally:
            await asyncio.wait_for(later, timeout=1)

        self.assertEqual(count, 3)
        self.assertEqual(client.guest_ui.pickup_revisions[guid], 3)
        self.assertEqual(client.guest_ui.pickup_covered, 3)
        self.assertFalse(client.guest_ui.inventory_needs_refresh(client))
        client.world_loot.retire_claim.assert_not_awaited()

    async def test_delayed_merge_retries_interrupted_presentation_and_unblocks_later_pickups(self):
        for interrupted in (LocalCommandNotSubmitted, LocalCommandReplyUnavailable):
            with self.subTest(interrupted=interrupted):
                client, scope = self.confirmed_pickup_client()
                metadata = client.resident_world_loot_metadata(scope)
                owner = client.invite["character_id"]
                guid = self.item["guid"]
                source = SimpleNamespace(class_path=self.item["class_path"])
                client.world_loot.retire_claim.side_effect = lambda bridge, game, *a, **kw: game
                rows = []
                for index in range(3):
                    snapshot = {native_inventory_grant.PICKUP: {"guid": guid, "text": f"(Ammo={index + 1})"}}
                    grant = native_inventory_grant.with_pickup_row(
                        self.host, snapshot, {}, owner, OBSERVATORY, guid, resident_pawn="guest pawn")
                    claim = {**self.item, "claimed_by": owner}
                    if index:
                        claim.update(stack_merge={"before": index}, inventory_guid=guid)
                    op = str(index + 1) * 32
                    rows.append((scope, op, ("d" * 32, op), source, metadata, claim, grant[native_inventory_grant.PICKUP]))

                attempts, donated = [], set()

                async def present(seat, bridge, loot, operation, cue, *, inventory, **options):
                    attempts.append(operation)
                    # A submitted command may have added the units before losing its reply.
                    # The native owner remembers applied transfers by world item identity.
                    first_try = operation == rows[1][1] and attempts.count(operation) == 1
                    if first_try and interrupted is LocalCommandNotSubmitted:
                        raise interrupted("busy")
                    outcome = "present" if loot[1] in donated else "merged" if inventory[-1] != "-" else "added"
                    donated.add(loot[1])
                    if first_try:
                        raise interrupted("reply lost")
                    return {**client.last_game, "pickup_inventory_result": outcome}

                client.world_loot.present_claim.side_effect = present
                with patch.object(native_guest_ui, "_PICKUP_PREDECESSOR_TIMEOUT", .005):
                    for index in (2, 1, 0):
                        await client.present_confirmed_resident_pickup(*rows[index])
                a, b, c = [row[1] for row in rows]
                self.assertEqual(attempts, [a, b, b, c])
                self.assertEqual(donated, {a, b, c})
                self.assertFalse(client.guest_ui.deferred_merges)
                self.assertEqual(client.guest_ui.pickup_revisions[guid], rows[-1][-1]["revision"])
                self.assertEqual([event.kwargs["operation_id"] for event in client.control.event.call_args_list
                                  if event.args[0] == "native_pickup_inventory_applied"], [a, b, c])

    async def test_pickup_backoff_releases_inventory_and_cannot_cross_visits(self):
        client, scope = self.confirmed_pickup_client()
        owner = client.invite["character_id"]
        row = dict(guid=self.item["guid"], text="(Ammo=1)", owner=owner,
                   map=scope[2], epoch=scope[1], revision=1)
        claim = {**self.item, "claimed_by": owner}
        present = AsyncMock(side_effect=LocalCommandNotSubmitted("busy"))
        view = client.guest_ui

        async def travel(delay):
            self.assertFalse(view.inventory_lock.locked())
            client.zone_epoch = "f" * 32
            client.stock_interaction_scope = lambda: view.inventory_scope(client)

        with patch.object(native_guest_ui, "asyncio", wraps=asyncio) as loop:
            loop.sleep = AsyncMock(side_effect=travel)
            self.assertEqual(await view.present_pickup(client, scope, "a" * 32, claim, row, present), (None, False))
            loop.sleep.assert_awaited_once()
        present.assert_awaited_once()
        self.assertFalse(view.pickup_revisions)
        self.assertFalse(view.deferred_merges)

    async def test_resident_pickup_refusals_use_exact_preview_or_retire_consumed_item(self):
        for reason in ("interaction_refused", "native_loot_already_claimed", "native_loot_origin_changed",
                       service.resident_drops.PENDING,
                       link.LinkError("lost claim reply"), "switched save"):
            with self.subTest(reason=reason):
                client, scope = self.confirmed_pickup_client()
                previous = client.last_game
                metadata = client.resident_world_loot_metadata(scope)
                epoch, item = "d" * 32, "f" * 32
                projected = {**previous, "sequence": 2}
                client.world_loot.retire_claim.return_value = projected

                async def reject(*args):
                    if reason == "switched save":
                        client.last_game = {**previous, "save_scope": "e" * 32}
                    raise reason if isinstance(reason, Exception) else ValueError(reason)

                client.apply_stock_interaction = AsyncMock(side_effect=reject)
                await client.finish_stock_interaction(scope, "a" * 32, f"world-loot:{epoch}:{item}:23")

                if reason == "interaction_refused":
                    client.bridge.command.assert_awaited_once_with(
                        native_world_loot.CANCEL_PREVIEW, epoch, item, scope[2], metadata, "23",
                        timeout=.75, update_status=False)
                else:
                    client.bridge.command.assert_not_awaited()
                if reason in ("native_loot_already_claimed", "native_loot_origin_changed"):
                    client.world_loot.retire_claim.assert_awaited_once_with(
                        client.bridge, previous, (epoch, item, 23), resident=metadata)
                    self.assertIs(client.last_game, projected)
                else:
                    client.world_loot.retire_claim.assert_not_awaited()

    async def test_pending_projected_pickup_renews_only_its_exact_preview(self):
        client, scope = self.confirmed_pickup_client()
        client.world_loot = projection = native_world_loot.Projection()
        metadata = client.resident_world_loot_metadata(scope)
        game = client.last_game
        game["pawns"]["local"]["location"] = [12, 30, 50]
        session, visit, area, pawn = scope
        roll = transfer.observed_roll(self.crate, area, client.invite["character_id"], "a" * 32, self.outcome)
        item = native_world_loot.crate_identity(roll["id"], self.item["guid"])
        # Establish the scoped projection without waiting on the stock lid.
        projection.note_local_crate_open(session, metadata, roll)
        entered, refused = asyncio.Event(), asyncio.Event()
        commands = []

        async def native(action, *args, **options):
            commands.append((action, args))
            if action == native_world_loot.FRAME:
                return {native_world_loot.FRAME_REPLY: ("connected", area, pawn),
                        native_world_loot.KEY: {}, native_world_loot.ERROR_KEY: {}, native_world_loot.PHYSICS: {}}
            return game

        async def report(*_):
            entered.set()
            await refused.wait()
            raise ValueError("interaction_refused")

        client.bridge.command.side_effect = native
        client.apply_stock_interaction = report
        rolls = {self.crate: roll}
        await projection.sync(client.bridge, game, rolls, session, visit, active=True, resident=metadata)
        self.assertEqual(commands[-1][1][-1].split("|")[:3], [item, self.item["class_path"], "carry"])
        epoch = projection.epoch
        task = asyncio.create_task(client.finish_stock_interaction(
            scope, "b" * 32, f"world-loot:{epoch}:{item}:23:heard"))
        try:
            await asyncio.wait_for(entered.wait(), 1)
            game["pawns"]["local"]["location"] = [6000, 30, 50]
            with patch.object(native_world_loot.time, "monotonic", return_value=projection.next_sync + 1):
                await projection.sync(client.bridge, game, rolls, session, visit, active=True, resident=metadata)
            self.assertEqual(commands[-1][1][-1].split("|")[:3], [item, self.item["class_path"], "carry:23"])
        finally:
            refused.set()
            await asyncio.wait_for(task, 1)
        self.assertEqual(commands[-1], (native_world_loot.CANCEL_PREVIEW, (epoch, item, area, metadata, "23")))
        self.assertFalse(projection.pending_previews)
        game["pawns"]["local"]["location"] = [12, 30, 50]
        await projection.sync(client.bridge, game, rolls, session, visit, active=True, resident=metadata)
        self.assertEqual(commands[-1][1][-1].split("|")[:3], [item, self.item["class_path"], "carry"])

    async def test_confirmed_pickup_missing_inventory_retires_without_rolling_back_preview(self):
        client, scope = self.confirmed_pickup_client()
        owner = client.invite["character_id"]
        guid = self.item["guid"]
        source = SimpleNamespace(class_path=self.item["class_path"])
        projected = {**client.last_game, "sequence": 2}
        client.world_loot.retire_claim.return_value = projected
        client.world_loot.items = {"f" * 32: source}
        client.world_loot.claim_target = lambda game, loot: (native_loot.CLAIM, f"{guid}@{self.crate}")
        client.claim_world_loot = AsyncMock(return_value={
            "native_loot_claim": {**self.item, "claimed_by": owner}, "native_loot_crate": self.crate})
        await client.finish_stock_interaction(scope, "a" * 32, f"world-loot:{'d' * 32}:{'f' * 32}:1")

        self.assertIs(client.last_game, projected)
        self.assertTrue(client.guest_ui.inventory_needs_refresh(client))
        self.assertFalse(client.guest_ui.stock_refresh_ready(client))
        client.world_loot.retire_claim.assert_awaited_once()
        client.bridge.command.assert_not_awaited()
        events = [call.args[0] for call in client.control.event.call_args_list]
        self.assertIn("native_world_pickup_projection_deferred", events)
        self.assertNotIn("interaction_rejected", events)
        client.last_game = {**projected, NATIVE_RESIDENT_GUEST_STATUS: False}
        self.assertTrue(client.guest_ui.stock_refresh_ready(client))

    async def test_confirmed_pickup_does_not_retry_or_retire_after_visit_changes(self):
        client, scope = self.confirmed_pickup_client()
        metadata = client.resident_world_loot_metadata(scope)
        claim = {**self.item, "claimed_by": client.invite["character_id"]}

        async def submit(*args, **options):
            client.stock_interaction_scope = lambda: None
            raise LocalCommandReplyUnavailable("lost old visit command")

        client.guest_ui.present_pickup = AsyncMock(side_effect=submit)
        await client.present_confirmed_resident_pickup(
            scope, "a" * 32, ("d" * 32, "f" * 32), self.item, metadata, claim, {})
        client.guest_ui.present_pickup.assert_awaited_once()
        client.world_loot.retire_claim.assert_not_awaited()
        self.assertFalse(client.guest_ui.inventory_needs_refresh(client))

    def test_early_outcome_belongs_to_its_press_and_local_pawn(self):
        game = {"map": OBSERVATORY, "state": "connected", "pawns": {"local": {"name": "guest pawn"}}}
        press = f"loot-crate-open\t{OBSERVATORY}\t{self.crate}\tguest pawn\t7".encode()
        reply = (f"native-loot-outcome-reply\t1\t7\tconnected\t{OBSERVATORY}\t{self.crate}\t7\taccepted\trolled\n"
                 "loot-traits\t0\tnone\t0\n").encode()
        presses, outcomes = split_crate_input_outcomes(game, [(press + b"\n" + reply).rstrip(b"\n")])
        self.assertEqual(presses, [press])
        self.assertEqual(native_loot.OpenIntents().take(game, presses), [(7, self.crate, "stock", "memory_input")])
        self.assertEqual(outcomes[7, self.crate]["outcome"]["items"], [])
        for changed_press, changed_reply in (
            (press.replace(b"guest pawn", b"old pawn"), reply),
            (press, reply.replace(b"\t1\t7\t", b"\t1\t6\t")),
            (press, reply.replace(b"loot-traits", b"wrong-tag")),
        ):
            presses, outcomes = split_crate_input_outcomes(game, [changed_press + b"\n" + changed_reply])
            self.assertEqual(presses, [changed_press])
            self.assertEqual(outcomes, {})

    async def test_discovered_placement_participates_in_the_same_roll_ledger(self):
        crate = f"LootCrate_Small_BP_C {OBSERVATORY}.Observitory_P:PersistentLevel.NewShedCrate"
        self.assertNotIn(crate, native_loot.CRATES)
        game = {"state": "connected", "map": OBSERVATORY, "pawns": {"local": {"name": "guest pawn"}}}
        self.assertEqual(native_loot._opening_arguments(game, crate, None, None), ())
        _read_crate_state(game, ["native-loot-crate-state", crate, "ready", "0", "-", "-"])
        self.assertEqual(game["native_loot_crates"][crate]["state"], "ready")
        self.crate = crate
        self.outcome["trait_calls"] = 1
        body = transfer.report_body(self.epoch, crate, self.outcome)
        operation = "a" * 32
        accepted = await transfer.accept(self.host, self.bridge, "guest", body, operation)
        self.assertEqual(native_loot.published(self.host.party[native_loot.STATE_KEY], OBSERVATORY),
                         {crate: accepted["native_loot_roll"]})
        self.assertEqual(await transfer.accept(self.host, self.bridge, "guest", body, operation), accepted)
        self.bridge.command.assert_awaited_once()
        with self.assertRaisesRegex(party.RuleError, "outcome_invalid"):
            transfer.decode_report(body, "/Game/Mods/OtherMap")
        with self.assertRaisesRegex(ValueError, "Invalid stock crate state"):
            _read_crate_state(game, ["native-loot-crate-state", crate.replace("NewShedCrate", "Invalid@Crate"),
                                     "ready", "0", "-", "-"])

    def test_streamed_result_belongs_to_its_parent_map_and_exact_level(self):
        level = "/Game/Mods/CoopSublevel.Cistern_P:PersistentLevel."
        crate = f"LootCrate_Small_BP_C {OBSERVATORY}|{level}NewCrate"
        self.outcome["trait_calls"] = 1
        self.outcome["items"][0]["actor"] = f"Item_Bandage_C {level}Item_Bandage_C_11"
        body = transfer.report_body(self.epoch, crate, self.outcome)
        self.assertEqual(transfer.decode_report(body, OBSERVATORY)["crate"], crate)
        for source, observed in ((crate, "/Game/Mods/OtherMap"),
                                 (crate.replace(OBSERVATORY + "|", ""), OBSERVATORY)):
            with self.assertRaisesRegex(party.RuleError, "outcome_invalid"):
                transfer.decode_report(transfer.report_body(self.epoch, source, self.outcome), observed)
        self.outcome["items"][0]["actor"] = f"Item_Bandage_C {level.replace('CoopSublevel', 'OtherSublevel')}Item_Bandage_C_11"
        with self.assertRaisesRegex(party.RuleError, "outcome_invalid"):
            transfer.decode_report(transfer.report_body(self.epoch, crate, self.outcome), OBSERVATORY)

    async def test_inherited_container_carries_its_class_through_the_shared_ledger(self):
        source = f"{OBSERVATORY}.Observitory_P:PersistentLevel.SupplyCrate_1"
        variant = "/ExampleMod/Containers/SupplyCrate.SupplyCrate_C"
        self.crate = f"LootCrate_Small_BP_C {variant} {source}"
        self.assertEqual(native_loot.loot_capacity(self.crate), 2)
        operation = "a" * 32
        body = transfer.report_body(self.epoch, self.crate, self.outcome)
        accepted = await transfer.accept(self.host, self.bridge, "guest", body, operation)
        roll = accepted["native_loot_roll"]
        self.assertEqual(roll["crate"], self.crate)
        self.assertEqual(native_loot.published(self.host.party[native_loot.STATE_KEY], OBSERVATORY), {self.crate: roll})
        for invalid in (self.crate.replace(variant, variant.removesuffix("_C")),
                        self.crate.replace("LootCrate_Small_BP_C ", "LootLocker_Secure_BP_C ")):
            with self.assertRaisesRegex(party.RuleError, "outcome_invalid"):
                transfer.decode_report(transfer.report_body(self.epoch, invalid, self.outcome), OBSERVATORY)
        self.bridge.command.assert_awaited_once()

    async def test_runtime_container_uses_the_live_ledger_without_a_durable_escrow(self):
        actor_class = "/Game/Classes/Actors/Lootables/LootCrate_Small_BP.LootCrate_Small_BP_C"
        self.crate = f"LootCrate_Small_BP_C {actor_class} runtime:{OBSERVATORY}:3"
        body = transfer.report_body(self.epoch, self.crate, self.outcome)
        accepted = await transfer.accept(self.host, self.bridge, "guest", body, "a" * 32)
        state = self.host.party
        self.assertEqual(native_loot.published(state[native_loot.STATE_KEY], OBSERVATORY), {
            self.crate: accepted["native_loot_roll"],
        })
        self.assertNotIn(self.crate, native_loot.checkpoint_party(state)[native_loot.STATE_KEY])
        self.assertEqual(native_loot.checkpoint_party(state)["receipts"]["guest"], [])
        self.assertIn(self.crate, state[native_loot.STATE_KEY])
        self.bridge.command.reset_mock()
        pending, saves = await native_loot.flush_pending_escrows(self.host, self.bridge, state)
        self.assertIs(pending, state)
        self.assertEqual(saves, {})
        self.bridge.command.assert_not_awaited()
        self.assertIsNone(native_loot.crate_area(self.crate.rsplit(":", 1)[0] + ":65536"))

    async def test_runtime_retirement_requires_destruction_or_a_new_visit(self):
        actor_class = "/Game/Classes/Actors/Lootables/LootCrate_Small_BP.LootCrate_Small_BP_C"
        for serial, end_play, streamed in ((3, True, False), (4, False, False), (5, True, True)):
            with self.subTest(end_play=end_play):
                self.crate = f"LootCrate_Small_BP_C {actor_class} runtime:{OBSERVATORY}:{serial}"
                if streamed:
                    self.crate += f"|{STREAM_LEVEL}"
                operation = f"{serial:032x}"
                body = transfer.report_body(self.host.zone_epoch, self.crate, self.outcome)
                await transfer.accept(self.host, self.bridge, "guest", body, operation)
                state = self.host.party
                roll = state[native_loot.STATE_KEY][self.crate]
                claim = {"id": "c" * 32, "request": ["native-loot-claim", self.item["guid"], self.crate],
                         "result": {"native_loot_claim": self.item, "native_loot_crate": self.crate}}
                state["receipts"]["friend"] = [claim]
                self.bridge.command.reset_mock()
                await native_loot.retire_runtime_crates(self.host, self.bridge)
                self.bridge.command.assert_not_awaited()
                self.assertIs(self.host.party, state)
                if end_play:
                    self.host.last_game[native_loot.RUNTIME_ENDED] = {self.crate: True}
                    with self.assertRaisesRegex(party.RuleError, "runtime_crate_ended"):
                        await transfer.accept(self.host, self.bridge, "guest", body, operation)
                else:
                    self.host.zone_epoch = "f" * 32
                self.bridge.command.side_effect = None
                await native_loot.retire_runtime_crates(self.host, self.bridge)
                self.bridge.command.assert_awaited_once_with("native-loot-retire-runtime-escrows",
                                                             roll["escrow"]["slot"], update_status=False)
                self.assertNotIn(self.crate, self.host.party[native_loot.STATE_KEY])
                self.assertEqual(self.host.party["receipts"]["guest"], [])
                self.assertEqual(self.host.party["receipts"]["friend"], [claim])
                self.bridge.command.side_effect = self.adopt

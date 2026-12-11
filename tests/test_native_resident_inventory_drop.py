import asyncio
import json
from types import SimpleNamespace
import unittest
from unittest.mock import AsyncMock, Mock, patch

from tools.silverfish import native_guest_drop_record as records, native_inventory_grant, party, service
from tools.silverfish import native_resident_inventory_drop as drops, native_world_loot
from tools.silverfish.local_bridge import LocalCommandReplyUnavailable
from tools.silverfish.travel import CROSSROADS, OBSERVATORY


EPOCH = "e" * 32
SCOPE = "a" * 32
SESSION = "b" * 32
OPERATION = "1" * 32
CLAIM = "2" * 32
SECOND_CLAIM = "3" * 32
CHARACTER = "c" * 32
GUID = "A" * 32
DESTINATION = "B" * 32
AMMO = records.ITEM
LEVEL = f"{OBSERVATORY}.Observitory_P:PersistentLevel"
HOST = f"Player_FP_C {LEVEL}.Player_FP_C_0"
GUEST = f"Player_FP_C {LEVEL}.Player_FP_C_1"
ACTOR = f"Ammo_Pistol_BP_C {LEVEL}.Ammo_Pistol_BP_C_12"
STREAMED_ACTOR = "Ammo_Pistol_BP_C /ExampleContent/Maps/ObservatoryCellar.Cellar:PersistentLevel.Ammo_Pistol_BP_C_12"
POSE = {"position": [100, 20, 50], "rotation": [0, 30, 0], "scale": [1, 1, 1]}
TYPED = "(StockAmmo=9)"
COLUMNS = [ACTOR, GUID, AMMO, "9", "9", "100", "20", "50", "0", "30", "0", "1", "1", "1", TYPED]


class DropProtocolTests(unittest.TestCase):
    def test_stock_births_only_marshal_from_the_current_host_seat(self):
        for prefix, action in ((drops.ENEMY_INPUT, drops.ENEMY_REPORT), (drops.BURIED_INPUT, drops.BURIED_REPORT)):
            line = prefix + "\t".join([SCOPE, OBSERVATORY, HOST, "12", *COLUMNS]).encode()
            with self.subTest(action=action):
                self.assertEqual(drops.parse_host_input(line, OBSERVATORY, EPOCH),
                                 (action, SCOPE, HOST, 12, drops.encode_report(EPOCH, COLUMNS, OBSERVATORY)))
                self.assertIsNone(drops.parse_input(line, OBSERVATORY))
                self.assertIsNone(drops.parse_host_input(line.replace(HOST.encode(), b"None"), OBSERVATORY, EPOCH))
                self.assertNotIn(action, drops.ACTIONS)

    def test_only_host_stock_births_accept_an_original_in_a_streamed_level(self):
        columns = [STREAMED_ACTOR, *COLUMNS[1:]]
        body = "\t".join([SCOPE, OBSERVATORY, HOST, "12", *columns]).encode()
        for prefix, kind in ((drops.ENEMY_INPUT, drops.ENEMY_REPORT), (drops.BURIED_INPUT, drops.BURIED_REPORT)):
            with self.subTest(kind=kind):
                action, _, _, _, report = drops.parse_host_input(prefix + body, OBSERVATORY, EPOCH)
                self.assertEqual((action, json.loads(report)["actor"]), (kind, STREAMED_ACTOR))
        self.assertIsNone(drops.parse_host_input(drops.HOST_INPUT + body, OBSERVATORY, EPOCH))
        guest = drops.INPUT + "\t".join([SESSION, EPOCH, SCOPE, OBSERVATORY, GUEST, "12", *columns]).encode()
        self.assertIsNone(drops.parse_input(guest, OBSERVATORY))
        for bad in (STREAMED_ACTOR.replace("Ammo_Pistol_BP_C_12", "Other_C_12"),
                    STREAMED_ACTOR.replace("/Maps/", "/../"), STREAMED_ACTOR.replace("/Maps/", "|/Maps/"),
                    ACTOR.replace(".Observitory_P:", ".WrongWorld:")):
            self.assertIsNone(drops.parse_host_input(drops.ENEMY_INPUT + body.replace(STREAMED_ACTOR.encode(), bad.encode()),
                                                     OBSERVATORY, EPOCH), bad)

    def test_exact_stock_body_and_bounded_motion(self):
        line = b"\t".join(value.encode() for value in [
            drops.INPUT[:-1].decode(), SESSION, EPOCH, SCOPE, OBSERVATORY, GUEST, "12", *COLUMNS,
        ])
        visit, scope, pawn, sequence, report = drops.parse_input(line, OBSERVATORY)
        self.assertEqual((visit, scope, pawn, sequence), ((SESSION, EPOCH, OBSERVATORY, GUEST), SCOPE, GUEST, 12))
        self.assertEqual(report, drops.encode_report(EPOCH, COLUMNS, OBSERVATORY))
        self.assertIsNone(drops.parse_input(line.replace(ACTOR.encode(), b"a fake drop"), OBSERVATORY))
        data = drops.pack_pose(EPOCH, OPERATION, 17, False, POSE)
        self.assertEqual(drops.decode_reliable_pose(drops.encode_reliable_pose(data)),
                         (EPOCH, OPERATION, 17, False, POSE))
        with self.assertRaises(ValueError):
            drops.unpack_pose(data[:-1])

    def test_destroyed_original_has_a_distinct_scoped_motion_notice(self):
        guest = drops.MOTION_INPUT + "\t".join([SESSION, EPOCH, SCOPE, OBSERVATORY, GUEST, OPERATION, "gone"]).encode()
        host = drops.HOST_MOTION_INPUT + "\t".join([SCOPE, OBSERVATORY, HOST, OPERATION, "gone"]).encode()
        self.assertEqual(drops.parse_motion(guest, OBSERVATORY),
                         ((SESSION, EPOCH, OBSERVATORY, GUEST), SCOPE, GUEST, OPERATION, None, None))
        self.assertEqual(drops.parse_motion(host, OBSERVATORY, host_epoch=EPOCH),
                         (None, SCOPE, HOST, OPERATION, None, None))
        self.assertIsNone(drops.parse_motion(guest, CROSSROADS))
        self.assertIsNone(drops.parse_motion(guest + b"\t1", OBSERVATORY))
        self.assertEqual(drops.decode_retirement(f"gone@{EPOCH}@{OPERATION}"), (EPOCH, OPERATION))
        with self.assertRaises(ValueError):
            drops.decode_retirement(f"gone@{EPOCH}@invalid")

    def test_grip_and_release_use_ordered_drop_motion(self):
        view = drops.DropMotionView()
        visit = SESSION, EPOCH, OBSERVATORY, GUEST
        identity = native_world_loot.player_drop_identity(OPERATION)
        rows = {OPERATION: {"pose_sequence": 0}}
        grip = drops.pack_pose(EPOCH, identity, 2, drops.Motion.HELD, POSE)
        release = drops.pack_pose(EPOCH, identity, 3, drops.Motion.MOVING, POSE)
        self.assertEqual(drops.decode_reliable_pose(drops.encode_reliable_pose(release))[3], drops.Motion.MOVING)
        current = view.apply(rows, visit, [(1., grip)], 1.1)
        self.assertTrue(current[OPERATION]["held"])
        self.assertTrue(current[OPERATION]["moving"])
        current = view.apply(rows, visit, [(1.2, release), (1.25, grip)], 1.3)
        self.assertFalse(current[OPERATION]["held"])
        self.assertTrue(current[OPERATION]["moving"])
        invalid = drops.pack_pose(EPOCH, identity, 4, drops.Motion.REPORT_HELD, POSE)
        with self.assertRaises(ValueError):
            drops.unpack_pose(invalid)

    def test_split_drop_carries_a_distinct_source_and_positive_remainder(self):
        columns = [*COLUMNS, DESTINATION, "6"]
        encoded = drops.encode_report(EPOCH, columns, OBSERVATORY)
        self.assertEqual(json.loads(encoded)["split"], {"source": DESTINATION, "remaining": 6})
        for source, remainder in ((GUID, "6"), (DESTINATION, "0"), (DESTINATION, "2147483647")):
            with self.subTest(source=source, remainder=remainder), self.assertRaises(ValueError):
                drops.encode_report(EPOCH, [*COLUMNS, source, remainder], OBSERVATORY)
        with self.assertRaises(ValueError):
            drops.encode_report(EPOCH, columns, OBSERVATORY, buried=True)

    def test_stock_drop_accepts_large_stacks_and_checks_the_split_total(self):
        columns = [*COLUMNS[:3], "201", "201", *COLUMNS[5:]]
        report = drops.encode_report(EPOCH, [*columns, DESTINATION, "6"], OBSERVATORY)
        self.assertEqual(json.loads(report)["quantity"], 201)
        self.assertTrue(records.valid_quantity(AMMO, 2**31 - 1))
        self.assertFalse(records.valid_quantity(AMMO, 2**31))
        self.assertFalse(records.valid_quantity(records.LIGHT_PISTOL, 2))
        with self.assertRaises(ValueError):
            drops.encode_report(EPOCH, [*columns, DESTINATION, str(2**31 - 201)], OBSERVATORY)

    def test_current_pose_survives_a_delayed_snapshot_and_retires_with_the_drop(self):
        view = drops.DropMotionView()
        visit = SESSION, EPOCH, OBSERVATORY, GUEST
        identity = native_world_loot.player_drop_identity(OPERATION)
        prior = dict(POSE, position=[100, 20, 115])
        rows = {OPERATION: {"pose_sequence": 7, "moving": True, "transform": prior}}
        pose = drops.pack_pose(EPOCH, identity, 8, False, POSE)
        self.assertEqual(view.apply(rows, visit, [(1., pose)], 1.1)[OPERATION]["transform"], POSE)
        self.assertEqual(view.apply(rows, visit, [], 1.8)[OPERATION]["transform"], POSE)
        self.assertEqual(view.apply({}, visit, [], 1.9), {})
        self.assertEqual(view.latest, {})

    def test_early_motion_waits_for_its_drop_and_uses_the_newest_pose(self):
        view = drops.DropMotionView()
        visit = SESSION, EPOCH, OBSERVATORY, GUEST
        identity = native_world_loot.player_drop_identity(OPERATION)
        old = dict(POSE, position=[100, 20, 115])
        earlier = drops.pack_pose(EPOCH, identity, 7, drops.Motion.MOVING, old)
        newer = drops.pack_pose(EPOCH, identity, 8, drops.Motion.SETTLED, POSE)
        rows = {OPERATION: {"pose_sequence": 6, "moving": True, "transform": old}}
        self.assertEqual(view.apply({}, visit, [(1., newer), (1.05, earlier)], 1.1), {})
        current = view.apply(rows, visit, [], 1.2)
        self.assertEqual(current[OPERATION]["transform"], POSE)
        self.assertFalse(current[OPERATION]["moving"])
        self.assertEqual(view.pending, {})
        self.assertEqual(rows[OPERATION]["transform"], old)

    def test_early_motion_expires_and_respects_the_visit_and_stock_binding(self):
        visit = SESSION, EPOCH, OBSERVATORY, GUEST
        identity = native_world_loot.player_drop_identity(OPERATION)
        pose = drops.pack_pose(EPOCH, identity, 8, drops.Motion.MOVING, POSE)
        old = dict(POSE, position=[100, 20, 115])
        row = {"pose_sequence": 6, "transform": old}
        for current_visit, current_row, now in (
            (visit, row, 1.51),
            ((SESSION, EPOCH, OBSERVATORY, HOST), row, 1.2),
            (visit, {**row, "stock_reference": "world-body"}, 1.2),
            (visit, {**row, "local_actor": HOST}, 1.2),
            (visit, {**row, "pose_sequence": 9}, 1.2),
        ):
            with self.subTest(visit=current_visit, row=current_row, time=now):
                view = drops.DropMotionView()
                self.assertEqual(view.apply({}, visit, [(1., pose)], 1.1), {})
                rows = {OPERATION: current_row}
                self.assertEqual(view.apply(rows, current_visit, [], now), rows)
                self.assertEqual(view.pending, {})
                self.assertEqual(view.latest, {})

    def test_merge_reply_preserves_stock_destination_guid(self):
        slot = f"SFCoop_{OPERATION}"
        command = (SCOPE, drops.COMMAND, "claim", CHARACTER, GUEST, OPERATION, slot, GUID, CLAIM)
        raw = (
            f"{drops.REPLY}\t1\t{SCOPE}\tclaim\t{OBSERVATORY}\t{OPERATION}\t{slot}\taccepted\tmerged\n"
            f"{native_inventory_grant.PICKUP_TAG}\t{DESTINATION}\t{TYPED}\n"
            f"native-loot-stack-merge\t{GUID}\t{DESTINATION}\t9\t8\t17\n"
        )
        reply = drops.parse_reply(raw, command)
        self.assertEqual(reply["merge"]["after"], 17)
        self.assertEqual(reply[native_inventory_grant.PICKUP]["guid"], DESTINATION)
        with self.assertRaises(RuntimeError):
            drops.parse_reply(raw.replace(slot, f"SFCoop_{CLAIM}"), command)


class StockDropSettlementTests(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        self.scope = drops.HostDrops()
        self.host = SimpleNamespace(
            party=party.new_party(), resident_native_host=True, stopping=False, transitioning=False,
            zone_epoch=EPOCH, control=SimpleNamespace(event=Mock()), last_game={
                "state": "hosting", "map": OBSERVATORY, "pawns": {"local": {"name": HOST}},
            }, queue_guest_save=Mock(), native_recipients=lambda: {CHARACTER: {"connected": True, "pawn": GUEST}},
        )
        self.bridge = SimpleNamespace(command=AsyncMock(return_value={"map": OBSERVATORY, "status": "adopted"}))
        self.report = drops.encode_report(EPOCH, COLUMNS, OBSERVATORY)

    async def publish(self, owner="host"):
        return await self.scope.perform(self.host, self.bridge, owner, drops.REPORT, self.report, OPERATION)

    async def test_single_receipt_and_pending_escrow(self):
        origin = await self.publish()
        self.assertEqual(await self.publish(), origin)
        self.bridge.command.assert_awaited_once()
        row = self.host.party[records.STATE][OPERATION]
        self.assertTrue(row["escrow"]["pending"])
        self.assertEqual(row["quantity"], 9)
        self.assertEqual(self.scope.view(self.host, "host")[OPERATION]["local_actor"], ACTOR)
        self.assertNotIn("local_actor", self.scope.view(self.host, CHARACTER)[OPERATION])
        self.assertTrue(self.host.pending_host_save)
        self.assertEqual(len(records.active_frames(self.host.party, {CHARACTER})), 1)

    async def test_streamed_buried_reward_keeps_the_native_original_on_the_host(self):
        flag = "Ammo_Pistol_BP_C_12-Observitory_P-"
        report = drops.encode_report(EPOCH, [STREAMED_ACTOR, *COLUMNS[1:], flag], OBSERVATORY,
                                     buried=True, stock_birth=True)
        await self.scope.perform(self.host, self.bridge, "host", drops.BURIED_REPORT, report, OPERATION)
        self.assertEqual(self.host.party[records.STATE][OPERATION]["pickup_flag"], flag)
        for owner, phase, pawn in (("host", "hosting", HOST), (CHARACTER, "connected", GUEST)):
            game = {"state": phase, "map": OBSERVATORY, "save_scope": SCOPE,
                    "pawns": {"local": {"name": pawn, "location": [100, 20, 50]}}}
            projection = native_world_loot.Projection()
            bridge = SimpleNamespace(command=AsyncMock(return_value={
                native_world_loot.FRAME_REPLY: (phase, OBSERVATORY, pawn), native_world_loot.KEY: {},
                native_world_loot.ERROR_KEY: {}, native_world_loot.PHYSICS: {},
            }))
            rows = self.scope.view(self.host, owner)
            originals = {key: row["local_actor"] for key, row in rows.items() if "local_actor" in row}
            await projection.sync(bridge, game, {}, SESSION, EPOCH, active=True, player_drops=rows,
                                  resident="@".join((SESSION, EPOCH, SCOPE, pawn)), resident_drop_actors=originals)
            frame = bridge.command.await_args.args[-1].split("|")
            expected_original = [records.stock_drop_reference(GUID)] if owner == "host" else []
            self.assertEqual(frame[13:], expected_original)
        identity = native_world_loot.player_drop_identity(OPERATION)
        observed = [native_world_loot.ROW, OBSERVATORY, EPOCH, identity, HOST, STREAMED_ACTOR, "1", AMMO]
        self.assertEqual(native_world_loot.parse(observed, "hosting", OBSERVATORY)["actor"], STREAMED_ACTOR)
        with self.assertRaises(ValueError):
            native_world_loot.parse([*observed[:4], GUEST, *observed[5:]], "connected", OBSERVATORY)

    async def test_stock_drops_keep_distinct_guids_when_an_actor_path_is_reused(self):
        for operation, guid in ((OPERATION, GUID), (SECOND_CLAIM, DESTINATION)):
            report = drops.encode_report(EPOCH, [STREAMED_ACTOR, guid, *COLUMNS[2:]], OBSERVATORY, stock_birth=True)
            await self.scope.perform(self.host, self.bridge, "host", drops.ENEMY_REPORT, report, operation)
        rows = self.scope.view(self.host, "host")
        self.assertEqual({op: row["local_actor"] for op, row in rows.items()}, {
            OPERATION: records.stock_drop_reference(GUID), SECOND_CLAIM: records.stock_drop_reference(DESTINATION),
        })
        self.assertTrue(all("local_actor" not in row for row in self.scope.view(self.host, CHARACTER).values()))

    async def test_split_adoption_passes_the_exact_source_and_replays_once(self):
        self.report = drops.encode_report(EPOCH, [*COLUMNS, DESTINATION, "6"], OBSERVATORY)
        result = await self.publish(CHARACTER)
        self.assertEqual(await self.publish(CHARACTER), result)
        self.bridge.command.assert_awaited_once()
        self.assertEqual(self.bridge.command.await_args.args[-2:], (DESTINATION, "6"))
        self.assertEqual(self.host.party[records.STATE][OPERATION]["guid"], GUID)

    async def test_exactly_one_claim_while_command_is_in_flight(self):
        await self.publish()
        self.host.pickup_audio = drops.native_pickup_audio.PickupAudio()
        self.host.last_game["pawns"]["guest"] = {"name": GUEST, "location": [1, 2, 3]}
        entered, release = asyncio.Event(), asyncio.Event()

        async def claim_command(*args, **kwargs):
            entered.set()
            await release.wait()
            return {"map": OBSERVATORY, "status": "merged",
                    "merge": {"guid": GUID, "inventory_guid": DESTINATION, "amount": 9, "before": 8, "after": 17},
                    native_inventory_grant.PICKUP: {"guid": DESTINATION, "text": TYPED}}

        self.bridge.command.side_effect = claim_command
        target = f"{EPOCH}@{OPERATION}"
        task = asyncio.create_task(self.scope.perform(self.host, self.bridge, CHARACTER, drops.CLAIM, target, CLAIM))
        try:
            await asyncio.wait_for(entered.wait(), 1)
            with self.assertRaisesRegex(party.RuleError, drops.PENDING):
                await self.scope.perform(self.host, self.bridge, "host", drops.CLAIM, target, SECOND_CLAIM)
        finally:
            release.set()
        reply = await task
        self.assertEqual(reply[native_inventory_grant.PICKUP]["guid"], DESTINATION)
        self.assertEqual(await self.scope.perform(self.host, self.bridge, CHARACTER, drops.CLAIM, target, CLAIM), reply)
        with self.assertRaisesRegex(party.RuleError, "native_drop_already_claimed"):
            await self.scope.perform(self.host, self.bridge, "host", drops.CLAIM, target, SECOND_CLAIM)
        self.assertEqual(self.bridge.command.await_count, 2)
        self.assertEqual(self.scope.view(self.host, "host"), {})
        self.assertEqual(records.active_frames(self.host.party, {CHARACTER}), [])
        cues = self.host.pickup_audio.frame(self.host.last_game, EPOCH)
        self.assertEqual(cues["cues"], [[CLAIM, AMMO, [1, 2, 3]]])

    async def test_lost_local_reply_keeps_exact_scope_and_retry(self):
        self.bridge.command.side_effect = [LocalCommandReplyUnavailable("reply lost"), {"map": OBSERVATORY, "status": "adopted"}]
        with self.assertRaisesRegex(party.RuleError, drops.PENDING):
            await self.publish()
        self.assertEqual(self.scope.view(self.host, "host"), {})
        self.assertEqual(list(self.scope.pending), [OPERATION])
        await self.scope.reconcile(self.host, self.bridge)
        self.assertEqual(self.bridge.command.await_args_list[0], self.bridge.command.await_args_list[1])
        self.assertFalse(self.host.stopping)
        self.assertEqual(list(self.scope.view(self.host, "host")), [OPERATION])

    async def test_buried_claim_receipt_retires_loot_after_the_guest_pawn_leaves(self):
        await self.scope.perform(self.host, self.bridge, "host", drops.BURIED_REPORT, self.report, OPERATION)
        self.host.last_game["pawns"]["guest"] = {"name": GUEST, "location": [100, 20, 50], "health": 100}
        self.host.pending_guest_saves = {}
        self.host.queue_guest_save = lambda *args, **kwargs: service.Host.queue_guest_save(self.host, *args, **kwargs)
        target = f"{EPOCH}@{OPERATION}"
        self.bridge.command.side_effect = [LocalCommandReplyUnavailable("lost committed claim reply"), {
            "map": OBSERVATORY, "status": "claimed", native_inventory_grant.PICKUP: {"guid": GUID, "text": TYPED},
        }]
        with self.assertRaisesRegex(party.RuleError, drops.PENDING):
            await self.scope.perform(self.host, self.bridge, CHARACTER, drops.CLAIM, target, CLAIM)
        self.host.native_recipients = dict
        self.host.last_game = {**self.host.last_game, "pawns": {"local": {"name": HOST}}}
        await self.scope.reconcile(self.host, self.bridge)
        self.assertEqual(self.bridge.command.await_args_list[-2], self.bridge.command.await_args_list[-1])
        self.assertEqual(self.scope.view(self.host, "host"), {})
        self.assertEqual(records.active_frames(self.host.party, {CHARACTER}), [])
        self.assertEqual(self.host.pending_guest_saves[CHARACTER],
                         (GUEST, {"map": OBSERVATORY, "location": [100, 20, 50], "health": 100}))
        self.assertFalse(self.scope.pending)
        self.assertFalse(self.host.stopping)
        with self.assertRaisesRegex(party.RuleError, "native_drop_unavailable"):
            await self.scope.perform(self.host, self.bridge, "host", drops.CLAIM, target, SECOND_CLAIM)

    async def test_reconciliation_does_not_resubmit_a_live_stock_claim(self):
        await self.scope.perform(self.host, self.bridge, "host", drops.ENEMY_REPORT, self.report, OPERATION)
        entered, release = asyncio.Event(), asyncio.Event()

        async def claim_command(*args, **kwargs):
            entered.set()
            await release.wait()
            return {"map": OBSERVATORY, "status": "claimed",
                    native_inventory_grant.PICKUP: {"guid": GUID, "text": TYPED}}

        self.bridge.command.side_effect = claim_command
        target = f"{EPOCH}@{OPERATION}"
        claim = asyncio.create_task(self.scope.perform(self.host, self.bridge, "host", drops.CLAIM, target, CLAIM))
        await asyncio.wait_for(entered.wait(), 1)
        reconcile = asyncio.create_task(self.scope.reconcile(self.host, self.bridge))
        await asyncio.sleep(0)
        release.set()
        result, _ = await asyncio.gather(claim, reconcile)
        self.assertEqual(await self.scope.perform(self.host, self.bridge, "host", drops.CLAIM, target, CLAIM), result)
        self.assertEqual(self.bridge.command.await_count, 2)
        self.assertNotIn(OPERATION, self.host.party[records.STATE])
        identity = native_world_loot.player_drop_identity(OPERATION)
        self.assertNotIn(identity, self.scope.origins)
        self.assertFalse(self.scope.move(self.host, "host", EPOCH, identity, 1, False, POSE))
        self.assertFalse(self.scope.pending)
        self.assertEqual([entry["id"] for entry in self.host.party["receipts"]["host"]], [OPERATION, CLAIM])

    async def test_motion_accepts_only_owner_newer_current_visit(self):
        await self.publish(CHARACTER)
        identity = native_world_loot.player_drop_identity(OPERATION)
        self.assertFalse(self.scope.move(self.host, "host", EPOCH, identity, 3, False, POSE))
        self.assertFalse(self.scope.move(self.host, CHARACTER, SCOPE, identity, 3, False, POSE))
        self.assertTrue(self.scope.move(self.host, CHARACTER, EPOCH, identity, 3, False, POSE))
        self.assertFalse(self.scope.move(self.host, CHARACTER, EPOCH, identity, 2, True, POSE))
        self.assertFalse(self.scope.view(self.host, "host")[OPERATION]["moving"])

    async def test_held_drop_refuses_claim_until_release_without_reusing_the_item(self):
        await self.publish(CHARACTER)
        identity = native_world_loot.player_drop_identity(OPERATION)
        target = f"{EPOCH}@{OPERATION}"
        self.assertFalse(self.scope.move(self.host, "host", EPOCH, identity, 3, drops.Motion.HELD, POSE))
        self.assertTrue(self.scope.move(self.host, CHARACTER, EPOCH, identity, 3, drops.Motion.HELD, POSE))
        self.assertTrue(self.scope.view(self.host, "host")[OPERATION]["held"])
        with self.assertRaisesRegex(drops.DropRefused, "native_drop_held"):
            await self.scope.perform(self.host, self.bridge, "host", drops.CLAIM, target, CLAIM)
        self.bridge.command.assert_awaited_once()
        self.assertTrue(self.scope.move(self.host, CHARACTER, EPOCH, identity, 5, drops.Motion.REPORT_RELEASE, POSE))
        self.assertFalse(self.scope.move(self.host, CHARACTER, EPOCH, identity, 4, drops.Motion.HELD, POSE))
        self.assertNotIn("held", self.scope.view(self.host, "host")[OPERATION])
        self.bridge.command.return_value = {"map": OBSERVATORY, "status": "claimed",
                                           native_inventory_grant.PICKUP: {"guid": GUID, "text": TYPED}}
        result = await self.scope.perform(self.host, self.bridge, "host", drops.CLAIM, target, CLAIM)
        self.assertEqual(await self.scope.perform(self.host, self.bridge, "host", drops.CLAIM, target, CLAIM), result)
        self.assertEqual(self.bridge.command.await_count, 2)
        self.assertEqual(self.scope.view(self.host, CHARACTER), {})

    async def test_discontinued_hold_expires_and_authorized_retransmission_renews_it(self):
        await self.publish()
        identity = native_world_loot.player_drop_identity(OPERATION)
        with patch.object(drops.time, "monotonic", return_value=100.0):
            self.assertTrue(self.scope.move(self.host, "host", EPOCH, identity, 1, drops.Motion.HELD, POSE))
            self.assertTrue(self.scope.view(self.host, CHARACTER)[OPERATION]["held"])
        with patch.object(drops.time, "monotonic", return_value=103.0):
            self.assertTrue(self.scope.move(self.host, "host", EPOCH, identity, 1, drops.Motion.HELD, POSE))
            self.assertNotIn("held", self.scope.view(self.host, CHARACTER)[OPERATION])
            self.assertTrue(self.scope.move(self.host, "host", EPOCH, identity, 2, drops.Motion.HELD, POSE))
            self.assertTrue(self.scope.view(self.host, CHARACTER)[OPERATION]["held"])

    async def test_host_retires_guest_drop_once_after_it_becomes_a_shared_stock_body(self):
        await self.publish(CHARACTER)
        identity = native_world_loot.player_drop_identity(OPERATION)
        self.scope.bodies[OPERATION] = EPOCH, 17
        self.assertFalse(self.scope.retire_original(self.host, CHARACTER, EPOCH, identity))
        self.assertTrue(self.scope.retire_original(self.host, "host", EPOCH, identity))
        self.assertTrue(self.scope.retire_original(self.host, "host", EPOCH, identity))
        self.assertFalse(self.scope.bodies)
        self.assertEqual(self.scope.view(self.host, CHARACTER), {})
        await self.scope.reconcile(self.host, self.bridge)
        self.bridge.command.assert_awaited_with("native-loot-release-escrows", f"SFCoop_{OPERATION}",
                                               timeout=2, update_status=False)
        events = [call for call in self.host.control.event.call_args_list
                  if call.args[0] == "native_resident_inventory_drop_retired"]
        self.assertEqual(len(events), 1)
        self.assertEqual(events[0].kwargs["owner"], CHARACTER)

    async def test_destroyed_original_retires_its_escrow_once_without_a_grant(self):
        origin = await self.publish(CHARACTER)
        identity = native_world_loot.player_drop_identity(OPERATION)
        self.assertFalse(self.scope.retire_original(self.host, "host", EPOCH, identity))
        self.assertFalse(self.scope.retire_original(self.host, CHARACTER, SCOPE, identity))
        self.assertFalse(self.scope.retire_original(self.host, CHARACTER, EPOCH, CLAIM))
        self.scope.applying = True
        self.assertFalse(self.scope.retire_original(self.host, CHARACTER, EPOCH, identity))
        self.scope.applying = False
        self.host.pending_host_save = False
        self.assertTrue(self.scope.retire_original(self.host, CHARACTER, EPOCH, identity))
        self.assertTrue(self.scope.retire_original(self.host, CHARACTER, EPOCH, identity))
        self.assertEqual(self.scope.view(self.host, "host"), {})
        self.assertEqual(records.active_frames(self.host.party, {CHARACTER}), [])
        self.assertTrue(self.host.pending_host_save)
        self.assertFalse(self.scope.move(self.host, CHARACTER, EPOCH, identity, 1, False, POSE))
        self.assertEqual(await self.publish(CHARACTER), origin)
        with self.assertRaisesRegex(party.RuleError, "native_drop_unavailable"):
            await self.scope.perform(self.host, self.bridge, "host", drops.CLAIM, f"{EPOCH}@{OPERATION}", CLAIM)
        await self.scope.reconcile(self.host, self.bridge)
        self.bridge.command.assert_awaited_with("native-loot-release-escrows", f"SFCoop_{OPERATION}",
                                               timeout=2, update_status=False)
        self.assertEqual(self.bridge.command.await_count, 2)
        events = [call for call in self.host.control.event.call_args_list
                  if call.args[0] == "native_resident_inventory_drop_retired"]
        self.assertEqual(len(events), 1)

    async def test_enemy_drop_uses_exact_escrow_and_guest_claim_survives_a_repeated_request(self):
        with self.assertRaisesRegex(party.RuleError, "native_drop_scope_unavailable"):
            await self.scope.perform(self.host, self.bridge, CHARACTER, drops.ENEMY_REPORT, self.report, OPERATION)
        await self.scope.perform(self.host, self.bridge, "host", drops.ENEMY_REPORT, self.report, OPERATION)
        self.bridge.command.assert_awaited_once_with(
            drops.COMMAND, "adopt", "host", HOST, OPERATION, f"SFCoop_{OPERATION}", GUID, "9", "9", AMMO, TYPED,
            timeout=2, update_status=False,
        )
        row = self.host.party[records.STATE][OPERATION]
        self.assertTrue(row["enemy"])
        self.assertTrue(row["escrow"]["pending"])
        self.assertEqual(self.scope.view(self.host, "host")[OPERATION]["local_actor"], records.stock_drop_reference(GUID))
        self.assertNotIn("local_actor", self.scope.view(self.host, CHARACTER)[OPERATION])
        self.assertIn(OPERATION, drops.HostDrops().view(self.host, CHARACTER))
        self.assertEqual(records.active_frames(self.host.party, {CHARACTER}), [row["escrow"]])

        self.bridge.command.return_value = {"map": OBSERVATORY, "status": "claimed",
                                           native_inventory_grant.PICKUP: {"guid": GUID, "text": TYPED}}
        target = f"{EPOCH}@{OPERATION}"
        reply = await self.scope.perform(self.host, self.bridge, CHARACTER, drops.CLAIM, target, CLAIM)
        self.assertEqual(await self.scope.perform(self.host, self.bridge, CHARACTER, drops.CLAIM, target, CLAIM), reply)
        with self.assertRaisesRegex(party.RuleError, "native_drop_unavailable"):
            await self.scope.perform(self.host, self.bridge, "host", drops.CLAIM, target, SECOND_CLAIM)
        self.host.queue_guest_save.assert_called_once_with(CHARACTER, GUEST)
        self.assertEqual(self.bridge.command.await_count, 2)
        self.assertEqual(self.scope.view(self.host, "host"), {})
        self.assertEqual(records.active_frames(self.host.party, {CHARACTER}), [])

    async def test_enemy_and_player_drops_have_separate_active_capacity_in_each_map(self):
        def report(index):
            columns = COLUMNS.copy()
            columns[0] = f"Ammo_Pistol_BP_C {LEVEL}.Ammo_Pistol_BP_C_{index}"
            columns[1] = f"{index:032X}"
            return drops.encode_report(EPOCH, columns, OBSERVATORY)

        for index in range(1, records.MAX_ACTIVE + 1):
            await self.scope.perform(self.host, self.bridge, "host", drops.REPORT, report(index), f"{index:032x}")
        index = records.MAX_ACTIVE + 1
        with self.assertRaisesRegex(drops.DropRefused, "native_drop_capacity_or_identity"):
            await self.scope.perform(self.host, self.bridge, "host", drops.REPORT, report(index), f"{index:032x}")
        await self.scope.perform(self.host, self.bridge, "host", drops.ENEMY_REPORT, report(index), f"{index:032x}")
        self.assertEqual(len(records.active_frames(self.host.party, {CHARACTER})), index)

        new_epoch = "f" * 32
        crossroads_level = f"{CROSSROADS}.CrossRoads_P:PersistentLevel"
        columns = [f"Ammo_Pistol_BP_C {crossroads_level}.Ammo_Pistol_BP_C_1", GUID, *COLUMNS[2:]]
        self.host.zone_epoch = new_epoch
        self.host.last_game = {"state": "hosting", "map": CROSSROADS,
                               "pawns": {"local": {"name": f"Player_FP_C {crossroads_level}.Player_FP_C_0"}}}
        self.bridge.command.return_value = {"map": CROSSROADS, "status": "adopted"}
        await self.scope.perform(self.host, self.bridge, "host", drops.REPORT,
                                 drops.encode_report(new_epoch, columns, CROSSROADS), OPERATION)
        self.assertEqual(set(self.scope.view(self.host, CHARACTER)), {OPERATION})
        self.assertEqual(len(records.active_frames(self.host.party, {CHARACTER})), index + 1)

    async def test_completed_player_drops_do_not_block_new_world_loot(self):
        def publication(index):
            columns = [f"Ammo_Pistol_BP_C {LEVEL}.Ammo_Pistol_BP_C_{index}", f"{index:032X}", *COLUMNS[2:]]
            return drops.encode_report(EPOCH, columns, OBSERVATORY), f"{index:032x}"

        async def transfer(*args, **kwargs):
            proof = {"map": OBSERVATORY}
            if args[1] == "adopt":
                return dict(proof, status="adopted")
            return dict(proof, status="claimed", **{native_inventory_grant.PICKUP: {"guid": args[6], "text": TYPED}})

        self.bridge.command.side_effect = transfer
        for index in range(1, records.MAX_DROPS):
            body, drop_id = publication(index)
            await self.scope.perform(self.host, self.bridge, "host", drops.REPORT, body, drop_id)
            claim_id = f"{records.MAX_DROPS + index:032x}"
            claim_target = f"{EPOCH}@{drop_id}"
            claim = await self.scope.perform(self.host, self.bridge, CHARACTER, drops.CLAIM, claim_target, claim_id)

        active_body, active_id = publication(records.MAX_DROPS)
        await self.scope.perform(self.host, self.bridge, "host", drops.REPORT, active_body, active_id)
        full = self.host.party[records.STATE]
        self.assertEqual(len(full), records.MAX_DROPS)
        self.assertEqual(len(records.active_frames(self.host.party, {CHARACTER})), 1)

        stock_body, stock_id = publication(3 * records.MAX_DROPS)
        self.bridge.command.side_effect = [LocalCommandReplyUnavailable("reply lost"),
                                           {"map": OBSERVATORY, "status": "adopted"}]
        with self.assertRaisesRegex(party.RuleError, drops.PENDING):
            await self.scope.perform(self.host, self.bridge, "host", drops.ENEMY_REPORT, stock_body, stock_id)
        self.assertIs(self.host.party[records.STATE], full)
        await self.scope.reconcile(self.host, self.bridge)
        self.assertEqual(len(self.host.party[records.STATE]), records.MAX_DROPS)
        self.assertEqual(set(self.scope.view(self.host, CHARACTER)), {active_id, stock_id})
        self.assertEqual(len(records.active_frames(self.host.party, {CHARACTER})), 2)
        first_body, first_id = publication(1)
        self.assertNotIn(first_id, self.host.party[records.STATE])
        self.assertIn(drop_id, self.host.party[records.STATE])
        bridge_calls = self.bridge.command.await_count
        await self.scope.perform(self.host, self.bridge, "host", drops.REPORT, first_body, first_id)
        with self.assertRaisesRegex(party.RuleError, "operation_id_conflict"):
            await self.scope.perform(self.host, self.bridge, "host", drops.REPORT, active_body, first_id)
        self.assertEqual(await self.scope.perform(self.host, self.bridge, CHARACTER, drops.CLAIM,
                                                 claim_target, claim_id), claim)
        self.assertEqual(self.bridge.command.await_count, bridge_calls)

        self.bridge.command.side_effect = transfer
        body, new_id = publication(3 * records.MAX_DROPS + 1)
        await self.scope.perform(self.host, self.bridge, CHARACTER, drops.REPORT, body, new_id)
        self.assertEqual(set(self.scope.view(self.host, "host")), {active_id, stock_id, new_id})
        saved = json.loads(json.dumps(self.host.party))
        self.assertEqual(len(records.active_frames(saved, {CHARACTER})), 3)

    async def test_buried_reward_is_pending_in_memory_and_collects_once(self):
        class_path = "/Game/Classes/Items/Item_GoldNugget.Item_GoldNugget_C"
        columns = [f"Item_GoldNugget_C {LEVEL}.Item_GoldNugget_C_3", GUID, class_path, "1", "0", *COLUMNS[5:14],
                   "(StockAmmo=0)"]
        target = drops.encode_report(EPOCH, columns, OBSERVATORY)
        with self.assertRaisesRegex(party.RuleError, "native_drop_scope_unavailable"):
            await self.scope.perform(self.host, self.bridge, CHARACTER, drops.BURIED_REPORT, target, OPERATION)
        publish = await self.scope.perform(self.host, self.bridge, "host", drops.BURIED_REPORT, target, OPERATION)
        self.assertEqual(await self.scope.perform(self.host, self.bridge, "host", drops.BURIED_REPORT, target,
                                                 OPERATION), publish)
        active, = records.active_frames(self.host.party, {CHARACTER})
        self.assertTrue(active["pending"])
        self.assertEqual(self.scope.view(self.host, CHARACTER)[OPERATION]["class_path"], class_path)

        self.bridge.command.return_value = {"map": OBSERVATORY, "status": "claimed",
                                           native_inventory_grant.PICKUP: {"guid": GUID, "text": columns[-1]}}
        claim = f"{EPOCH}@{OPERATION}"
        reply = await self.scope.perform(self.host, self.bridge, CHARACTER, drops.CLAIM, claim, CLAIM)
        self.assertEqual(reply[native_inventory_grant.PICKUP]["guid"], GUID)
        self.assertEqual(await self.scope.perform(self.host, self.bridge, CHARACTER, drops.CLAIM, claim, CLAIM), reply)
        with self.assertRaisesRegex(party.RuleError, "native_drop_unavailable"):
            await self.scope.perform(self.host, self.bridge, "host", drops.CLAIM, claim, SECOND_CLAIM)
        self.assertEqual(self.scope.view(self.host, CHARACTER), {})
        self.assertEqual(self.bridge.command.await_count, 2)
        self.host.queue_guest_save.assert_called_once_with(CHARACTER, GUEST)

    async def test_farmhouse_flag_follows_the_exact_escrow_across_worker_restart(self):
        farmhouse = records.FARMHOUSE_PACKAGE
        level = f"{CROSSROADS}.CrossRoads_P:PersistentLevel"
        host_pawn = f"Player_FP_C {level}.Player_FP_C_0"
        guest_pawn = f"Player_FP_C {level}.Player_FP_C_1"
        actor = f"Package_Item_FarmHouse_C {level}.Package_Item_FarmHouse_C_3"
        flag = "Package_Item_FarmHouse_C_3-CrossRoads_P-"
        typed = "(Ammo=1,Weight=1.000000,Value=50)"
        columns = [actor, GUID, farmhouse, "1", "1", *COLUMNS[5:14], typed, flag]
        body = "\t".join([SCOPE, CROSSROADS, host_pawn, "12", *columns]).encode()
        _, _, _, _, target = drops.parse_host_input(drops.BURIED_INPUT + body, CROSSROADS, EPOCH)
        self.assertIsNone(drops.parse_host_input(drops.ENEMY_INPUT + body, CROSSROADS, EPOCH))
        self.assertIsNone(drops.parse_host_input(drops.BURIED_INPUT + body.replace(flag.encode(), b"OtherFlag"),
                                                CROSSROADS, EPOCH))

        self.host.last_game = {"state": "hosting", "map": CROSSROADS, "pawns": {"local": {"name": host_pawn}}}
        self.host.native_recipients = lambda: {CHARACTER: {"connected": True, "pawn": guest_pawn}}
        self.bridge.command.return_value = {"map": CROSSROADS, "status": "adopted"}
        await self.scope.perform(self.host, self.bridge, "host", drops.BURIED_REPORT, target, OPERATION)
        self.bridge.command.assert_awaited_once_with(
            drops.COMMAND, "adopt", "host", host_pawn, OPERATION, f"SFCoop_{OPERATION}", GUID, "1", "1",
            farmhouse, typed, flag, timeout=2, update_status=False,
        )
        self.host.party = json.loads(json.dumps(self.host.party))
        self.assertEqual(self.host.party[records.STATE][OPERATION]["pickup_flag"], flag)
        self.assertEqual(len(records.active_frames(self.host.party, {CHARACTER})), 1)
        reloaded = drops.HostDrops()
        self.bridge.command.reset_mock()
        self.bridge.command.return_value = {"map": CROSSROADS, "status": "claimed",
                                           native_inventory_grant.PICKUP: {"guid": GUID, "text": typed}}
        target = f"{EPOCH}@{OPERATION}"
        reply = await reloaded.perform(self.host, self.bridge, CHARACTER, drops.CLAIM, target, CLAIM)
        self.assertEqual(reply[native_inventory_grant.PICKUP]["guid"], GUID)
        self.assertEqual(await reloaded.perform(self.host, self.bridge, CHARACTER, drops.CLAIM, target, CLAIM), reply)
        self.bridge.command.assert_awaited_once_with(
            drops.COMMAND, "claim", CHARACTER, guest_pawn, OPERATION, f"SFCoop_{OPERATION}", GUID,
            CLAIM, flag, timeout=2, update_status=False,
        )
        self.assertEqual(records.active_frames(self.host.party, {CHARACTER}), [])

import asyncio
from collections import deque
from types import SimpleNamespace
import unittest
from unittest.mock import AsyncMock, patch

from tools.silverfish import native_stock_door as door, party, runtime, service
from tools.silverfish.local_bridge import LocalCommandDeferred
from tools.silverfish.travel import CROSSROADS


class StockDoorActionTests(unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        self.actor = f"Door_Wood_04_BP_C {CROSSROADS}.CrossRoads_P:PersistentLevel.Door_Wood_04_BP_C_1719"
        self.epoch, self.operation = "a" * 32, "b" * 32
        self.closed = dict(locked=False, broken=True, open=False, pitch=0, yaw=0, roll=0, x=0, y=0, z=0)
        self.host = SimpleNamespace(
            zone_epoch=self.epoch, stopping=False, transitioning=False, native_checkpoint_unsafe=False,
            last_game={"state": "hosting", "map": CROSSROADS, "sequence": 8, door.KEY: {self.actor: self.closed}},
            native_recipients=lambda: {"guest": {"connected": True, "pawn": "guest pawn"}},
            party={"wipe": None, "players": {"guest": {"downed": False}}, "receipts": {}},
        )
        self.bridge = SimpleNamespace(command=AsyncMock(), wait_for=AsyncMock())
        self.actions = door.Interactions()

    async def interact(self, future=None):
        if future is None:
            future = asyncio.get_running_loop().create_future()
        return await self.actions.dispatch(self.host, self.bridge, "guest", f"{self.epoch}@{self.actor}", self.operation, future)

    def test_status_reconstructs_door_identity_and_geometry(self):
        bridge = runtime.Bridge(None, None)
        header = f"schema\t1\nseq\t11\nsession\tclient\tconnected\t{CROSSROADS}\t0\t1\n"
        pose = "0\t1\t1\t0\t90\t0\t0\t0\t0\t1\t2\t3\t4\t5\t6\t1\n"
        full = f"{door.TAG}\t{CROSSROADS}\t{self.actor}\t{pose}"
        compact = f"{door.STATE_TAG}\tDoor_Wood_04_BP_C\tDoor_Wood_04_BP_C_1719\t{pose}"
        self.assertLess(len(compact), len(full))
        decoded = bridge._parse_status(header + compact)
        self.assertEqual(decoded, bridge._parse_status(header + full))
        self.assertEqual(decoded[door.KEY][self.actor]["knob_location"], [4, 5, 6])
        self.assertIsNone(bridge._parse_status(header + full + compact))
        self.assertIsNone(bridge._parse_status(header + compact.replace("1719", "../1719")))
        host_header = header.replace("client\tconnected", "host\thosting")
        stamped = compact.rstrip("\n") + "\t9\n"
        self.assertEqual(bridge._parse_status(host_header + stamped)[door.KEY][self.actor][door.OBSERVED], 9)
        self.assertIsNone(bridge._parse_status(header + stamped))
        self.assertIsNone(bridge._parse_status(host_header + stamped.replace("\t9\n", "\t0\n")))

    async def test_streamed_identity_routes_in_active_visit(self):
        actor = "stream:Door_C /WorkshopPack/Rooms/Lab_copy.Lab:PersistentLevel.Door_C_11"
        self.actor = actor
        game = self.host.last_game
        game[door.KEY] = {actor: self.closed}
        self.bridge.command.return_value = {
            **game, "sequence": 11, "ack": {"message": "stock hinged door interaction dispatched open"},
        }
        self.assertEqual((await self.interact())[door.RESULT]["actor"], actor)
        self.assertEqual(door.target_actor("stock-door:" + actor), actor)
        self.assertFalse(door.matches_area(actor.removeprefix("stream:"), CROSSROADS))
        self.assertFalse(door.matches_area(actor, "/WorkshopPack/Rooms/Lab_copy"))
        self.assertFalse(door.matches_area(actor.replace("Lab:Persistent", "../Lab:Persistent"), CROSSROADS))
        self.assertEqual(door.actor_map(
            "Door_C /WorkshopPack/Maps/Lab.Lab:PersistentLevel.Door_C_11"), "/WorkshopPack/Maps/Lab")

    async def test_close_is_acknowledged_even_when_periodic_sample_already_says_closed(self):
        self.bridge.command.return_value = {
            **self.host.last_game, "sequence": 11,
            "ack": {"message": "stock hinged door interaction dispatched open"},
        }
        reply = await self.interact()
        self.assertIs(reply[door.RESULT]["open"], False)
        self.assertEqual(reply[door.DELTA]["sequence"], 11)
        self.assertEqual(await self.interact(), reply)
        self.host.last_game = {"state": "opening", "map": CROSSROADS}
        self.host.native_recipients = lambda: {}
        self.assertEqual(await self.interact(), reply)
        completed = self.operation
        self.operation = "c" * 32
        with self.assertRaisesRegex(party.RuleError, "^stock_door_scope_unavailable$"):
            await self.interact()
        self.operation = completed
        self.host.zone_epoch = "d" * 32
        with self.assertRaisesRegex(party.RuleError, "^stock_door_scope_unavailable$"):
            await self.interact()
        self.bridge.command.assert_awaited_once_with(door.TAG + "-guest-interact", self.actor, "guest pawn", timeout=4)
        self.bridge.wait_for.assert_not_awaited()

    async def test_locked_refusal_comes_from_live_door_even_before_census_is_ready(self):
        self.host.last_game.pop(door.KEY)
        self.bridge.command.side_effect = RuntimeError("stock_door_locked")
        with self.assertRaisesRegex(party.RuleError, "^stock_door_locked$"):
            await self.interact()
        self.bridge.command.assert_awaited_once()
        self.assertEqual(self.host.party["receipts"]["guest"], [])

    async def test_resident_dispatch_requires_desired_state_and_passes_authenticated_character(self):
        local = "Player_FP_C local host"
        self.host.last_game["pawns"] = {"local": {"name": local}}
        self.bridge.command.return_value = {
            **self.host.last_game, door.LOCAL_SCOPE: local,
            "ack": {"id": "c" * 32, "message": door.UNCHANGED},
        }
        future = asyncio.get_running_loop().create_future()

        async def request(target):
            return await self.actions.dispatch(self.host, self.bridge, "guest", f"{self.epoch}@{target}",
                                               self.operation, future, resident=True)

        with self.assertRaisesRegex(party.RuleError, "^stock_door_scope_unavailable$"):
            await request(self.actor)
        self.bridge.command.assert_not_awaited()
        reply = await request(f"{self.actor}|closed")
        self.assertEqual(reply[door.RESULT], {"actor": self.actor, "open": False})
        self.bridge.command.assert_awaited_once_with(
            door.DISPATCH, self.actor, "guest pawn", "closed", "guest", timeout=4,
        )

    async def test_resident_streamed_hinge_routes_and_refuses_missing_occurrence(self):
        actor = "stream:Lab-Door_C /WorkshopPack/Rooms/Lab-copy.Upper-Lab:PersistentLevel.Lab-Door_11"
        local = "Player_FP_C local host"
        game = self.host.last_game
        game.update(pawns={"local": {"name": local}}, native_stock_doors={actor: self.closed})
        self.bridge.command.return_value = {
            **game, door.LOCAL_SCOPE: local, "ack": {"id": "c" * 32, "message": door.UNCHANGED},
        }
        future = asyncio.get_running_loop().create_future()
        target = f"{self.epoch}@{actor}|closed"
        reply = await self.actions.dispatch(self.host, self.bridge, "guest", target, self.operation, future, resident=True)
        self.assertEqual(reply[door.RESULT], {"actor": actor, "open": False})
        self.bridge.command.assert_awaited_once_with(door.DISPATCH, actor, "guest pawn", "closed", "guest", timeout=4)
        self.assertIn(actor, self.actions.world_frame(game, self.epoch)["doors"])
        game.update(sequence=9, native_stock_doors={})
        self.assertEqual(self.actions.world_frame(game, self.epoch)["doors"], {})
        self.bridge.command.side_effect = RuntimeError("stock_door_scope_unavailable")
        with self.assertRaisesRegex(party.RuleError, "^stock_door_scope_unavailable$"):
            await self.actions.dispatch(self.host, self.bridge, "guest", target, "e" * 32, future, resident=True)

    def test_streamed_door_retirement_fences_same_sequence_delayed_receipt(self):
        actor = "stream:Door_C /WorkshopPack/Rooms/Lab_copy.Lab:PersistentLevel.Door_C_11"
        scope = {"map": CROSSROADS, "epoch": self.epoch}
        guest = door.GuestView()
        prior = {**scope, "sequence": 10, "doors": {actor: self.closed}}
        gameplay = {door.KEY: prior}
        guest.reconcile(gameplay, CROSSROADS, self.epoch)
        receipt = {**scope, "sequence": 11, "doors": {actor: dict(self.closed, open=True, yaw=90)}}
        self.assertEqual(guest.accept(gameplay, receipt, CROSSROADS, self.epoch, actor), receipt)
        retired = {**scope, "sequence": 11, "doors": {}}
        gameplay[door.KEY] = retired
        guest.reconcile(gameplay, CROSSROADS, self.epoch)
        self.assertIsNone(guest.accept(gameplay, receipt, CROSSROADS, self.epoch, actor))
        self.assertEqual(gameplay[door.KEY], retired)

    async def test_native_settlement_matches_dispatch_and_preserves_the_world_snapshot(self):
        dispatch = "c" * 32
        opening = {**self.closed, "open": True}
        snapshot = {**self.host.last_game, "sequence": 11, door.KEY: {self.actor: opening},
                    "ack": {"id": dispatch, "message": "stock hinged door interaction dispatched open|0|10|0|0|0|0"}}
        self.bridge.command.return_value = snapshot
        completion = asyncio.get_running_loop().create_future()
        self.assertIsNone(await self.interact(completion))

        def record(ticket, sequence, yaw="10"):
            pose = ("native-stock-door", CROSSROADS, self.actor, "0", "1", "0", "0", yaw, *("0",) * 10, "1")
            fields = ("stock-door-settled", ticket, str(sequence), "350", *pose)
            return "\t".join(fields).encode()

        self.actions.settle(self.host, [record("d" * 32, 12), record(dispatch, 10), record(dispatch, 12, yaw="2")])
        self.assertFalse(completion.done())
        self.actions.settle(self.host, [record(dispatch, 12)])
        response = completion.result()
        self.assertEqual(response[door.SETTLEMENT], {"source": "memory_input", "host_dispatch_to_settle_ms": 350})
        self.assertEqual(response[door.DELTA]["sequence"], 12)
        self.assertIs(response[door.RESULT]["open"], False)
        self.assertEqual(response[door.DELTA]["doors"][self.actor]["yaw"], 10)
        self.assertIs(self.host.last_game, snapshot)
        self.assertEqual((await self.interact())[door.DELTA], response[door.DELTA])
        published = self.actions.world_frame(self.host.last_game, self.epoch)
        self.assertEqual(published, response[door.DELTA])
        other = self.actor.replace("_1719", "_1720")
        same_frame = {**snapshot, "sequence": 12, door.KEY: {self.actor: opening, other: self.closed}}
        self.assertEqual(self.actions.world_frame(same_frame, self.epoch)["doors"],
                         {self.actor: response[door.DELTA]["doors"][self.actor], other: self.closed})
        newer = {**same_frame, "sequence": 13}
        self.assertEqual(self.actions.world_frame(newer, self.epoch), door.frame(newer, self.epoch))
        self.assertFalse(self.actions.confirmed)

    async def test_compact_dispatch_still_waits_for_exact_target_transform(self):
        dispatch, host_pawn = "c" * 32, "host pawn"
        game = self.host.last_game
        game.update(sequence=11, pawns={"local": {"name": host_pawn}})
        reply = {"state": "hosting", "map": CROSSROADS, "sequence": 11, door.LOCAL_SCOPE: host_pawn,
                 "ack": {"id": dispatch, "message": "stock hinged door interaction dispatched closed|0|90|0|0|0|0"}}
        self.bridge.command.return_value = reply
        completion = asyncio.get_running_loop().create_future()
        self.assertIsNone(await self.interact(completion))
        self.assertIs(self.host.last_game, game)
        self.actions.settle(self.host)
        self.assertFalse(completion.done())
        row = ("native-stock-door", CROSSROADS, self.actor, "0", "1", "1", "0", "90", *("0",) * 10, "1")
        fields = ("stock-door-settled", dispatch, "12", "350", *row)
        self.actions.settle(self.host, ["\t".join(fields).encode()])
        self.assertIs((await completion)[door.RESULT]["open"], True)
        self.assertIs(self.host.last_game, game)

    async def test_new_world_frame_preserves_confirmation_over_a_cached_door_reading(self):
        dispatch, host_pawn = "c" * 32, "host pawn"
        other = self.actor.replace("_1719", "_1720")
        game = self.host.last_game
        game.update(sequence=11, pawns={"local": {"name": host_pawn}})
        self.bridge.command.return_value = {
            "state": "hosting", "map": CROSSROADS, "sequence": 11, door.LOCAL_SCOPE: host_pawn,
            "ack": {"id": dispatch, "message": "stock hinged door interaction dispatched closed|0|90|0|0|0|0"},
        }
        pending = asyncio.get_running_loop().create_future()
        self.assertIsNone(await self.interact(pending))
        cached = {**self.closed, door.OBSERVED: 10}
        game.update(sequence=15, native_stock_doors={self.actor: cached, other: dict(self.closed, open=True, yaw=45)})
        row = (door.TAG, CROSSROADS, self.actor, "0", "1", "1", "0", "90", *("0",) * 10, "1", "12")
        record = ("stock-door-settled", dispatch, "12", "350", *row)
        self.actions.settle(self.host, ["\t".join(record).encode()])
        self.assertTrue(pending.done())
        receipt = pending.result()[door.DELTA]["doors"][self.actor]
        self.assertTrue(receipt["open"])
        for world_sequence in (15, 22):
            game["sequence"] = world_sequence
            frame = self.actions.world_frame(game, self.epoch)
            self.assertEqual(frame["doors"][self.actor], receipt)
            self.assertEqual(frame["doors"][other]["yaw"], 45)
            self.assertEqual(frame["doors"][self.actor][door.OBSERVED], 12)
        game[door.KEY][self.actor] = {**cached, door.OBSERVED: 22}
        self.assertFalse(self.actions.world_frame(game, self.epoch)["doors"][self.actor]["open"])
        self.assertFalse(self.actions.confirmed)

    def test_guest_accepts_matching_door_receipt_after_newer_unrelated_world_update(self):
        view = door.GuestView()
        other = self.actor.replace("_1719", "_1720")
        before = dict(self.closed, observed_at=10)
        opened = dict(before, open=True, yaw=90, observed_at=12)
        scope = {"map": CROSSROADS, "epoch": self.epoch}
        game = {door.KEY: {**scope, "sequence": 20,
                          "doors": {self.actor: before, other: dict(self.closed, open=True, observed_at=20)}}}
        view.reconcile(game, CROSSROADS, self.epoch)
        receipt = {**scope, "sequence": 12, "doors": {self.actor: opened}}
        self.assertEqual(view.accept(game, receipt, CROSSROADS, self.epoch, self.actor), receipt)
        stale = {**scope, "sequence": 21, "doors": {self.actor: before, other: dict(self.closed, observed_at=21)}}
        game = {door.KEY: stale}
        view.reconcile(game, CROSSROADS, self.epoch)
        self.assertEqual(game[door.KEY]["doors"][self.actor], opened)
        self.assertEqual(game[door.KEY]["doors"][other], stale["doors"][other])
        self.assertEqual(game[door.KEY]["sequence"], 21)
        game = {door.KEY: {**stale, "sequence": 23, "doors": {self.actor: dict(before, observed_at=23)}}}
        view.reconcile(game, CROSSROADS, self.epoch)
        self.assertFalse(game[door.KEY]["doors"][self.actor]["open"])
        self.assertIsNone(view.accept(game, receipt, CROSSROADS, self.epoch, self.actor))
        self.assertIsNone(view.accept(game, dict(receipt, sequence=24), CROSSROADS, self.epoch, self.actor))

    def test_unchanged_doors_reuse_the_published_frame_until_a_pose_or_visibility_changes(self):
        closed = dict(self.closed, observed_at=8)
        first = self.actions.world_frame({**self.host.last_game, door.KEY: {self.actor: closed}}, self.epoch)
        static = {**self.host.last_game, "sequence": 13, door.KEY: {self.actor: dict(closed)}}
        self.assertIs(self.actions.world_frame(static, self.epoch), first)
        opened = dict(closed, open=True, yaw=90, observed_at=14)
        changed = {**static, "sequence": 14, door.KEY: {self.actor: opened}}
        self.assertEqual(self.actions.world_frame(changed, self.epoch)["doors"], {self.actor: opened})
        absent = {**changed, "sequence": 15, door.KEY: {}}
        retired = self.actions.world_frame(absent, self.epoch)
        self.assertEqual(retired, {"map": CROSSROADS, "epoch": self.epoch, "sequence": 15, "doors": {}})
        self.assertIs(self.actions.world_frame(dict(absent, sequence=16), self.epoch), retired)
        self.assertEqual(self.actions.world_frame(absent, "e" * 32),
                         {"map": CROSSROADS, "epoch": "e" * 32, "sequence": 15, "doors": {}})
    async def test_pending_motion_releases_dispatch_and_deduplicates_until_authoritative_frame(self):
        reply = {**self.host.last_game, "sequence": 11,
                 "ack": {"message": "stock hinged door interaction dispatched closed"}}
        self.bridge.command.return_value = reply
        opened = {**self.closed, "open": True, "yaw": 90}
        frame = {**reply, "sequence": 12, door.KEY: {self.actor: opened}}

        pending, duplicate = (asyncio.get_running_loop().create_future() for _ in range(2))
        self.assertIsNone(await self.interact(pending))
        self.assertIsNone(await self.interact(duplicate))
        for unfinished in (dict(frame, sequence=10), reply):
            self.host.last_game = unfinished
            self.actions.settle(self.host)
            self.assertFalse(pending.done())
        self.host.last_game = frame
        self.actions.settle(self.host)
        self.assertIs((await pending)[door.RESULT]["open"], True)
        self.assertEqual(await pending, await duplicate)
        self.bridge.command.assert_awaited_once()
        self.bridge.wait_for.assert_not_awaited()

    async def test_reported_open_has_one_motion_and_one_receipt_per_request(self):
        self.host.party["players"]["other"] = {"downed": False}
        self.host.native_recipients = lambda: {seat: {"connected": True, "pawn": seat + " pawn"}
                                               for seat in ("guest", "other")}
        self.bridge.command.return_value = {**self.host.last_game, "sequence": 11,
                                            "ack": {"message": "stock hinged door interaction dispatched closed"}}
        target = f"{self.epoch}@{self.actor}|open"
        self.assertEqual(door.target_actor(f"stock-door:{self.actor}|open"), self.actor)
        self.assertIsNone(door.target_actor(f"stock-door:{self.actor}|toggle"))
        first, second, opposite = (asyncio.get_running_loop().create_future() for _ in range(3))
        self.assertIsNone(await self.actions.dispatch(self.host, self.bridge, "guest", target, self.operation, first))
        operation = "d" * 32
        self.assertIsNone(await self.actions.dispatch(self.host, self.bridge, "other", target, operation, second))
        with self.assertRaisesRegex(party.RuleError, "^stock_door_in_motion$"):
            await self.actions.dispatch(self.host, self.bridge, "other", target[:-4] + "closed", "e" * 32, opposite)
        self.bridge.command.assert_awaited_once_with(door.DISPATCH, self.actor, "guest pawn", "open", timeout=4)
        opened = dict(self.closed, open=True, yaw=90)
        self.host.last_game.update(sequence=12, native_stock_doors={self.actor: opened})
        self.actions.settle(self.host)
        self.assertEqual(await first, await second)
        replay = await self.actions.dispatch(self.host, self.bridge, "other", target, operation, opposite)
        self.assertEqual(replay, {key: value for key, value in second.result().items() if key != "ok"})

    async def test_matching_report_confirms_the_exact_readback_without_a_toggle(self):
        self.host.last_game["pawns"] = {"local": {"name": "host pawn"}}
        nonce = "e" * 32
        target = f"{self.epoch}@{self.actor}|open"
        self.bridge = runtime.Bridge(None, None)

        async def readback(payload, timeout):
            fields = payload.decode().strip().split("\t")
            self.assertEqual(fields[1:4], [door.DISPATCH, self.actor, "guest pawn"])
            self.assertIn(fields[4], {"open", "closed"})
            return (f"native-stock-interaction-reply\t1\t{fields[0]}\thosting\t{CROSSROADS}\t8\thost pawn\taccepted\t{door.UNCHANGED}\n"
                    f"{door.TAG}\t{CROSSROADS}\t{self.actor}\t0\t1\t1\t0\t90\t0\t0\t0\t0\t1\t2\t3\t4\t5\t6\t3\t9\n")

        command = AsyncMock(side_effect=readback)
        self.bridge.local_bridge = SimpleNamespace(command=command)
        pending = asyncio.get_running_loop().create_future()
        result = await self.actions.dispatch(self.host, self.bridge, "guest", target, self.operation, pending)
        self.assertEqual(result[door.RESULT], {"actor": self.actor, "open": True})
        self.assertEqual(result[door.DELTA]["doors"][self.actor][door.OBSERVED], 9)
        self.assertFalse(self.actions.pending)
        self.assertEqual(self.actions.world_frame(self.host.last_game, self.epoch), result[door.DELTA])
        self.assertEqual(await self.actions.dispatch(self.host, self.bridge, "guest", target, self.operation, pending), result)
        with self.assertRaisesRegex(RuntimeError, "did not confirm the reported stock door outcome"):
            await self.actions.dispatch(self.host, self.bridge, "guest", target[:-4] + "closed", nonce, pending)

    async def test_matching_report_can_reuse_an_unchanged_periodic_door_row(self):
        opened = dict(self.closed, open=True, yaw=90, observed_at=9)
        self.bridge.command.return_value = {
            **self.host.last_game, "sequence": 12, door.KEY: {self.actor: opened}, "ack": {"message": door.UNCHANGED},
        }
        target = f"{self.epoch}@{self.actor}|open"
        pending = asyncio.get_running_loop().create_future()
        result = await self.actions.dispatch(self.host, self.bridge, "guest", target, self.operation, pending)
        self.assertEqual(result[door.RESULT], {"actor": self.actor, "open": True})
        self.assertEqual(result[door.DELTA], door.frame(self.bridge.command.return_value, self.epoch))
        self.assertFalse(self.actions.pending)

    async def test_retained_streamed_hinge_finishes_from_the_scoped_stock_press(self):
        actor = "stream:Door_C /WorkshopPack/Rooms/Lab_copy.Lab:PersistentLevel.Door_C_11"
        target = f"{self.epoch}@{actor}|stock-open"
        self.host.last_game["pawns"] = {"local": {"name": "host pawn"}}
        self.bridge = runtime.Bridge(None, None)

        async def readback(payload, timeout):
            nonce, action, source, pawn, desired, character = payload.decode().strip().split("\t")
            self.assertEqual((action, source, pawn, desired, character),
                             (door.DISPATCH, actor, "guest pawn", "stock-open", "guest"))
            return (f"native-stock-interaction-reply\t1\t{nonce}\thosting\t{CROSSROADS}\t8\thost pawn\taccepted\t{door.RETAINED}\n"
                    f"{door.TAG}\t{CROSSROADS}\t{actor}\t0\t0\t1\t0\t90\t0\t0\t0\t0\t1\t2\t3\t4\t5\t6\t3\t9\n")

        command = AsyncMock(side_effect=readback)
        self.bridge.local_bridge = SimpleNamespace(command=command)
        future = asyncio.get_running_loop().create_future()
        self.assertEqual(door.target_actor(f"{door.TARGET_PREFIX}{actor}|stock-open"), actor)
        self.assertIsNone(door.target_actor(f"{door.TARGET_PREFIX}{self.actor}|stock-open"))
        result = await self.actions.dispatch(self.host, self.bridge, "guest", target, self.operation, future, resident=True)
        self.assertEqual(result[door.RESULT], {"actor": actor, "open": True})
        self.assertEqual(result[door.DELTA]["doors"][actor][door.OBSERVED], 9)
        self.assertFalse(self.actions.pending)
        self.assertEqual(await self.actions.dispatch(self.host, self.bridge, "guest", target, self.operation, future,
                                                     resident=True), result)
        command.assert_awaited_once()

    async def test_travel_refuses_pending_motion_before_it_can_confirm_in_another_visit(self):
        self.bridge.command.return_value = {**self.host.last_game, "sequence": 11,
                                            "ack": {"message": "stock hinged door interaction dispatched closed"}}
        pending = asyncio.get_running_loop().create_future()
        self.assertIsNone(await self.interact(pending))
        self.host.zone_epoch = "c" * 32
        self.actions.settle(self.host)
        self.assertEqual(await pending, {"ok": False, "error": "stock_door_scope_unavailable"})
        self.assertFalse(self.host.party["receipts"]["guest"])

    def test_receipts_are_ordered_per_door_and_reconciled_against_snapshots(self):
        other = self.actor.replace("_1719", "_1720")
        visit = {"map": CROSSROADS, "epoch": self.epoch}
        view = door.GuestView()
        baseline = {**visit, "sequence": 8, "doors": {self.actor: self.closed, other: self.closed}}
        gameplay = {door.KEY: baseline}
        view.reconcile(gameplay, CROSSROADS, self.epoch)
        opened = dict(self.closed, open=True, yaw=90)
        newer = {**visit, "sequence": 10, "doors": {self.actor: opened}}
        earlier = {**visit, "sequence": 9, "doors": {other: opened}}
        self.assertEqual(view.accept(gameplay, newer, CROSSROADS, self.epoch, self.actor), newer)
        self.assertEqual(view.accept(gameplay, earlier, CROSSROADS, self.epoch, other), earlier)
        self.assertEqual(gameplay[door.KEY]["doors"], {self.actor: opened, other: opened})
        self.assertIsNone(view.accept(gameplay, {**earlier, "doors": {self.actor: self.closed}},
                                      CROSSROADS, self.epoch, self.actor))

        snapshot = {**baseline, "sequence": 9, "doors": {self.actor: self.closed, other: opened}}
        gameplay = {door.KEY: snapshot}
        view.reconcile(gameplay, CROSSROADS, self.epoch)
        self.assertEqual(gameplay[door.KEY]["doors"], {self.actor: opened, other: opened})
        self.assertEqual(snapshot["doors"][self.actor], self.closed)
        self.assertNotIn(other, view.receipts)

        snapshot = {**baseline, "sequence": 11}
        gameplay = {door.KEY: snapshot}
        view.reconcile(gameplay, CROSSROADS, self.epoch)
        self.assertEqual(gameplay[door.KEY], snapshot)
        self.assertIsNone(view.accept(gameplay, newer, CROSSROADS, self.epoch, self.actor))

    async def test_compact_projection_applies_only_verified_doors_and_keeps_other_world_state(self):
        other = self.actor.replace("_1719", "_1720")
        untouched = self.actor.replace("_1719", "_1721")
        pawn = "Player_FP_C local guest"
        opened = dict(self.closed, open=True, yaw=90)
        game = {"state": "connected", "map": CROSSROADS, "sequence": 8, "pawns": {"local": {"name": pawn}},
                "native_wallet": 20, door.KEY: {self.actor: self.closed, other: self.closed, untouched: self.closed}}
        frame = {"map": CROSSROADS, "epoch": self.epoch, "sequence": 9, "doors": {self.actor: opened, other: opened}}
        bridge = runtime.Bridge(None, None)
        bridge._local_status = game
        response = dict(sequence=9, pawn=pawn, actor=self.actor)

        async def command(payload, timeout):
            nonce, action, area, first, second = payload.decode().strip().split("\t")
            self.assertEqual((action, area), (door.PROJECT, CROSSROADS))
            self.assertTrue(first.startswith(self.actor + "|") and second.startswith(other + "|"))
            return (f"native-stock-interaction-reply\t1\t{nonce}\tconnected\t{area}\t{response['sequence']}\t"
                    f"{response['pawn']}\taccepted\tstock door flags and hinge transform synchronized|2\n"
                    f"{door.TAG}\t{area}\t{response['actor']}\t0\t1\t1\t0\t90\t0\t0\t0\t0\t1\t2\t3\t4\t5\t6\t3\n")

        bridge.local_bridge = SimpleNamespace(command=command)
        updated = await door.project(bridge, game, frame, self.epoch)
        self.assertIs(bridge._local_status, game)
        self.assertIs(updated["pawns"], game["pawns"])
        self.assertEqual(updated["native_wallet"], 20)
        self.assertEqual(updated["sequence"], 8)
        self.assertTrue(door.matches(updated[door.KEY][self.actor], opened))
        self.assertEqual(updated[door.KEY][self.actor]["knob_location"], [4, 5, 6])
        self.assertIs(updated[door.KEY][other], self.closed)
        self.assertIs(updated[door.KEY][untouched], self.closed)
        response["pawn"] = "departed pawn"
        self.assertIs(await door.project(bridge, game, frame, self.epoch), game)
        response.update(pawn=pawn, sequence=7)
        self.assertIs(await door.project(bridge, game, frame, self.epoch), game)
        response.update(sequence=9, actor=untouched)
        with self.assertRaisesRegex(RuntimeError, "did not match"):
            await door.project(bridge, game, frame, self.epoch)

    async def test_resident_projection_seeds_unknown_doors_in_bounded_visit_batches(self):
        session, save_scope = "c" * 32, "d" * 32
        pawn = f"Player_FP_C {CROSSROADS}.CrossRoads_P:PersistentLevel.Player_FP_C_1"
        visit = session, self.epoch, save_scope, pawn
        game = {"state": "connected", "map": CROSSROADS, "sequence": 8, "save_scope": save_scope,
                "pawns": {"local": {"name": pawn}}}
        opened = dict(self.closed, open=True, yaw=90)
        streamed = "stream:Door_C /WorkshopPack/Rooms/Lab_copy.Lab:PersistentLevel.Door_C_11"
        actors = [streamed, *(self.actor.replace("_1719", f"_Door_{index}") for index in range(15))]
        frame = {"map": CROSSROADS, "epoch": self.epoch, "sequence": 9, "doors": dict.fromkeys(actors, opened)}

        async def command(action, area, scope, *rows, timeout, update_status, skip_if_busy):
            self.assertEqual((timeout, update_status, skip_if_busy), (.35, False, True))
            message = "\t".join(("0" * 32, action, area, scope, *rows)) + "\n"
            self.assertLessEqual(len(message.encode()), 1536)
            self.assertLessEqual(len(rows), 13)
            self.assertEqual((action, area, scope), (door.PROJECT, CROSSROADS, "@".join(visit)))
            names = [row.partition("|")[0] for row in rows]
            return dict(game, native_stock_doors=dict.fromkeys(names, opened), sequence=9,
                        ack={"message": "stock door flags and hinge transform synchronized"},
                        **{door.LOCAL_SCOPE: pawn})

        bridge = SimpleNamespace(command=AsyncMock(side_effect=command))
        wrong_scope = (session, self.epoch, "e" * 32, pawn)
        self.assertIs(await door.project(bridge, game, frame, self.epoch, resident_visit=wrong_scope), game)
        bridge.command.assert_not_awaited()
        current = await door.project(bridge, game, frame, self.epoch, resident_visit=visit)
        self.assertGreater(len(current[door.KEY]), 0)
        self.assertLess(len(current[door.KEY]), len(actors))
        while len(current[door.KEY]) < len(actors):
            updated = await door.project(bridge, current, frame, self.epoch, resident_visit=visit)
            self.assertGreater(len(updated[door.KEY]), len(current[door.KEY]))
            current = updated
        self.assertIs(await door.project(bridge, current, frame, self.epoch, resident_visit=visit), current)
        hidden = {**current, door.KEY: {name: item for name, item in current[door.KEY].items() if name != streamed}}
        reshown = await door.project(bridge, hidden, frame, self.epoch, resident_visit=visit)
        self.assertEqual(reshown[door.KEY][streamed], opened)

    async def test_resident_projection_advances_past_unloaded_doors_and_retries_them(self):
        session, save_scope = "c" * 32, "d" * 32
        pawn = f"Player_FP_C {CROSSROADS}.CrossRoads_P:PersistentLevel.Player_FP_C_1"
        visit = session, self.epoch, save_scope, pawn
        game = {"state": "connected", "map": CROSSROADS, "sequence": 8, "save_scope": save_scope,
                "pawns": {"local": {"name": pawn}}}
        opened = dict(self.closed, open=True, yaw=90)
        unloaded = [f"stream:Door_C /WorkshopPack/Rooms/Lab_{i}.Lab:PersistentLevel.Door_C_11"
                    for i in range(18)]
        visible = self.actor
        doors = dict.fromkeys([*unloaded, visible], opened)
        frame = {"map": CROSSROADS, "epoch": self.epoch, "sequence": 9, "doors": doors}
        observed = []
        loaded = {visible}

        async def command(action, area, scope, *rows, timeout, update_status, skip_if_busy):
            self.assertEqual((timeout, update_status, skip_if_busy), (.35, False, True))
            names = [row.partition("|")[0] for row in rows]
            observed.append(names)
            deferred = "".join(f"|{i}" for i, actor in enumerate(names, 1) if actor not in loaded)
            return dict(game, native_stock_doors={actor: opened for actor in names if actor in loaded},
                        sequence=9, ack={"message": "stock door flags and hinge transform synchronized" + deferred},
                        **{door.LOCAL_SCOPE: pawn})

        bridge = SimpleNamespace(command=command)
        view = door.GuestView()

        async def project(current, snapshot):
            return await door.project(bridge, current, snapshot, self.epoch, resident_visit=visit, resident_view=view)

        self.assertIs(await project(game, frame), game)
        first_batch = observed[-1]
        self.assertTrue(first_batch)
        self.assertNotIn(visible, first_batch)
        self.assertEqual(view.project_cursor, len(first_batch))

        exact = {**frame, "doors": {visible: opened}}
        self.assertEqual((await project(game, exact))[door.KEY], {visible: opened})
        self.assertEqual(view.project_cursor, len(first_batch))

        current = game
        for _ in range(len(doors)):
            current = await project(current, frame)
            if visible in current.get(door.KEY, {}):
                break
        self.assertIn(visible, current.get(door.KEY, {}))
        self.assertNotEqual(observed[2], first_batch)

        loaded.add(first_batch[0])
        for _ in range(len(doors)):
            current = await project(current, frame)
            if first_batch[0] in current[door.KEY]:
                break
        self.assertEqual(current[door.KEY], {visible: opened, first_batch[0]: opened})

    async def test_unavailable_stream_is_paced_until_time_state_or_visit_changes(self):
        seat, save = "c" * 32, "d" * 32
        pawn = f"Player_FP_C {CROSSROADS}.CrossRoads_P:PersistentLevel.Player_FP_C_1"
        visit = seat, self.epoch, save, pawn
        game = {"state": "connected", "map": CROSSROADS, "sequence": 8, "save_scope": save,
                "pawns": {"local": {"name": pawn}}}
        actor = "stream:Door_C /WorkshopPack/Rooms/Lab_copy.Lab:PersistentLevel.Door_C_11"
        opened = dict(self.closed, open=True, yaw=90, observed_at=11)
        frame = {"map": CROSSROADS, "epoch": self.epoch, "sequence": 12, "doors": {actor: opened}}
        result = {**game, door.LOCAL_SCOPE: pawn,
                  "ack": {"message": "stock door flags and hinge transform synchronized|u1"}}
        bridge = SimpleNamespace(command=AsyncMock(return_value=result))
        view = door.GuestView()

        async def project(snapshot=frame, *, current=game, lease=visit, immediate=False):
            return await door.project(bridge, current, snapshot, self.epoch, resident_visit=lease,
                                      resident_view=view, immediate=immediate)

        with patch.object(door.time, "monotonic", return_value=10.) as clock:
            self.assertIs(await project(), game)
            clock.return_value = 10.05
            self.assertIs(await project(), game)
            self.assertEqual(bridge.command.await_count, 1)

            mixed = {**frame, "doors": {actor: opened, self.actor: opened}}
            bridge.command.return_value = {**result, door.KEY: {self.actor: opened},
                                           "ack": {"message": "stock door flags and hinge transform synchronized"}}
            self.assertEqual((await project(mixed))[door.KEY], {self.actor: opened})
            self.assertEqual(len(bridge.command.await_args.args), 4)
            self.assertTrue(bridge.command.await_args.args[-1].startswith(self.actor + "|"))
            bridge.command.return_value = result

            changed = {**frame, "doors": {actor: dict(opened, observed_at=13)}}
            await project(changed)
            self.assertEqual(bridge.command.await_count, 3)
            await project(changed, immediate=True)
            self.assertEqual(bridge.command.await_count, 4)
            await project(changed)
            self.assertEqual(bridge.command.await_count, 4)

            clock.return_value = 10.21
            bridge.command.return_value = {**result, door.KEY: changed["doors"],
                                           "ack": {"message": "stock door flags and hinge transform synchronized"}}
            self.assertEqual((await project(changed))[door.KEY], changed["doors"])
            self.assertNotIn(actor, view.projection_retry.pending)
            self.assertEqual(bridge.command.await_count, 5)

            bridge.command.return_value = result
            await project()
            self.assertEqual(bridge.command.await_count, 6)
            new_game = {**game, "save_scope": "e" * 32}
            new_lease = seat, self.epoch, new_game["save_scope"], pawn
            await project(current=new_game, lease=new_lease)
            self.assertEqual(bridge.command.await_count, 7)

    async def test_busy_resident_door_retries_with_the_latest_room_pose(self):
        pawn = f"Player_FP_C {CROSSROADS}.CrossRoads_P:PersistentLevel.Player_FP_C_1"
        visit = "c" * 32, self.epoch, "d" * 32, pawn
        game = {"state": "connected", "map": CROSSROADS, "sequence": 8, "save_scope": visit[2],
                "pawns": {"local": {"name": pawn}}}
        actor = "stream:Door_C /WorkshopPack/Rooms/Lab_copy.Lab:PersistentLevel.Door_C_11"
        open_pose = dict(self.closed, open=True, yaw=90)
        frame = {"map": CROSSROADS, "epoch": self.epoch, "sequence": 10,
                 "doors": {actor: self.closed, self.actor: self.closed}}
        newest = {**frame, "sequence": 11, "doors": {actor: open_pose, self.actor: self.closed}}
        reply = {**game, "sequence": 11, door.LOCAL_SCOPE: pawn, door.KEY: newest["doors"]}

        async def command(*args, skip_if_busy=False, **_options):
            if bridge.command.await_count == 1:
                self.assertTrue(skip_if_busy)
                raise LocalCommandDeferred("busy")
            return reply

        bridge = SimpleNamespace(command=AsyncMock(side_effect=command))
        view = door.GuestView()
        self.assertIs(await door.project(bridge, game, frame, self.epoch,
                                         resident_visit=visit, resident_view=view), game)
        self.assertEqual(view.project_cursor, 0)
        self.assertFalse(view.projection_retry.pending)
        projected = await door.project(bridge, game, newest, self.epoch, resident_visit=visit, resident_view=view)
        self.assertEqual(projected[door.KEY], newest["doors"])
        self.assertTrue(bridge.command.await_args.args[3].startswith(actor + "|0|1|1|0|90|"))
        self.assertEqual(bridge.command.await_args.kwargs, {"timeout": .35, "update_status": False, "skip_if_busy": True})

    async def test_resident_projection_plays_new_motion_after_the_arrival_baseline(self):
        seat, save = "c" * 32, "d" * 32
        pawn = f"Player_FP_C {CROSSROADS}.CrossRoads_P:PersistentLevel.Player_FP_C_1"
        visit = seat, self.epoch, save, pawn
        game = {"state": "connected", "map": CROSSROADS, "sequence": 8, "save_scope": save,
                "pawns": {"local": {"name": pawn}}}
        host_game = {"state": "hosting", "map": CROSSROADS, "sequence": 10}
        view = door.GuestView()
        baseline = self.actions.world_frame(host_game, self.epoch)
        self.assertEqual(baseline["doors"], {})
        view.reconcile({door.KEY: baseline}, CROSSROADS, self.epoch)
        bridge = SimpleNamespace(command=AsyncMock(return_value={
            **game, door.LOCAL_SCOPE: pawn,
            "ack": {"message": "stock door flags and hinge transform synchronized|1"},
        }))
        opened = dict(self.closed, open=True, yaw=90)

        async def sends_motion(observed):
            frame = dict(baseline, sequence=11, doors={self.actor: dict(opened, observed_at=observed)})
            view.reconcile({door.KEY: frame}, CROSSROADS, self.epoch)
            await door.project(bridge, game, frame, self.epoch, resident_visit=visit, resident_view=view)
            return bridge.command.await_args.args[-1].endswith("|motion")

        self.assertFalse(await sends_motion(10))
        self.assertTrue(await sends_motion(11))
        view.reconcile({}, CROSSROADS, "e" * 32)
        self.assertIsNone(view.baseline_sequence)

    def test_resident_press_keeps_exact_session_visit_save_and_pawn(self):
        session, save_scope, pawn = "c" * 32, "d" * 32, "local pawn"
        target = f"{door.TARGET_PREFIX}{self.actor}|open"
        valid = session, self.epoch, save_scope, CROSSROADS, pawn, 3, target
        client = service.Client.__new__(service.Client)
        client.host_session, client.zone_epoch, client.expected_zone = session, self.epoch, CROSSROADS
        client.last_game = {"save_scope": save_scope}
        arrivals = iter(([
            ("e" * 32, *valid[1:]), (session, "e" * 32, *valid[2:]),
            (*valid[:2], "e" * 32, *valid[3:]), (*valid[:3], "/Game/Wrong", *valid[4:]),
            (*valid[:4], "departed pawn", *valid[5:]), valid,
        ], [], []))
        client.bridge = SimpleNamespace(stock_door_presses=lambda: next(arrivals))
        visit = session, self.epoch, CROSSROADS, pawn
        deferred = deque()
        self.assertEqual(list(client.resident_stock_door_inputs(None, deferred)), [])
        self.assertEqual(len(deferred), 3)
        pressed, = client.resident_stock_door_inputs(visit, deferred)
        self.assertIsNotNone(party.REQUEST_ID.fullmatch(pressed[0]))
        self.assertEqual(pressed[1:], (target, 3))
        client.zone_epoch = "f" * 32
        self.assertEqual(list(client.resident_stock_door_inputs(visit, deferred)), [])
        self.assertFalse(deferred)

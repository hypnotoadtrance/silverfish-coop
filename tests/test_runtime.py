import asyncio
import ctypes
import hashlib
import os
from pathlib import Path
from queue import Queue
from tempfile import TemporaryDirectory
import threading
from types import SimpleNamespace
import unittest
import uuid
from unittest.mock import AsyncMock, Mock, patch

from tools.silverfish import guest_request_scope, native_loot, native_resident_placed_pickup, native_world_loot, runtime, service
from tools.silverfish.local_bridge import CRATE_OUTCOME_INPUT_LIMIT, INPUT_LIMIT, LocalBridge, LocalCommandNotSubmitted
from tools.silverfish.control import Control
from tools.silverfish.travel import OBSERVATORY


class LocalBridgeInputTests(unittest.TestCase):
    def test_resident_door_press_retains_the_exact_visit_and_direction(self):
        bridge = runtime.Bridge(Path("unused"), None)
        pawn = "Player_FP_C guest"
        leaf = OBSERVATORY.rsplit("/", 1)[1]
        target = f"stock-door:BasicDoor_Master_BP_C {OBSERVATORY}.{leaf}:PersistentLevel.BasicDoor_Master_BP_C_1|open"
        tokens = ("a" * 32, "b" * 32, "c" * 32)
        row = ["native-stock-door-press", *tokens, OBSERVATORY, pawn, "1", target]
        wrong_map = row[:4] + ["/Game/Other_Map", *row[5:]]
        missing_direction = [*row[:-1], target.removesuffix("|open")]
        door_records = ["\t".join(record).encode("ascii") for record in (row, wrong_map, missing_direction)]
        bridge.local_bridge = Mock(input_ready=Mock(side_effect=[True, False, False]),
                                   read_input=Mock(return_value=[b"interact\t8", *door_records]))
        self.assertEqual(bridge.interactions()[0][1], None)
        self.assertTrue(bridge.stock_interaction_ready())
        self.assertEqual(bridge.stock_door_presses(), [(*tokens, OBSERVATORY, pawn, 1, target)])
        self.assertFalse(bridge.stock_interaction_ready())

    def test_fifo_routes_exact_host_and_guest_stock_trunk_presses(self):
        area = "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P"
        crate, = (name for name, map_path in runtime.AUTHORED_CRATES.items()
                  if map_path == area and name.endswith(":PersistentLevel.StaticMeshActor_1937"))
        pawn = f"Player_FP_C {area}.CrossRoads_P:PersistentLevel.Player_FP_C_2147480900"
        scope, session, visit = "a" * 32, "b" * 32, "c" * 32

        def row(*fields):
            return "\t".join(fields).encode("ascii")

        bridge = runtime.Bridge(Path("unused"), None)
        bridge.local_bridge = Mock(input_ready=Mock(side_effect=[True, False, False]),
                                   read_input=Mock(return_value=[
            row("native-resident-crate-host", scope, area, pawn, "15", crate),
            row("native-resident-crate-host", scope, area, pawn, "16", crate + "_unlisted"),
            row("native-resident-crate-host", scope, OBSERVATORY, pawn, "17", crate),
            row("native-resident-crate-host", scope, area, pawn, "0", crate),
            row("native-resident-crate-press", session, visit, scope, area, pawn, "18", crate),
        ]))
        self.assertEqual(bridge.resident_host_crate_presses(), [(scope, area, pawn, 15, crate)])
        self.assertEqual(bridge.resident_crate_presses(), [(session, visit, scope, area, pawn, 18, crate, None)])

    def test_guest_reload_fifo_keeps_only_newest_fresh_matching_intent(self):
        bridge = runtime.Bridge(Path("unused"), None)
        area = "/Game/Classes/Maps/Maps_OverWorld/Observitory_P"
        pawn = "Player_FP_C guest"
        guid = "A" * 32
        ammo = next(iter(runtime.AMMO_BY_PATH))

        def reload(sequence, *, owner=pawn, barrel="primary", selected=ammo, captured=99980):
            return f"native-guest-reload-intent\t{area}\t{owner}\t{sequence}\t{guid}\t{barrel}\t{selected}\t{captured}".encode()

        bridge.local_bridge = Mock(input_ready=Mock(side_effect=[True, False, False]), read_input=Mock(return_value=[
            reload(1), reload(2, barrel="loki"), reload(3, captured=98000), reload(4, captured=100100),
            reload(5, owner="old pawn"), reload(6, selected="unknown-ammo"),
            f"native-guest-primary-intent\t1\t{area}\t{pawn}\t{guid}\tcamera".encode(),
        ]))
        with patch.object(runtime.time, "time", return_value=100):
            self.assertEqual(bridge.take_guest_reload_input(area, pawn), {
                "map": area, "pawn": pawn, "sequence": 2, "guid": guid, "barrel": "loki",
                "ammo_class": ammo, "captured_ms": 99980,
            })
            self.assertIsNone(bridge.take_guest_reload_input(area, pawn))
        self.assertEqual(bridge.native_primary_input_requests(), [(1, area, pawn, guid, "camera")])

    def test_host_camera_uses_resident_input_alongside_guest_primary(self):
        bridge = runtime.Bridge(Path("unused"), None)
        area = "/Game/Classes/Maps/Maps_OverWorld/DeadBridge_P"
        guid = "A" * 32
        host = f"native-host-camera-intent\t1\t{area}\tHost pawn\t{guid}".encode()
        guest = f"native-guest-primary-intent\t2\t{area}\tGuest pawn\t{guid}\tcamera".encode()
        bridge.local_bridge = Mock(input_ready=Mock(side_effect=[True, False, False]),
                                   read_input=Mock(return_value=[host, guest]))
        self.assertEqual(bridge.native_host_camera_requests(), [(1, area, "Host pawn", guid)])
        self.assertEqual(bridge._take_local_inputs(bridge._local_primary_records), [guest])
        self.assertEqual(bridge.native_host_camera_requests(), [])

    def test_reads_only_the_requested_batch_and_preserves_record_boundaries(self):
        library = Mock()
        bridge = LocalBridge(library)
        first = b"wire-board\trow\n"
        second = b"interact\t1\n"
        third = b"next"
        records = [first, second, third]

        def read(buffer, capacity, lengths, limit):
            self.assertGreaterEqual(capacity, INPUT_LIMIT * limit)
            batch = records[:limit]
            del records[:limit]
            packed = b"".join(batch)
            ctypes.memmove(buffer, packed, len(packed))
            for index, line in enumerate(batch):
                lengths[index] = len(line)
            return len(batch)

        library.SilverfishBridgeReadInputBatchV1.side_effect = read
        self.assertEqual(bridge.read_input(0), [])
        self.assertEqual(bridge.read_input(2), [first[:-1], second[:-1]])
        self.assertEqual(bridge.read_input(), [third])
        self.assertEqual(bridge.read_input(), [])
        library.SilverfishBridgeReadInputV1.assert_not_called()

    def test_older_native_bridge_can_still_read_one_record_at_a_time(self):
        library = Mock()
        del library.SilverfishBridgeReadInputBatchV1
        del library.SilverfishBridgeEnableCrateOutcomeInputV1
        bridge = LocalBridge(library)
        rows = iter([b"interact\t1\n", b""])

        def read(buffer, capacity):
            self.assertEqual(capacity, INPUT_LIMIT)
            row = next(rows)
            ctypes.memmove(buffer, row, len(row))
            return len(row)

        library.SilverfishBridgeReadInputV1.side_effect = read
        bridge.enable_crate_outcome_input()
        self.assertEqual(bridge.read_input(), [b"interact\t1"])

    def test_extended_input_keeps_two_full_typed_crate_items_with_their_press(self):
        library = Mock()
        library.SilverfishBridgeEnableCrateOutcomeInputV1.return_value = 1
        bridge = LocalBridge(library)
        bridge.enable_crate_outcome_input()
        library.SilverfishBridgeEnableCrateOutcomeInputV1.assert_called_once_with(CRATE_OUTCOME_INPUT_LIMIT)

        crate = native_loot.default_crate(OBSERVATORY)
        level = f"{OBSERVATORY}.Observitory_P:PersistentLevel"
        pawn = f"Player_FP_C {level}.Player_FP_C_2147480900"
        press = f"loot-crate-open\t{OBSERVATORY}\t{crate}\t{pawn}\t7"
        rows = [press, f"native-loot-outcome-reply\t1\t7\tconnected\t{OBSERVATORY}\t{crate}\t7\taccepted\trolled",
                "loot-traits\t0\tnone\t0"]
        typed = []
        for index, (name, count) in enumerate((("Item_MRE", 1), ("Ammo_Pistol_BP", 9))):
            guid = f"{index + 1:032X}"
            item = f"{name}_C {level}.{name}_C_{2147480800 + index}"
            item_class = f"/Game/Classes/Items/{name}.{name}_C"
            text = (f"(Item_Class_3_2813641E42AA35FC0693029E4EE49F81=BlueprintGeneratedClass'\"{item_class}\"',"
                    f"Ammo_6_4B455DAC4579E0B5AA2B1794FFE3E788={count},"
                    "Weight_12_11AB9ED547504E78A849A692A36DC938=0.500000,"
                    "Value_15_5D96101F4BADB44D9DC5F0BD5F8A35C9=10,"
                    f"GUID_27_E1095FFF4FE869D46C601BAD3A1A0F9A=(A=0,B=0,C=0,D={index + 1}))")
            rows.extend((f"native-loot-item\t{item}\t{item_class}\t{guid}\t{count}\t"
                         "-1590.0228\t435.3765\t-1697.3687\t0\t-26.4637\t0\t1\t1\t1",
                         f"loot-typed\t{guid}\t{text}"))
            typed.append(text)
        outcome = ("\n".join(rows) + "\n").encode("ascii")
        unrelated = b"interact\t8\n"
        self.assertGreater(len(outcome), INPUT_LIMIT)
        self.assertLessEqual(len(outcome), CRATE_OUTCOME_INPUT_LIMIT)

        def read(buffer, capacity, lengths, limit):
            self.assertGreaterEqual(capacity, CRATE_OUTCOME_INPUT_LIMIT * limit)
            ctypes.memmove(buffer, outcome + unrelated, len(outcome) + len(unrelated))
            lengths[0], lengths[1] = len(outcome), len(unrelated)
            return 2

        library.SilverfishBridgeReadInputBatchV1.side_effect = read
        game = {"map": OBSERVATORY, "state": "connected", "pawns": {"local": {"name": pawn}}}
        presses, outcomes = runtime.split_crate_input_outcomes(game, bridge.read_input(2))
        self.assertEqual(presses, [press.encode("ascii"), unrelated.rstrip(b"\n")])
        decoded = outcomes[7, crate]["outcome"]
        self.assertEqual([item["ammo"] for item in decoded["items"]], [1, 9])
        self.assertEqual(decoded["typed"], typed)


class LocalBridgeCommandTests(unittest.IsolatedAsyncioTestCase):
    async def test_resident_crate_wake_requires_the_complete_abi_and_a_guest_token(self):
        library = Mock()
        del library.SilverfishBridgeStopResidentCrateInputWakeV1
        async with LocalBridge(library).resident_crate_input_wake() as ready:
            self.assertIsNone(ready)
        library.SilverfishBridgeStartResidentCrateInputWakeV1.assert_not_called()

        library = Mock()
        library.SilverfishBridgeStartResidentCrateInputWakeV1.return_value = 0
        async with LocalBridge(library).resident_crate_input_wake() as ready:
            self.assertIsNone(ready)
        library.SilverfishBridgeWaitResidentCrateInputWakeV1.assert_not_called()

    async def test_resident_crate_wake_signals_and_releases_the_waiter_on_cancellation(self):
        library = Mock()
        bridge = LocalBridge(library)
        token = 7
        library.SilverfishBridgeStartResidentCrateInputWakeV1.return_value = token
        stopped = threading.Event()
        waiting, received, pickup_ready = asyncio.Event(), asyncio.Event(), asyncio.Event()
        loop = asyncio.get_running_loop()

        def wait(actual, cursor, maximum_ms):
            self.assertEqual((actual, maximum_ms), (token, 250))
            revision = ctypes.cast(cursor, ctypes.POINTER(ctypes.c_uint64))
            if not revision[0]:
                revision[0] = 2
                return 1
            loop.call_soon_threadsafe(waiting.set)
            self.assertTrue(stopped.wait(1))
            return -1

        library.SilverfishBridgeWaitResidentCrateInputWakeV1.side_effect = wait
        library.SilverfishBridgeStopResidentCrateInputWakeV1.side_effect = lambda _: stopped.set()

        async def run():
            async with bridge.resident_crate_input_wake(pickup_ready) as ready:
                await ready.wait()
                self.assertTrue(pickup_ready.is_set())
                received.set()
                await asyncio.Future()

        worker = asyncio.create_task(run())
        try:
            async with asyncio.timeout(1):
                await waiting.wait()
                await received.wait()
        finally:
            worker.cancel()
            with self.assertRaises(asyncio.CancelledError):
                await worker
        library.SilverfishBridgeStartResidentCrateInputWakeV1.assert_called_once_with()
        library.SilverfishBridgeStopResidentCrateInputWakeV1.assert_called_once_with(token)
        library.SilverfishBridgeReadInputV1.assert_not_called()
        library.SilverfishBridgeReadInputBatchV1.assert_not_called()

    async def test_resident_input_wake_routes_each_batch_to_its_worker(self):
        library = Mock()
        library.SilverfishBridgeStartResidentCrateInputWakeV1.return_value = 7
        signals = Queue()
        library.SilverfishBridgeWaitResidentCrateInputWakeV1.side_effect = lambda *_: signals.get(timeout=2)
        library.SilverfishBridgeStopResidentCrateInputWakeV1.side_effect = lambda _: signals.put(-1)
        stock, combat, presentation = asyncio.Event(), asyncio.Event(), asyncio.Event()
        bridge = LocalBridge(library)

        async with bridge.resident_crate_input_wake(stock_ready=stock, combat_ready=combat,
                                                   presentation_ready=presentation) as crate:
            signals.put(4)
            await asyncio.wait_for(stock.wait(), timeout=1)
            self.assertFalse(crate.is_set())
            self.assertFalse(combat.is_set())
            self.assertFalse(presentation.is_set())
            stock.clear()

            signals.put(2 | 8)
            await asyncio.wait_for(crate.wait(), timeout=1)
            self.assertTrue(combat.is_set())
            self.assertFalse(stock.is_set())
            self.assertFalse(presentation.is_set())
            crate.clear()
            combat.clear()
            signals.put(16)
            await asyncio.wait_for(presentation.wait(), timeout=1)
            self.assertFalse(crate.is_set() or stock.is_set() or combat.is_set())

        library.SilverfishBridgeStopResidentCrateInputWakeV1.assert_called_once_with(7)

    async def test_resident_command_marks_guest_effect_only_after_ticket_submission(self):
        library = Mock()
        bridge = LocalBridge(library)
        scope = guest_request_scope.GuestRequestScope()
        token = guest_request_scope.active.set(scope)
        try:
            library.SilverfishBridgeSubmitV1.side_effect = [0, 23]
            with self.assertRaises(LocalCommandNotSubmitted):
                await bridge.command(b"test", 1)
            self.assertIsNone(scope.first_effect)

            library.SilverfishBridgeWaitV1.side_effect = AttributeError("lost native readback")
            with self.assertRaisesRegex(AttributeError, "lost native readback"):
                await bridge.command(b"test", 1)
            self.assertEqual(scope.first_effect, "game_command")
            library.SilverfishBridgeCancelV1.assert_called_once_with(23)
        finally:
            guest_request_scope.active.reset(token)


class BridgeWalkTests(unittest.IsolatedAsyncioTestCase):
    async def test_continuous_walk_uses_the_native_three_second_limit(self):
        bridge = runtime.Bridge(Path("unused"), None)
        with patch.object(bridge, "command", new_callable=AsyncMock) as command:
            await bridge.walk(0, 1, 3000, continuous=True)
            command.assert_awaited_once_with("walk-continuous", "0", "1", "3000")
            with self.assertRaisesRegex(ValueError, "50 to 3000 ms"):
                await bridge.walk(0, 1, 3001, continuous=True)
            command.assert_awaited_once()

    async def test_discrete_walk_keeps_its_one_second_limit(self):
        bridge = runtime.Bridge(Path("unused"), None)
        with patch.object(bridge, "command", new_callable=AsyncMock) as command:
            await bridge.walk(0, 1, 1000)
            command.assert_awaited_once_with("walk", "0", "1", "1000")
            with self.assertRaisesRegex(ValueError, "50 to 1000 ms"):
                await bridge.walk(0, 1, 1001)
            command.assert_awaited_once()


class LocalCommandTests(unittest.IsolatedAsyncioTestCase):
    async def test_file_bridge_leaves_a_retired_unstarted_request_unpublished(self):
        folder = Path(self.enterContext(TemporaryDirectory()))
        bridge = runtime.Bridge(folder, Mock())
        scope = guest_request_scope.GuestRequestScope(refusal=lambda: "guest_not_active")
        token = guest_request_scope.active.set(scope)
        try:
            with self.assertRaisesRegex(LocalCommandNotSubmitted, "guest_not_active"):
                await bridge.command("stock-claim-test")
        finally:
            guest_request_scope.active.reset(token)
        self.assertIsNone(scope.first_effect)
        self.assertFalse((folder / "command.tsv").exists())

    async def test_inventory_bootstrap_keeps_the_typed_body_and_exact_visit(self):
        bridge = runtime.Bridge(Path("unused"), None)
        session, epoch, scope = "1" * 32, "2" * 32, "3" * 32
        pawn = f"Player_FP_C {OBSERVATORY}.Observitory_P:PersistentLevel.Player_FP_C_42"
        body = "inventory-layout\t1\t8\t0\t1\nitem\tbackpack\t0\tname with café\n".encode()

        async def reply(payload, _timeout):
            header, _, uploaded = payload.partition(b"\n")
            request = header.decode().split("\t")
            nonce, action, *identity = request
            self.assertEqual(identity[:5], [session, epoch, OBSERVATORY, scope, pawn])
            capture = action == runtime._GUEST_INVENTORY_CAPTURE
            self.assertEqual(uploaded, b"" if capture else body)
            if foreign_pawn:
                identity[4] += "_old"
            response = [runtime._GUEST_INVENTORY_REPLY, "1", nonce, action, *identity[:5],
                        "-" if capture else identity[5], "captured" if capture else outcome, reason]
            return "\t".join(response) + "\n" + (body.decode() if capture else "")

        bridge.local_bridge = Mock(command=AsyncMock(side_effect=reply))
        foreign_pawn, outcome, reason = False, "applied", "-"
        self.assertEqual(await bridge.capture_guest_inventory(session, epoch, OBSERVATORY,
                                                               str(uuid.UUID(scope)), pawn), body)
        result = await bridge.project_guest_inventory(session, epoch, OBSERVATORY, scope, pawn, 2, body)
        self.assertEqual(result, {"session": session, "epoch": epoch, "map": OBSERVATORY, "scope": scope,
                                  "pawn": pawn, "revision": 2, "state": "applied"})
        outcome, reason = "already_applied", "guest_inventory_bootstrap_already_applied"
        duplicate = await bridge.project_guest_inventory(session, epoch, OBSERVATORY, scope, pawn, 2, body)
        self.assertEqual(duplicate["state"], "already_applied")
        foreign_pawn = True
        with self.assertRaisesRegex(RuntimeError, "did not match"):
            await bridge.project_guest_inventory(session, epoch, OBSERVATORY, scope, pawn, 2, body)

    async def test_title_cleanup_recovers_only_the_exact_acknowledgement_without_resubmitting(self):
        bridge = runtime.Bridge(Path("unused"), Mock(poll=Mock(return_value=None)))
        area = runtime.native_title_entry.MAP

        def title(nonce, sequence, result="accepted"):
            return (f"schema\t1\nseq\t{sequence}\nack\t{nonce}\t{result}\tstock title cleanup\n"
                    f"session\tidle\tready\t{area}\t0\t0\nnative-save-scope\t-\n")

        async def reply(payload, timeout):
            nonce, *_ = payload.decode().strip().split("\t")
            bridge.local_bridge.read_status.side_effect = [title("a" * 32, 4), title(nonce, 5, result)]
            return title("a" * 32, 3)

        bridge.local_bridge = Mock(command=AsyncMock(side_effect=reply))
        result = "accepted"
        status = await bridge.command("leave", timeout=.1)
        self.assertEqual((status["sequence"], status["state"], status["save_scope"]), (5, "ready", None))
        bridge.local_bridge.command.assert_awaited_once()

        result = "error"
        with self.assertRaisesRegex(RuntimeError, "stock title cleanup"):
            await bridge.command("native-save-scope-release", "b" * 32, timeout=.1)
        self.assertEqual(bridge.local_bridge.command.await_count, 2)

    async def test_compact_guest_health_changes_only_its_current_live_view(self):
        bridge = runtime.Bridge(Path("unused"), None)
        area = "/Game/Maps/Camp"
        session, epoch, token = "a" * 32, "b" * 32, "c" * 32
        pawn = f"Player_FP_C {area}.Camp:PersistentLevel.Player_FP_C_3"
        frame = (f"schema\t1\nseq\t7\nsession\tclient\tconnected\t{area}\t1\t0\n"
                 f"native-save-scope\t{token}\npawn\tlocal\t{pawn}\t250\t1\t2\t3\tController\t250\n"
                 f"native-client-damage\t{area}\t{pawn}\t0\t0\t0\t0\t0\n"
                 f"native-guest-vitals\t{pawn}\t19\t230\t30\n")
        values = ["75", "250", "54.2", "210.75", "-", "40", "0", "-3", "1.7"]

        async def reply(payload, _timeout):
            nonce, action, *arguments = payload.decode().rstrip("\n").split("\t")
            self.assertEqual(action, runtime.GUEST_HEALTH_PROJECT)
            self.assertEqual(arguments, [area, session, epoch, token, pawn, *values, "vitals:23:41"])
            return "\t".join([runtime.GUEST_HEALTH_REPLY, "1", nonce, "7", area, session, returned_epoch, token, pawn,
                              "accepted", runtime.GUEST_HEALTH_PROJECTED, *readback]) + "\n"

        bridge.local_bridge = Mock(command=AsyncMock(side_effect=reply), read_status=Mock(return_value=frame))
        original = bridge.snapshot()
        returned_epoch, readback = epoch, values.copy()
        receipt = await bridge.command(runtime.GUEST_HEALTH_PROJECT, area, session, epoch, token, pawn, *values, "vitals:23:41")
        self.assertIs(bridge.snapshot(), original)
        self.assertIs(bridge.remember_local_guest_health({**original, "sequence": 8}, receipt)["pawns"], original["pawns"])
        merged = bridge.remember_local_guest_health(original, receipt)
        self.assertEqual(bridge.snapshot(), merged)
        self.assertEqual(merged["pawns"]["local"], {**original["pawns"]["local"], "health": 75})
        self.assertEqual(merged[runtime.GUEST_VITALS][pawn], {
            "food": 54.2, "regen": 210.75, "stim": 30, "fatigue": 40, "intox": 0, "sickness": -3, "rads": 1.7})
        bridge.local_bridge.read_status.return_value = frame.replace("seq\t7", "seq\t8")
        self.assertEqual(bridge.snapshot()["pawns"]["local"]["health"], 250)
        self.assertIsNone(bridge._local_guest_health)
        for returned_epoch, bad_health in (("d" * 32, "75"), (epoch, "nan"), (epoch, "75.001")):
            readback[0] = bad_health
            with self.assertRaisesRegex(RuntimeError, "receipt"):
                await bridge.command(runtime.GUEST_HEALTH_PROJECT, area, session, epoch, token, pawn, *values, "vitals:23:41")

    async def test_compact_guest_save_retention_keeps_a_newer_world_sample(self):
        bridge = runtime.Bridge(Path("unused"), None)
        area, pawn, guest = "/Game/Maps/Camp", "Player_FP_C guest", "a" * 32
        before = {"map": area, "state": "hosting", "sequence": 3, "native_guest_save_retention": True}
        newer = {**before, "sequence": 4}
        host = SimpleNamespace(last_game=before, last_seen=1, pending_guest_saves={}, queue_guest_save=Mock())
        wrong_owner = False

        async def reply(payload, timeout):
            nonce, action, target, owner = payload.decode().rstrip("\n").split("\t")
            self.assertEqual((action, target, owner), ("native-guest-save-retain", pawn, guest))
            host.last_game = newer
            if wrong_owner:
                owner = "b" * 32
            return (f"native-guest-save-retention-reply\t1\t{nonce}\t{area}\t{target}\t{owner}"
                    "\taccepted\tretained exact co-op guest inventory\n")

        bridge.local_bridge = Mock(command=AsyncMock(side_effect=reply))
        self.assertTrue(await runtime.native_inventory.retain_guest_save(host, bridge, guest, pawn))
        self.assertIs(host.last_game, newer)
        self.assertEqual(host.last_seen, 1)
        host.queue_guest_save.assert_called_once_with(guest, pawn, game=before)
        wrong_owner = True
        with self.assertRaisesRegex(RuntimeError, "requested guest"):
            await runtime.native_inventory.retain_guest_save(host, bridge, guest, pawn)
        host.queue_guest_save.assert_called_once()

    async def test_host_aim_reply_does_not_replace_a_newer_checkpoint_observation(self):
        avatar = runtime.native_player_avatar
        area, epoch = "/Game/Maps/Camp", "a" * 32
        game = {"sequence": 9, "state": "hosting", "map": area,
                "pawns": {"local": {"name": "Player_FP_C host"}}}
        newer = {**game, "sequence": 10, "checkpoint_revision": 2}
        host = SimpleNamespace(last_game=game, zone_epoch=epoch, guest_avatar_aims={"guest": "rifle"})
        incoming = {"map": area, "epoch": epoch, "outfits": {}, "lighter_modes": {}, "visor_players": []}
        bridge = runtime.Bridge(Path("unused"), None)

        async def complete(action, _area, digest, **kwargs):
            self.assertEqual(action, avatar.HOST_AIM)
            host.last_game = newer
            return {avatar.HOST_CONTROL_REPLY: True, avatar.HOST_AIM_RECEIPT: digest,
                    "state": "hosting", "sequence": sequence, "map": area, "pawn": "Player_FP_C host"}

        bridge.command = AsyncMock(side_effect=complete)
        with patch.object(avatar, "frame", return_value=incoming):
            sequence = 9
            self.assertIs(await avatar.project_host(host, bridge), newer)
            sequence = 10
            result = await avatar.project_host(host, bridge)
            self.assertEqual(result["checkpoint_revision"], 2)
            self.assertEqual(result["sequence"], 10)
            self.assertIn(avatar.HOST_AIM_RECEIPT, result)

    async def test_host_control_receipts_preserve_full_status(self):
        bridge = runtime.Bridge(Path("unused"), None)
        avatar = runtime.native_player_avatar
        area, pawn, digest = "/Game/Maps/Camp", "Player_FP_C host", "a" * 32
        mode = "valid"

        def full(sequence, owner=pawn):
            return (f"schema\t1\nseq\t{sequence}\nack\tprevious\taccepted\tfull\n"
                    f"session\thost\thosting\t{area}\t1\t0\npawn\tlocal\t{owner}\t10\t1\t2\t3\tPC\n")

        async def reply(payload, _timeout):
            nonce, action, target, *arguments = payload.decode().rstrip("\n").split("\t")
            marker = arguments[0] if action == avatar.HOST_AIM else "-"
            if mode == "wrong marker":
                marker = "b" * 32
            if mode == "wrong command":
                action = avatar.PROJECT
            owner = "Player_FP_C replacement" if mode == "wrong pawn" else pawn
            return (f"{avatar.HOST_CONTROL_REPLY}\t1\t{nonce}\t{action}\t{target}\t{owner}"
                    f"\t9\t{marker}\taccepted\tapplied\n")

        bridge.local_bridge = Mock(command=AsyncMock(side_effect=reply))
        bridge.local_bridge.read_status.return_value = full(9)
        initial = bridge.snapshot()
        aim = await bridge.command(avatar.HOST_AIM, area, digest, "5", "rifle")
        self.assertEqual(aim[avatar.HOST_AIM_RECEIPT], digest)
        confirmed = bridge.remember_local_avatar_receipt(initial, aim, hosted=True)
        self.assertEqual(confirmed, {**initial, avatar.HOST_AIM_RECEIPT: digest})
        self.assertEqual(bridge.snapshot(), confirmed)
        sprint = await bridge.command(avatar.GUEST_SPRINTS, area, "Player_FP_C teammate", "1")
        self.assertEqual((sprint["map"], sprint["pawn"], sprint["sequence"]), (area, pawn, 9))
        self.assertLess(sprint["local_reply_bytes"], 256)
        self.assertEqual(bridge.snapshot(), confirmed)
        self.assertIsNone(bridge._local_status)

        bridge.local_bridge.read_status.return_value = full(10)
        self.assertNotIn(avatar.HOST_AIM_RECEIPT, bridge.snapshot())
        for mode, failure in (("wrong marker", "requested pose"), ("wrong command", "match the request")):
            with self.subTest(mode=mode), self.assertRaisesRegex(RuntimeError, failure):
                await bridge.command(avatar.HOST_AIM, area, digest)
        mode = "wrong pawn"
        aim = await bridge.command(avatar.HOST_AIM, area, digest)
        with self.assertRaisesRegex(RuntimeError, "current host"):
            bridge.remember_local_avatar_receipt(initial, aim, hosted=True)

    async def test_avatar_outfit_receipt_preserves_full_status_and_expires_with_its_scope(self):
        bridge = runtime.Bridge(Path("unused"), None)
        avatar = runtime.native_player_avatar
        area, pawn, visit = "/Game/Maps/Camp", "Player_FP_C guest", "b" * 32
        incoming = {"map": area, "epoch": visit, "outfits": {}}
        mode = "compact"

        def full(sequence, who=pawn, ack="previous", readback=""):
            return (f"schema\t1\nseq\t{sequence}\nack\t{ack}\taccepted\tfull\n"
                    f"session\tclient\tconnected\t{area}\t0\t1\npawn\tlocal\t{who}\t10\t1\t2\t3\tPC\n{readback}")

        async def reply(request, timeout):
            nonce, action, target, digest = request.decode().strip().split("\t")
            self.assertEqual((action, target, timeout), (avatar.PROJECT, area, 4))
            if mode == "full":
                return full(11, ack=nonce, readback=f"native-avatar-outfits-receipt\t{digest}\n")
            owner = pawn + "_new" if mode == "wrong pawn" else pawn
            received = "f" * 32 if mode == "wrong outfit" else digest
            target = "/Game/Maps/Depot" if mode == "wrong map" else area
            return f"{avatar.REPLY}\t1\t{nonce}\tconnected\t{target}\t{owner}\t9\t{received}\taccepted\tapplied\n"

        bridge.local_bridge = Mock(command=AsyncMock(side_effect=reply))
        bridge.local_bridge.read_status.return_value = full(9)
        initial = bridge.snapshot()
        view = await avatar.project(bridge, initial, incoming, visit)
        self.assertEqual(set(view) - set(initial), {avatar.RECEIPT})
        self.assertEqual(view["ack"], initial["ack"])
        self.assertIsNone(bridge._local_status)
        self.assertEqual(bridge.snapshot(), view)
        await avatar.project(bridge, bridge.snapshot(), incoming, visit)
        bridge.local_bridge.command.assert_awaited_once()

        bridge.local_bridge.read_status.return_value = full(9, who=pawn + "_new")
        self.assertNotIn(avatar.RECEIPT, bridge.snapshot())
        bridge.local_bridge.read_status.return_value = full(9)
        await avatar.project(bridge, initial, incoming, visit)
        bridge.local_bridge.read_status.return_value = full(10)
        self.assertNotIn(avatar.RECEIPT, bridge.snapshot())
        for mode, expected in (("wrong pawn", "current guest"), ("wrong map", "match the request"),
                               ("wrong outfit", "requested outfit")):
            with self.subTest(mode=mode), self.assertRaisesRegex(RuntimeError, expected):
                await avatar.project(bridge, initial, incoming, visit)

        mode = "full"
        successor = await avatar.project(bridge, initial, incoming, visit)
        self.assertEqual(successor[avatar.RECEIPT], view[avatar.RECEIPT])
        self.assertEqual(successor["sequence"], 11)
        self.assertIs(bridge._local_status, successor)

    async def test_travel_receipt_is_bound_to_departure_without_replacing_the_world_snapshot(self):
        bridge = runtime.Bridge(Path("unused"), None)
        source, destination = "/Game/Maps/Camp", "/Game/Maps/Depot"
        published = {"sequence": 41, "state": "hosting", "map": source}
        bridge._local_status = published
        wrong_destination = False

        async def reply(payload, _timeout):
            request, action, target, *_ = payload.decode().rstrip("\n").split("\t")
            if wrong_destination:
                target = source
            return f"native-travel-reply\t1\t{request}\t{action}\t{target}\t42\taccepted\tzone travel requested\n"

        bridge.local_bridge = Mock(command=AsyncMock(side_effect=reply))
        self.assertEqual((await bridge.command("travel", destination))["ack"]["message"], "zone travel requested")
        self.assertEqual((await bridge.command("travel-party", destination, source))["sequence"], 42)
        wrong_destination = True
        with self.assertRaisesRegex(RuntimeError, "did not match the departure request"):
            await bridge.command("travel-party", destination, source)
        self.assertIs(bridge._local_status, published)

    async def test_spatial_cue_receipts_preserve_status_and_verify_the_exact_strike(self):
        bridge = runtime.Bridge(Path("unused"), None)
        area, pawn, epoch = "/Game/Maps/Camp", "Player_FP_C listener", "a" * 32
        published = {"sequence": 42, "state": "connected", "map": area}
        bridge._local_status = published
        proof_serial = "7"
        proof_point = "1\t2\t3"

        async def reply(payload, _timeout):
            nonce, action, *_ = payload.decode().rstrip("\n").split("\t")
            message = "played" if action == runtime.native_weather_view.LIGHTNING_PLAY else "1:1:0"
            result = f"native-spatial-cue-reply\t1\t{nonce}\t{action}\tconnected\t{area}\t{pawn}\t{epoch}\taccepted\t{message}\n"
            if message == "played":
                result += (f"native-weather-lightning-played\t{epoch}\t{proof_serial}\t{proof_point}"
                           "\t0\t90\t0\t1\t1\t1\t0\n")
            return result

        bridge.local_bridge = Mock(command=AsyncMock(side_effect=reply))
        cue = await bridge.command(runtime.native_anomaly_effects.PLAY_CUES, area, epoch, "1|bottle|1|2|3|1|1")
        self.assertEqual((cue["ack"]["message"], cue["pawn"]), ("1:1:0", pawn))
        self.assertLess(cue[runtime.SPATIAL_CUE_RECEIPT_BYTES], 256)
        strike = runtime.native_weather_view.LIGHTNING_PLAY, epoch, "7", "1", "2", "3", "0", "90", "0"
        receipt = await bridge.command(*strike)
        self.assertEqual(receipt[runtime.native_weather_view.LIGHTNING_PLAYBACK]["position"], [1, 2, 3])
        self.assertFalse(receipt[runtime.native_weather_view.LIGHTNING_PLAYBACK]["audio_component"])
        proof_serial = "6"
        with self.assertRaisesRegex(RuntimeError, "did not match the requested strike"):
            await bridge.command(*strike)
        self.assertIs(bridge._local_status, published)

    async def test_stock_loot_inspection_receipt_preserves_the_resident_world_frame(self):
        bridge = runtime.Bridge(Path("unused"), None)
        area = runtime.AUTHORED_CRATES[runtime.native_loot.CRATE]
        crate = runtime.native_loot.CRATE
        pawn = "Player_FP_C exact participant"
        published = {"sequence": 42, "state": "hosting", "map": area}
        bridge._local_status = published
        reply_pawn = pawn

        async def reply(payload, _timeout):
            nonce, *_ = payload.decode().split("\t")
            row = ("native-loot", "inspect", area, crate, reply_pawn, "1", "ready",
                   "0", "0", "", "0", "24", "0", "0", "-", "0", "0")
            return f"native-loot-inspection-reply\t1\nack\t{nonce}\taccepted\tinspected\n" + "\t".join(row) + "\n"

        bridge.local_bridge = Mock(command=AsyncMock(side_effect=reply))
        response = await bridge.command("native-loot-inspect", pawn, crate)
        self.assertEqual(response["native_loot"]["distance"], 24)
        self.assertGreater(response[runtime.native_loot.INSPECTION_BYTES], 0)
        self.assertIs(bridge._local_status, published)

        reply_pawn = "Player_FP_C stale participant"
        with self.assertRaisesRegex(RuntimeError, "invalid scope"):
            await bridge.command("native-loot-inspect", pawn, crate)
        self.assertIs(bridge._local_status, published)

    async def test_compact_stock_crate_open_requires_every_item_and_the_exact_escrow(self):
        bridge = runtime.Bridge(Path("unused"), None)
        crate = runtime.native_loot.CRATE
        area = runtime.AUTHORED_CRATES[crate]
        pawn, slot = "Player_FP_C exact participant", "stock-escrow"
        published = {"sequence": 42, "state": "hosting", "map": area}
        bridge._local_status = published
        receipt_slot = slot
        items = ["native-loot-item\tTestActor\t/Game/Test.Test_C\t" + "A" * 32
                 + "\t7\t4\t5\t6\t0\t90\t0\t1\t1\t1\n"]

        async def reply(payload, _timeout):
            nonce, *_ = payload.decode().split("\t")
            row = ("native-loot", "open", area, crate, pawn, "1", "opened", "1", "0", "none", "0",
                   "24", "1", "1", receipt_slot, "0", "1")
            return (f"native-loot-open-reply\t1\nack\t{nonce}\taccepted\topened\n"
                    + "\t".join(row) + "\n" + "".join(items))

        bridge.local_bridge = Mock(command=AsyncMock(side_effect=reply))
        request = ("native-loot-open", pawn, crate, slot, "memory-escrow")
        response = await bridge.command(*request)
        item, = response["native_loot"]["items"]
        self.assertEqual((item["guid"], item["ammo"], item["transform"]["position"]), ("A" * 32, 7, [4, 5, 6]))
        self.assertGreater(response[runtime.native_loot.OPEN_REPLY_BYTES], 0)
        self.assertTrue(response["native_loot"]["memory_escrow"])
        resident = (*request, "7", area)
        self.assertEqual((await bridge.command(*resident))["native_loot"], response["native_loot"])
        with self.assertRaisesRegex(RuntimeError, "incomplete"):
            await bridge.command(*request, "0", area)
        with self.assertRaisesRegex(RuntimeError, "invalid scope"):
            await bridge.command(*request, "7", "/Game/Maps/Intro/Intro_P")

        receipt_slot = "different-escrow"
        with self.assertRaisesRegex(RuntimeError, "invalid escrow"):
            await bridge.command(*request)
        receipt_slot = slot
        items.clear()
        with self.assertRaisesRegex(RuntimeError, "malformed"):
            await bridge.command(*request)
        self.assertIs(bridge._local_status, published)

    async def test_resident_trunk_adopt_limits_the_typed_payload_after_lid_and_physics_metadata(self):
        bridge = runtime.Bridge(Path("unused"), None)
        bridge.resident_host_native_status = True
        crate = next(crate for crate, area in runtime.AUTHORED_CRATES.items()
                     if native_loot.resident_vehicle(crate, area) and crate.startswith("Loot_Car_02_BP_C "))
        area = runtime.AUTHORED_CRATES[crate]
        outcome = runtime.native_crate_outcome
        vehicle = ("Player_FP_C exact participant", crate, "stock-escrow", str(uuid.UUID(int=1)), "lid=87.125000")
        item = ("A" * 32, "/Game/Classes/Items/Item_Bandage.Item_Bandage_C")
        typed = "(" + "x" * 1098 + ")"

        async def reply(payload, timeout):
            nonce, action, *fields = payload.decode("ascii").rstrip("\n").split("\t")
            self.assertEqual(action, outcome.ADOPT)
            self.assertEqual(fields, list((*route, *item, typed)))
            return "\t".join((outcome.REPLY, "1", nonce, "hosting", area, crate, route[2],
                              "accepted", "adopted")) + "\n"

        bridge.local_bridge = Mock(command=AsyncMock(side_effect=reply))
        for route in (vehicle, (*vehicle, "junk=1:Prop_Bottle_Plastic_C")):
            adopted = await bridge.command(outcome.ADOPT, *route, *item, typed)
            self.assertEqual((adopted["crate"], adopted["message"]), (crate, "adopted"))
            with self.assertRaisesRegex(ValueError, "Invalid game bridge command value"):
                await bridge.command(outcome.ADOPT, *route, item[0], "x" * 1025, typed)
            with self.assertRaisesRegex(ValueError, "Invalid game bridge command value"):
                await bridge.command(outcome.ADOPT, *route, *item, "x" * 8193)
        self.assertEqual(bridge.local_bridge.command.await_count, 2)

    def test_resident_host_trunk_open_accepts_one_qualified_stock_move_target(self):
        crate = next(crate for crate, area in runtime.AUTHORED_CRATES.items()
                     if native_loot.resident_vehicle(crate, area) and crate.startswith("Loot_Car_02_BP_C "))
        area, pawn, slot = runtime.AUTHORED_CRATES[crate], "Player_FP_C exact participant", "stock-escrow"
        request = ("r", "native-loot-open", pawn, crate, slot, "memory-escrow", "8", area)
        row = ("native-loot", "open", area, crate, pawn, "1", "opened", "1", "0", "none", "1",
               "0", "0", "1", slot, "0", "1")
        header = "native-loot-open-reply\t1\nack\tr\taccepted\topened\n" + "\t".join(row) + "\n"
        tag = native_loot.LID_TARGET_REPLY
        parse = runtime._parse_local_stock_loot
        reply = header + f"{tag}\t91.000000\n"
        self.assertEqual(parse(reply, request, opening=True)["native_loot"]["lid_target"], 91.0)
        self.assertNotIn("lid_target", parse(header, request, opening=True)["native_loot"])
        for invalid in (f"{tag}\t91.000001\n", f"{tag}\tNaN\n", f"{tag}\t-\n",
                        f"{tag}\t89\n{tag}\t90\n"):
            with self.subTest(invalid=invalid), self.assertRaisesRegex(RuntimeError, "malformed"):
                parse(header + invalid, request, opening=True)
        with self.assertRaisesRegex(RuntimeError, "malformed"):
            parse(reply, request[:-2], opening=True)
        with self.assertRaisesRegex(RuntimeError, "invalid scope"):
            parse(reply, (*request[:-1], OBSERVATORY), opening=True)

    def test_resident_crate_replenishment_reply_is_bound_to_the_visit_and_asked_crate(self):
        crate = runtime.native_loot.CRATE
        area = runtime.AUTHORED_CRATES[crate]
        scope, visit, pawn = "1" * 32, "2" * 32, "Player_FP_C exact local pawn"
        request = ("3" * 32, runtime.native_loot.REPLENISHMENT_CHECK, area, scope, visit, pawn, crate)
        header = "\t".join((runtime.native_loot.REPLENISHMENT_REPLY, "1", request[0], *request[2:6], "accepted")) + "\n"
        row = f"stock-crate\t{crate}\treplenished\n"
        parse = runtime.native_loot.parse_replenishment_reply
        key = runtime.native_loot.REPLENISHMENT_RESULTS
        for state in ("replenished", "retained", "unavailable"):
            self.assertEqual(parse(header + row.replace("replenished", state), request), {key: {crate: state}})
        for invalid in (header.replace(visit, "4" * 32) + row, header + row + row,
                        header + row.replace(crate, "wrong"), header + row.replace("replenished", "invalid")):
            with self.assertRaisesRegex(RuntimeError, "did not match"):
                parse(invalid, request)
        with self.assertRaisesRegex(RuntimeError, "omitted"):
            parse(header, request)
        self.assertEqual(parse(header.replace("accepted", "unavailable"), request), {key: None})

    async def test_pickup_presentation_receipts_do_not_replace_resident_status(self):
        bridge = runtime.Bridge(Path("unused"), None)
        bridge.local_bridge = Mock(command=AsyncMock())
        bridge._local_status = {"sequence": 42, "state": "hosting"}

        async def reply(request, timeout):
            nonce, action, *_ = request.decode().split("\t")
            return f"pickup-presentation-ack\t{nonce}\taccepted\t{action}\n"

        bridge.local_bridge.command.side_effect = reply
        for action in (runtime.native_pickup_audio.COMMAND, runtime.native_world_loot.RETIRE,
                       runtime.native_world_loot.PRESENT_CLAIM):
            result = await bridge.command(action, "fixture")
            self.assertEqual(set(result), {"ack"})
            self.assertEqual(result["ack"]["message"], action)
        self.assertEqual(bridge._local_status, {"sequence": 42, "state": "hosting"})

        bridge.local_bridge.command.side_effect = None
        bridge.local_bridge.command.return_value = "pickup-presentation-ack\twrong\taccepted\tretired\n"
        with self.assertRaisesRegex(RuntimeError, "did not match"):
            await bridge.command(runtime.native_world_loot.RETIRE, "fixture")

    async def test_embedded_command_accepts_exact_receipt_without_file_polling(self):
        with TemporaryDirectory() as temporary:
            bridge = runtime.Bridge(Path(temporary), None)

            async def reply(payload, timeout):
                request, action, argument = payload.decode().rstrip("\n").split("\t")
                self.assertEqual((action, argument, timeout), ("walk", "20", 3))
                return (f"schema\t1\nseq\t42\nack\t{request}\taccepted\tmove\n"
                        "session\tclient\tconnected\tObservatory\t1\t0\n")

            bridge.local_bridge = AsyncMock()
            bridge.local_bridge.command.side_effect = reply
            bridge.local_bridge.read_status = Mock(return_value=None)
            result = await bridge.command("walk", "20", timeout=3)
            self.assertEqual(result["sequence"], 42)
            self.assertEqual(result["ack"]["message"], "move")
            self.assertEqual(list(bridge.directory.iterdir()), [])
            status_file = bridge.directory / "status.tsv"
            frame = "schema\t1\nseq\t{}\nsession\tclient\tconnected\tObservatory\t1\t0\n"
            status_file.write_text(frame.format(41), encoding="utf-8")
            self.assertEqual(bridge.snapshot()["sequence"], 42)
            status_file.write_text(frame.format(43), encoding="utf-8")
            self.assertEqual(bridge.snapshot()["sequence"], 43)

    async def test_memory_status_replaces_file_polls_and_preserves_newer_command_receipts(self):
        with TemporaryDirectory() as temporary:
            bridge = runtime.Bridge(Path(temporary), Mock(poll=Mock(return_value=None)))
            frame = "schema\t1\nseq\t{}\nsession\tclient\tconnected\tObservatory\t1\t0\n"
            (bridge.directory / "status.tsv").write_text(frame.format(10), encoding="utf-8")
            bridge.local_bridge = Mock()
            bridge.local_bridge.read_status.return_value = frame.format(11)
            bridge.local_bridge.input_ready.return_value = False
            bridge.local_bridge.status_ready.return_value = True
            self.assertEqual(bridge.snapshot()["sequence"], 11)
            self.assertEqual(bridge.status_source, "memory")
            await asyncio.wait_for(bridge.wait_for_interaction(1), .2)

            bridge._local_status = bridge._parse_status(frame.format(12))
            self.assertEqual(bridge.snapshot()["sequence"], 12)
            bridge.local_bridge.read_status.return_value = frame.format(13)
            self.assertEqual(bridge.snapshot()["sequence"], 13)
            self.assertIsNone(bridge._local_status)

            bridge.local_bridge.read_status.return_value = None
            self.assertEqual(bridge.snapshot()["sequence"], 10)
            self.assertEqual(bridge.status_source, "file")

    async def test_resident_status_reads_without_a_command_lease_and_ignores_stale_file(self):
        with TemporaryDirectory() as temporary:
            bridge = runtime.Bridge(Path(temporary), Mock(poll=Mock(return_value=None)))
            frame = "schema\t1\nseq\t{}\nsession\tidle\tready\t/Game/Classes/Maps/MainMenu_P\t0\t0\n"
            (bridge.directory / "status.tsv").write_text(frame.format(10), encoding="utf-8")
            bridge.resident_status = Mock(read_status=Mock(return_value=None))

            self.assertIsNone(bridge.snapshot())
            self.assertIsNone(bridge.local_bridge)
            bridge.resident_status.read_status.return_value = frame.format(11)
            self.assertEqual(bridge.snapshot()["sequence"], 11)
            self.assertEqual(bridge.status_source, "memory")

            bridge.local_bridge = Mock(read_status=Mock(return_value=frame.format(12)))
            self.assertEqual(bridge.snapshot()["sequence"], 12)
            bridge.local_bridge = None
            bridge.resident_status.read_status.return_value = frame.format(13)
            self.assertEqual(bridge.snapshot()["sequence"], 13)
            bridge.resident_status.read_status.return_value = None
            self.assertIsNone(bridge.snapshot())

    def test_unowned_native_title_rejects_other_roles_and_private_scope(self):
        bridge = runtime.Bridge(Path("unused"), None)
        status = (f"schema\t1\nseq\t10\nsession\tidle\tready\t{runtime.MENU}\t0\t0\n"
                  "native-save-scope\t-\nnative-resident-title-status\t1\n")
        self.assertIs(bridge._parse_status(status)[runtime.NATIVE_RESIDENT_TITLE_STATUS], True)
        for invalid in (status + "native-resident-host-status\t1\n",
                        status + "native-resident-guest-status\t1\n",
                        status + "native-resident-title-status\t1\n",
                        status.replace("native-resident-title-status\t1", "native-resident-title-status\t2"),
                        status.replace("native-save-scope\t-", f"native-save-scope\t{'a' * 32}"),
                        status.replace("native-save-scope\t-\n", ""),
                        status.replace("\tidle\tready", "\tclient\tconnected")):
            self.assertIsNone(bridge._parse_status(invalid))

    def test_placed_respawn_revision_is_optional_and_only_applies_to_hosting(self):
        bridge = runtime.Bridge(Path("unused"), None)
        tag, key = native_resident_placed_pickup.RESPAWN_STATUS, native_resident_placed_pickup.RESPAWN_REVISION
        frame = f"schema\t1\nseq\t10\nsession\thost\thosting\t{OBSERVATORY}\t1\t0\n"
        self.assertEqual(bridge._parse_status(frame + f"{tag}\t45\n")[key], 45)
        self.assertNotIn(key, bridge._parse_status(frame))
        for invalid in ("0", "-1", "not-a-revision"):
            self.assertNotIn(key, bridge._parse_status(frame + f"{tag}\t{invalid}\n"))
        self.assertNotIn(key, bridge._parse_status(frame.replace("host\thosting", "client\tconnected") + f"{tag}\t45\n"))

    async def test_embedded_inputs_wake_worker_without_reading_stale_file_input(self):
        with TemporaryDirectory() as temporary:
            bridge = runtime.Bridge(Path(temporary), None)
            bridge.local_bridge = Mock()
            bridge.local_bridge.input_ready.return_value = True
            bridge.local_bridge.read_input.return_value = [
                b"interact\t8", b"interact\t10\tstock-critter:1", b"interact\t11\tstock-critter:65536",
            ]
            (bridge.directory / "input.tsv").write_bytes(b"interact\t9\n")
            await asyncio.wait_for(bridge.wait_for_interaction(1), .2)
            self.assertEqual(bridge.interactions(), [
                (uuid.uuid5(bridge.input_namespace, str(sequence)).hex, target)
                for sequence, target in ((8, None), (10, "stock-critter:1"))
            ])

    async def test_ready_native_input_yields_to_network_callbacks(self):
        bridge = runtime.Bridge(Path("unused"), None)
        bridge.local_bridge = Mock(input_ready=Mock(return_value=True))
        network_callback = asyncio.Event()
        asyncio.get_running_loop().call_soon(network_callback.set)

        await bridge.wait_for_interaction(1)

        self.assertTrue(network_callback.is_set())

    async def test_resident_menu_inputs_wake_guest_after_another_lane_reads_the_fifo(self):
        area = "/Game/Classes/Maps/Maps_OverWorld/Observitory_P"
        pawn = "Player_FP_C ClientView"
        actor = "Shop_BP_C ObservatoryMerchant"
        item = "a" * 32
        records = [
            b"interact\t1",
            f"inventory-view\t2\topen\t{area}\t{pawn}".encode(),
            f"shop-view\t3\t1\tbuy\t{area}\t{pawn}\t{actor}\t{item}\t17".encode(),
            f"inventory-view\t2\tpage\t{area}\t{pawn}\t16".encode(),
            f"inventory-view\t2\tclosed\t{area}\t{pawn}".encode(),
        ]
        with TemporaryDirectory() as temporary:
            bridge = runtime.Bridge(Path(temporary), None)
            native = bridge.local_bridge = Mock()
            bridge.status_source = "memory"
            native.status_ready.return_value = False
            native.input_ready.return_value = False
            waiting = asyncio.create_task(bridge.wait_for_interaction(5, guest=True))
            await asyncio.sleep(0)
            self.assertFalse(waiting.done())

            def read_input(_limit):
                native.input_ready.return_value = False
                return records

            native.read_input.side_effect = read_input
            native.input_ready.return_value = True
            self.assertEqual(len(bridge.interactions()), 1)
            await asyncio.wait_for(waiting, .25)
            self.assertEqual(bridge.native_inventory_view_requests(), [
                (2, "open", area, pawn), (2, "closed", area, pawn),
            ])
            self.assertEqual(bridge.native_shop_view_requests(), [(3, 1, "buy", area, pawn, actor, item, "17")])
            self.assertEqual(bridge.native_inventory_view_requests(), [])
            self.assertEqual(bridge.native_shop_view_requests(), [])
            self.assertEqual(list(bridge.directory.iterdir()), [])

    async def test_full_interaction_lane_keeps_new_press_in_the_native_queue(self):
        with TemporaryDirectory() as temporary:
            bridge = runtime.Bridge(Path(temporary), None)
            bridge.local_bridge = Mock()
            bridge.local_bridge.input_ready.return_value = True
            bridge.local_bridge.read_input.return_value = [b"interact\t65"]
            bridge._local_interaction_records.extend(
                f"interact\t{sequence}".encode() for sequence in range(1, 65)
            )
            self.assertEqual(bridge.native_crate_inputs(), [])
            bridge.local_bridge.read_input.assert_not_called()
            self.assertEqual(bridge.interactions(), [
                (uuid.uuid5(bridge.input_namespace, str(sequence)).hex, None) for sequence in range(1, 65)
            ])
            self.assertEqual(bridge.interactions(), [(uuid.uuid5(bridge.input_namespace, "65").hex, None)])
            bridge.local_bridge.read_input.assert_called_once_with(64)

    async def test_crate_ring_input_does_not_consume_a_loose_interaction(self):
        with TemporaryDirectory() as temporary:
            bridge = runtime.Bridge(Path(temporary), None)
            bridge.local_bridge = Mock()
            bridge.local_bridge.input_ready.side_effect = [True, False, False]
            crate = b"loot-crate-open\tmap\tcrate\tpawn\t7\n"
            bridge.local_bridge.read_input.return_value = [b"interact\t8", crate]
            self.assertEqual(bridge.native_crate_inputs(), [crate])
            self.assertEqual(bridge.interactions(), [(uuid.uuid5(bridge.input_namespace, "8").hex, None)])
            self.assertEqual(bridge.native_crate_inputs(), [])
            self.assertEqual(list(bridge.directory.iterdir()), [])

    async def test_death_ring_records_are_consumed_once_and_keep_other_inputs(self):
        with TemporaryDirectory() as temporary:
            bridge = runtime.Bridge(Path(temporary), None)
            bridge.local_bridge = Mock()
            bridge.local_bridge.input_ready.side_effect = [True, False, False]
            bridge.local_bridge.read_input.return_value = [
                b"downed\tguest\t21\tPlayer_FP_C guest\n", b"interact\t8",
                b"downed\tlocal\t22\tPlayer_FP_C host\n",
            ]
            self.assertEqual(bridge.interactions(), [(uuid.uuid5(bridge.input_namespace, "8").hex, None)])
            self.assertEqual(bridge.native_deaths(), [
                (slot, uuid.uuid5(bridge.input_namespace, f"death{sequence}").hex, f"Player_FP_C {slot_pawn}")
                for slot, sequence, slot_pawn in (("guest", 21, "guest"), ("local", 22, "host"))
            ])
            self.assertEqual(bridge.native_deaths(), [])
            self.assertEqual(list(bridge.directory.iterdir()), [])

    async def test_resident_stardust_drains_in_memory_and_keeps_other_inputs(self):
        with TemporaryDirectory() as temporary:
            bridge = runtime.Bridge(Path(temporary), None)
            bridge.local_bridge = Mock()
            bridge.local_bridge.input_ready.side_effect = [True, False, False, False]
            guid = "A" * 32
            suffix = f"\tCrossRoads\tPlayer_FP_C host\t{guid}\taction_use\t1\t2\t3\n".encode()
            bridge.local_bridge.read_input.return_value = [
                b"fruiting-stardust-request\t1" + suffix,
                b"interact\t8",
                b"stardust-request\t2" + suffix,
                b"stardust-request\tbroken" + suffix,
                b"stardust-request\t3" + suffix,
            ]
            self.assertEqual([r.sequence for r in bridge.native_cube_requests("stardust")], [2, 3])
            fruiting, = bridge.native_cube_requests("fruiting-stardust")
            self.assertEqual((fruiting.sequence, fruiting.guid, fruiting.location), (1, guid, (1, 2, 3)))
            self.assertEqual(bridge.native_cube_requests("stardust"), [])
            self.assertEqual(bridge.interactions(), [(uuid.uuid5(bridge.input_namespace, "8").hex, None)])
            self.assertEqual(list(bridge.directory.iterdir()), [])

    async def test_legacy_stardust_still_reads_the_file_bridge_once(self):
        with TemporaryDirectory() as temporary:
            bridge = runtime.Bridge(Path(temporary), None)
            guid = "B" * 32
            (bridge.directory / "native-stardust-events").write_text(
                f"stardust-request\t1\tCrossRoads\tPlayer_FP_C host\t{guid}\taction_use\t1\t2\t3\n")
            request, = bridge.native_cube_requests("stardust")
            self.assertEqual((request.sequence, request.guid, request.location), (1, guid, (1, 2, 3)))
            self.assertEqual(bridge.native_cube_requests("stardust"), [])

    async def test_file_command_keeps_its_reply_when_memory_publishes_a_new_frame(self):
        with TemporaryDirectory() as temporary:
            bridge = runtime.Bridge(Path(temporary), Mock(poll=Mock(return_value=None)))
            frame = "schema\t1\nseq\t{}\nack\t{}\taccepted\t{}\nsession\tclient\tconnected\tObservatory\t1\t0\n"

            def publish(path, request):
                tag = request.split("\t", 1)[0]
                path.with_name("command-reply.tsv").write_text(frame.format(40, tag, "stock action applied"))
                path.with_name("status.tsv").write_text(frame.format(41, "later-memory-ticket", ""))

            with patch.object(runtime, "write_text", side_effect=publish):
                reply = await bridge.command("stock-fixture")
            self.assertEqual((reply["sequence"], reply["ack"]["message"]), (40, "stock action applied"))
            self.assertEqual(bridge.snapshot()["sequence"], 41)

    async def test_bad_embedded_receipt_does_not_fall_back_to_replay(self):
        with TemporaryDirectory() as temporary:
            bridge = runtime.Bridge(Path(temporary), Mock(poll=Mock(return_value=None)))
            wrong_receipt = (
                "schema\t1\nseq\t42\nack\tother-request\taccepted\n"
                "session\tclient\tconnected\tObservatory\t1\t0\n"
            )
            bridge.local_bridge = Mock(command=AsyncMock(return_value=wrong_receipt),
                                       read_status=Mock(return_value=wrong_receipt))
            with self.assertRaisesRegex(RuntimeError, "did not match"):
                await bridge.command("leave", timeout=.05)
            bridge.local_bridge.command.assert_awaited_once()
            self.assertEqual(list(bridge.directory.iterdir()), [])


class GameplayStatusTests(unittest.TestCase):
    def test_guest_vitals_are_separate_from_pawn_identity_and_ignored_at_title(self):
        bridge = runtime.Bridge(Path("unused"), None)
        pawn = "Player_FP_C OwnedGuest"
        header = "schema\t1\nseq\t42\nsession\tclient\t{}\tObservatory\t1\t0\n"
        rows = f"pawn\tlocal\t{pawn}\t120\t1\t2\t3\tController\t250\n"
        rows += f"native-guest-vitals\t{pawn}\t54.2\t210.75\n"
        parsed = bridge._parse_status(header.format("connected") + rows)
        self.assertEqual(parsed["native_guest_vitals"], {pawn: {"food": 54.2, "regen": 210.75}})
        self.assertEqual(parsed["pawns"]["local"]["health"], 120)
        self.assertNotIn("native_guest_vitals", bridge._parse_status(header.format("ready") + rows))

        extended = f"native-guest-vitals\t{pawn}\t54.2\t210.75\t0\t0\t0\t3\t1.7\n"
        parsed = bridge._parse_status(header.format("connected") + extended)
        self.assertEqual(parsed["native_guest_vitals"][pawn]["sickness"], 3)
        self.assertEqual(parsed["native_guest_vitals"][pawn]["rads"], 1.7)
        overflow = extended.replace("\t3\t1.7\n", "\t2147483648\t-1\n")
        parsed = bridge._parse_status(header.format("connected") + overflow)
        self.assertNotIn("sickness", parsed["native_guest_vitals"][pawn])
        self.assertNotIn("rads", parsed["native_guest_vitals"][pawn])

    def test_explosive_drum_status_accepts_authored_alias_and_keeps_old_blast_counts(self):
        bridge = runtime.Bridge(Path("unused"), None)
        area = "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P"
        prefix = f"{area}.CrossRoads_P:PersistentLevel."
        actual, retired = prefix + "Prop_FeulDrum_C_33", prefix + "Prop_FuelDrum_C_34"
        frame = f"schema\t1\nseq\t20\nsession\thost\thosting\t{area}\t1\t1\n"
        rows = (f"native-explosive-canister\t{actual}\t1\t0\t1\t40\t100\t200\t300\n"
                f"native-explosive-canister\t{retired}\t2\t0\t1\t-\t-\t-\t-\n"
                f"native-explosive-canister\t{prefix}Prop_Wrong_C_33\t1\t0\t1\t40\t100\t200\t300\n")
        status = bridge._parse_status(frame + rows + "native-anomaly-capture\t0\t0\t0\t0\t3\t1\n")
        self.assertEqual(status["native_explosive_canisters"], {
            actual: {"phase": 1, "particles_active": False, "changed": True, "health": 40, "location": [100, 200, 300]},
            retired: {"phase": 2, "particles_active": False, "changed": True, "health": None},
        })
        self.assertEqual((status["native_canister_capture"], status["native_fuel_drum_capture"]), (3, 1))
        compact = rows.replace(f"\t{prefix}", "\t@") + (
            "native-explosive-canister\t@/OtherMap.Prop_FuelDrum_C_34\t0\t0\t1\t30\t-\t-\t-\n"
        )
        self.assertEqual(bridge._parse_status(frame + compact)["native_explosive_canisters"],
                         status["native_explosive_canisters"])
        other_map = bridge._parse_status(frame.replace(area, "Title") + compact)
        self.assertEqual(other_map["native_explosive_canisters"], {})
        legacy = bridge._parse_status(frame + "native-anomaly-capture\t0\t0\t0\t0\t3\n")
        self.assertEqual((legacy["native_canister_capture"], legacy["native_fuel_drum_capture"]), (3, 0))


    def test_projectile_explosion_cue_origin_uses_the_current_pawn(self):
        bridge = runtime.Bridge(Path("unused"), None)
        area = "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P"
        pawn = f"Player_FP_C {area}.CrossRoads_P:PersistentLevel.Player_FP_C_2"
        frame = f"schema\t1\nseq\t20\nsession\thost\thosting\t{area}\t1\t1\n"
        cue = "native-anomaly-cue\t1\tprojectilefrag\t10\t20\t30\t1\t0.8"
        legacy = cue.replace("\t1\tprojectilefrag", "\t2\tpipebomb")
        status = bridge._parse_status(f"{frame}{cue}\t{pawn}\n{legacy}\n")
        self.assertEqual(status[runtime.native_anomaly_effects.KEY], [
            [1, "projectilefrag", [10, 20, 30], 1, .8],
            [2, "pipebomb", [10, 20, 30], 1, .8],
        ])
        self.assertEqual(status[runtime.native_anomaly_effects.CUE_ORIGINS], {1: pawn})
        invalid = bridge._parse_status(f"{frame}{cue}\t{pawn.replace('CrossRoads_P', 'Depot_P')}\n{legacy}\t{pawn}\n")
        self.assertFalse(invalid.get(runtime.native_anomaly_effects.KEY))
        self.assertNotIn(runtime.native_anomaly_effects.CUE_ORIGINS, invalid)

    def test_transition_cover_and_cue_are_independent_bridge_receipts(self):
        bridge = runtime.Bridge(Path("unused"), None)
        destination = "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P"
        frame = ("schema\t1\nseq\t20\nsession\tclient\tconnected\tObservatory\t1\t1\n"
                 "native-zone-loading-support\t1\n"
                 f"native-zone-loading-cover\t{destination}\n"
                 f"native-zone-loading-cue\t{destination}\tguest\t0\n")
        status = bridge._parse_status(frame)
        self.assertTrue(status["native_zone_loading_support"])
        self.assertEqual(status["native_zone_loading_cover"], destination)
        self.assertEqual(status["native_zone_loading_cue"], {"destination": destination, "seat": "guest", "dispatched": False})

    def test_repeated_diagnostics_yield_to_gameplay_and_link_changes_publish_immediately(self):
        with TemporaryDirectory() as temporary, Control(Path(temporary)) as control:
            with patch("tools.silverfish.control.time.monotonic", side_effect=(1, 1.01, 1.02, 1.03, 1.30)):
                self.assertTrue(control.gameplay_status_due("connected", "zone-a"))
                self.assertFalse(control.gameplay_status_due("connected", "zone-a"))
                self.assertTrue(control.gameplay_status_due("reconnecting", "zone-a"))
                self.assertFalse(control.gameplay_status_due("reconnecting", "zone-a"))
                self.assertTrue(control.gameplay_status_due("reconnecting", "zone-a"))


class WorldWeatherTests(unittest.IsolatedAsyncioTestCase):
    def client(self, bridge, area, epoch, source, game=None):
        transport = SimpleNamespace(address=("127.0.0.1", 17777), connected=True)
        client = service.Client(Mock(), transport, {"character_id": "guest"}, bridge)
        client.host_session = uuid.uuid4().hex
        client.zone_epoch, client.expected_zone = epoch, area
        client.last_game = game or {"state": "connected", "map": area, "pawns": {"local": {"name": "guest pawn"}}}
        client.gameplay_seen = service.time.monotonic()
        client.gameplay = {"host_world": {"native_world_view": source}}
        return client

    async def test_native_weather_runs_before_legacy_projection_and_stops_on_visit_change(self):
        area, epoch = "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P", uuid.uuid4().hex
        bridge = runtime.Bridge(Path("unused"), None)
        bridge.local_bridge = object()
        game = {"state": "connected", "map": area, "pawns": {"local": {"name": "guest pawn"}},
                "native_resident_guest_status": True}
        client = self.client(bridge, area, epoch, {"mode": "sample"}, game)
        client.guest_inventory_bootstrap = SimpleNamespace(ready=lambda _: True)
        client.weather_lightning = SimpleNamespace(sync=AsyncMock(return_value=game))
        client.weather_sirens = SimpleNamespace(sync=AsyncMock(return_value=game))
        client.storm_ambience = SimpleNamespace(sync=AsyncMock(return_value=game))
        client.project_world_view = AsyncMock()
        with patch.object(service, "project_players", AsyncMock(side_effect=RuntimeError("legacy command unavailable"))):
            await client.project_gameplay()
        client.project_world_view.assert_awaited_once()
        client.weather_lightning.sync.assert_awaited_once()
        client.weather_sirens.sync.assert_awaited_once()
        client.storm_ambience.sync.assert_awaited_once()

        async def travel_during_projection():
            client.zone_epoch = uuid.uuid4().hex

        client.project_world_view.side_effect = travel_during_projection
        await client.project_weather(client.gameplay["host_world"])
        client.weather_lightning.sync.assert_awaited_once()
        client.weather_sirens.sync.assert_awaited_once()
        client.storm_ambience.sync.assert_awaited_once()

    async def test_resident_world_reply_does_not_hold_gameplay_updates_or_replace_newer_reads(self):
        area = "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P"
        actor, epoch = service.WORLD_VIEW_ACTORS[area], uuid.uuid4().hex
        weather = service.native_weather_view
        source = dict(map=area, actor=actor, mode="sample", sequence=13, game_seconds=1000, pitch=20, yaw=40, roll=0,
                      sun_x=0, sun_y=0, sun_z=1, sun_intensity=5, sun_visible=True)
        pawn, save = f"Player_FP_C {area}.CrossRoads_P:PersistentLevel.Player_FP_C_1", uuid.uuid4().hex
        bridge = runtime.Bridge(Path("unused"), None)
        bridge.local_bridge = object()
        initial = {"state": "connected", "map": area, "sequence": 9, "pawns": {"local": {"name": pawn}},
                   "save_scope": save, "native_resident_guest_status": True, weather.LOCAL_CAPABILITY: True}
        client = self.client(bridge, area, epoch, source, initial)
        client.guest_inventory_bootstrap = SimpleNamespace(ready=lambda _: True)
        entered, reply = asyncio.Event(), asyncio.Event()
        played = []

        async def apply(action, given_epoch, sequence, *_args, **_options):
            self.assertEqual((action, given_epoch), (weather.LOCAL_APPLY, epoch))
            reading = dict(source, mode="applied", epoch=epoch, save_unchanged=True)
            sample = client.last_game["sequence"]
            if sequence == "13":
                entered.set()
                await reply.wait()
            return {"native_world_view_local_scope": (sample, pawn), "native_world_view": reading}

        async def play(_bridge, _control, game, *_args, **_options):
            if "native_world_view" in game:
                played.append(game["native_world_view"]["sequence"])
            return game

        bridge.command = AsyncMock(side_effect=apply)
        client.weather_lightning.sync = AsyncMock(side_effect=play)
        client.resident_avatar_view.sync = AsyncMock()
        self.addAsyncCleanup(client.cancel_resident_world_view)
        await asyncio.wait_for(client.project_gameplay(), .5)
        await asyncio.wait_for(entered.wait(), .5)
        self.assertEqual(client.resident_avatar_view.sync.await_count, 1)
        first = client.resident_world_view_job[1]
        source["sequence"] = 14
        updated = {**initial, "sequence": 10, "unrelated_update": {"health": 85}}
        client.last_game = updated
        await asyncio.wait_for(client.project_gameplay(), .5)
        self.assertEqual(client.resident_avatar_view.sync.await_count, 2)
        self.assertIs(client.resident_world_view_job[1], first)
        self.assertFalse(first.done())
        bridge.command.assert_awaited_once()
        self.assertEqual(played, [])

        reply.set()
        await asyncio.wait_for(first, .5)
        self.assertIs(client.last_game, updated)
        self.assertEqual(client.world_view_cursor, (client.stock_interaction_scope(), 13))
        source["sequence"] = 15
        await client.project_gameplay()
        await asyncio.wait_for(client.resident_world_view_job[1], .5)
        await client.project_gameplay()
        self.assertEqual([entry.args[2] for entry in bridge.command.await_args_list], ["13", "15"])
        self.assertEqual(played, [15])
        self.assertEqual(client.last_game["unrelated_update"], {"health": 85})

    async def test_queued_resident_world_update_cannot_cross_a_save_binding_change(self):
        area = "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P"
        actor, epoch = service.WORLD_VIEW_ACTORS[area], uuid.uuid4().hex
        weather = service.native_weather_view
        source = dict(map=area, actor=actor, mode="sample", sequence=13, game_seconds=1000, pitch=20, yaw=40, roll=0,
                      sun_x=0, sun_y=0, sun_z=1, sun_intensity=5, sun_visible=True)
        pawn, save = f"Player_FP_C {area}.CrossRoads_P:PersistentLevel.Player_FP_C_1", uuid.uuid4().hex
        bridge = runtime.Bridge(Path("unused"), None)
        bridge.local_bridge = object()
        initial = {"state": "connected", "map": area, "sequence": 9, "pawns": {"local": {"name": pawn}},
                   "save_scope": save, "native_resident_guest_status": True, weather.LOCAL_CAPABILITY: True}
        client = self.client(bridge, area, epoch, source, initial)
        client.guest_inventory_bootstrap = SimpleNamespace(ready=lambda _: True)
        entered = asyncio.Event()

        async def apply(_action, _epoch, sequence, *_args, **_options):
            if sequence == "13":
                entered.set()
                await asyncio.Future()
            return {"native_world_view_local_scope": (9, pawn),
                    "native_world_view": dict(source, mode="applied", epoch=epoch, save_unchanged=True)}

        bridge.command = AsyncMock(side_effect=apply)
        self.addAsyncCleanup(client.cancel_resident_world_view)
        await client.poll_resident_world_view(client.stock_interaction_scope())
        old = client.resident_world_view_job[1]
        await asyncio.wait_for(entered.wait(), .5)
        source["sequence"] = 14
        client.last_game = {**initial, "save_scope": uuid.uuid4().hex}
        await client.poll_resident_world_view(client.stock_interaction_scope())
        self.assertTrue(old.cancelled())
        await asyncio.wait_for(client.resident_world_view_job[1], .5)
        self.assertEqual(client.last_game["native_world_view"]["sequence"], 14)
        self.assertEqual(bridge.command.await_count, 2)

    async def test_the_fog_density_survives_the_snapshot_and_guest_bridge(self):
        area = "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P"
        actor = service.WORLD_VIEW_ACTORS[area]
        epoch = uuid.uuid4().hex
        # SetFogDensity stores the stock 1.2 value as a float.
        weather = ("1.2000000476837", "0.7", "2", "3", "0.1")

        def frame(mode, visit, verified):
            fields = ("native-world-view", mode, area, actor, visit, "3", "9000",
                      "20", "40", "0", "0", "0", "1", "1", "5",
                      "0.3", "0.4", "0.5", "02:30", "1", "1", *weather, verified)
            return "\t".join(fields) + "\n"

        bridge = runtime.Bridge(Path("unused"), None)
        source_s = "schema\t1\nseq\t8\nsession\thost\thosting\t" + area + "\t1\t0\n"
        source = bridge._parse_status(source_s + frame("sample", "-", "0"))["native_world_view"]
        self.assertEqual(source["fog_density"], float(weather[0]))
        self.assertEqual(source["cloud_density_offset"], float(weather[-1]))

        async def reply(request, timeout):
            command_id, action, visit, sequence, destination, day, *arguments = request.decode().rstrip("\n").split("\t")
            self.assertEqual((action, visit, sequence, destination, day, timeout),
                             ("native-world-view-apply", epoch, "3", area, actor, 3))
            self.assertEqual(tuple(map(float, arguments[-5:])), tuple(map(float, weather)))
            return ("schema\t1\nseq\t9\n"
                    f"ack\t{command_id}\taccepted\tworld weather applied\n"
                    f"session\tclient\tconnected\t{area}\t0\t1\n" + frame("applied", epoch, "1"))

        bridge.local_bridge = AsyncMock()
        bridge.local_bridge.command.side_effect = reply
        client = self.client(bridge, area, epoch, source)
        await service.Client.project_world_view(client)
        applied = client.last_game["native_world_view"]
        self.assertTrue(applied["weather_verified"])
        self.assertTrue(applied["save_unchanged"])
        self.assertEqual(applied["fog_density"], source["fog_density"])

    async def test_native_atmosphere_can_project_either_component_independently(self):
        area = "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P"
        actor = service.WORLD_VIEW_ACTORS[area]
        epoch = uuid.uuid4().hex
        fog, cloud = ("0.2", "0.7"), ("2", "3", "0.1")

        def view(mode, *weather):
            return runtime._parse_world_view(["native-world-view", mode, area, actor, epoch, "3", "9000",
                                              "20", "40", "0", "0", "0", "1", "1", "5",
                                              "0.3", "0.4", "0.5", "02:30", "1", "1", *weather, "1"], "connected")

        for sample in ((*fog, "-", "-", "-"), ("-", "-", *cloud)):
            with self.subTest(sample=sample):
                source = view("sample", *sample)
                projected = view("applied", *sample)
                bridge = SimpleNamespace(command=AsyncMock(return_value={"native_world_view": projected}))
                client = self.client(bridge, area, epoch, source)
                client.last_game[service.native_weather_view.LOCAL_CAPABILITY] = True
                await service.Client.project_world_view(client)
                args = bridge.command.await_args.args
                self.assertEqual(args[0], service.native_weather_view.LOCAL_APPLY)
                self.assertEqual(args[-5:], tuple(value if value == "-" else str(float(value)) for value in sample))
                self.assertEqual(client.last_game["native_world_view"], projected)

                bridge.command.return_value = {"native_world_view": view("applied", "-", "-", "-", "-", "-")}
                client = self.client(bridge, area, epoch, source)
                client.last_game[service.native_weather_view.LOCAL_CAPABILITY] = True
                with self.assertRaisesRegex(RuntimeError, "did not verify"):
                    await service.Client.project_world_view(client)

        for invalid in ((fog[0], "-", "-", "-", "-"), ("-", "-", *cloud[:2], "-")):
            bridge = SimpleNamespace(command=AsyncMock())
            client = self.client(bridge, area, epoch, view("sample", *invalid))
            client.last_game[service.native_weather_view.LOCAL_CAPABILITY] = True
            await service.Client.project_world_view(client)
            bridge.command.assert_not_awaited()


    async def test_wet_rain_keeps_raw_verification_distinct_from_the_local_nullrhi_skip(self):
        area = "/Game/Classes/Maps/Maps_OverWorld/RuinFeilds_P"
        actor = service.WORLD_VIEW_ACTORS[area]
        epoch = uuid.uuid4().hex

        def status(role, state, mode, marker, intensity):
            phase_epoch = epoch if mode == "applied" else "-"
            fields = ("native-world-view", mode, area, actor, phase_epoch, "3", "27000",
                      "20", "40", "0", "0", "0", "1", "1", "5",
                      "0.3", "0.4", "0.5", "07:30", "1", "1",
                      "0.2", "0.7", "2", "3", "0.1", "1", intensity, "0", "0", "1", marker)
            return (f"schema\t1\nseq\t8\nsession\t{role}\t{state}\t{area}\t1\t1\n"
                    + "\t".join(fields) + "\n")

        bridge = runtime.Bridge(Path("unused"), None)
        source = bridge._parse_status(status("host", "hosting", "sample", "nullrhi", "0.55"))["native_world_view"]
        self.assertNotIn("rain_skipped_nullrhi", source)
        self.assertEqual(source["rain_intensity"], .55)
        for marker, wet, accepted in (("1", True, True), ("nullrhi", True, True), ("0", True, False),
                                      ("nullrhi", False, False), ("unexpected", True, False), ("1", False, True)):
            with self.subTest(marker=marker, wet=wet):
                intensity = .55 if wet else 0
                reply = bridge._parse_status(status("client", "connected", "applied", marker, str(intensity)))
                proof = reply["native_world_view"]
                self.assertEqual(proof["rain_verified"], marker == "1")
                self.assertEqual(proof.get("rain_skipped_nullrhi", False), wet and marker == "nullrhi")
                client = self.client(SimpleNamespace(command=AsyncMock(return_value=reply)), area, epoch,
                                     {**source, "rain_intensity": intensity})
                if accepted:
                    await service.Client.project_world_view(client)
                    applied = client.last_game["native_world_view"]
                    self.assertTrue(applied["weather_verified"])
                    self.assertTrue(applied["save_unchanged"])
                    self.assertEqual(applied["rain_intensity"], intensity)
                else:
                    with self.assertRaisesRegex(RuntimeError, "did not verify"):
                        await service.Client.project_world_view(client)

    async def test_resident_world_view_merges_exact_readback_without_replacing_status(self):
        area = "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P"
        actor = service.WORLD_VIEW_ACTORS[area]
        epoch = uuid.uuid4().hex
        pawn = f"Player_FP_C {area}.CrossRoads_P:PersistentLevel.Player_FP_C_1"
        world_view = (f"native-world-view\tapplied\t{area}\t{actor}\t{epoch}\t17\t27000\t20\t40\t0\t0\t0\t1\t1\t5\t"
                      "0.3\t0.4\t0.5\t07:30\t1\t1\t1.2\t0.7\t2\t3\t0.1\t1\t0.55\t0\t0\t1\t1\n")

        def full(sequence, *, readback="", who=pawn, ack="older"):
            return (f"schema\t1\nseq\t{sequence}\nack\t{ack}\taccepted\tfull\n"
                    f"session\tclient\tconnected\t{area}\t0\t1\npawn\tlocal\t{who}\t10\t1\t2\t3\tPC\n"
                    f"native-world-view-apply-local\t1\n{readback}")

        async def reply(request, timeout):
            nonce, action, visit, sequence, dest, target, *_ = request.decode().rstrip("\n").split("\t")
            self.assertEqual((action, visit, sequence, dest, target, timeout),
                             ("native-world-view-apply-local", epoch, "17", area, actor, 3))
            return f"native-world-view-reply\t1\t9\t{pawn}\nack\t{nonce}\taccepted\tapplied\n{world_view}"

        bridge = runtime.Bridge(Path("unused"), None)
        bridge.local_bridge = Mock(command=AsyncMock(side_effect=reply))
        bridge.local_bridge.read_status.return_value = full(9)
        initial = bridge.snapshot()
        source = dict(runtime._parse_world_view(world_view.rstrip("\n").split("\t"), "hosting"), mode="sample")
        client = self.client(bridge, area, epoch, source, initial)
        await service.Client.project_world_view(client)
        proof = client.last_game["native_world_view"]
        self.assertTrue(proof["weather_verified"] and proof["rain_verified"] and proof["save_unchanged"])
        self.assertEqual(client.last_game["ack"], initial["ack"])
        self.assertEqual(client.last_game["pawns"], initial["pawns"])
        self.assertNotIn("native_world_view", initial)
        self.assertEqual(bridge.snapshot(), client.last_game)
        await service.Client.project_world_view(client)
        bridge.local_bridge.command.assert_awaited_once()

        # The Lua lease can expire while the host's last sample is still on the wire.
        bridge.local_bridge.read_status.return_value = full(10)
        client.last_game = bridge.snapshot()
        self.assertNotIn("native_world_view", client.last_game)
        await client.project_world_view()
        bridge.local_bridge.command.assert_awaited_once()

        # A full successor or a different local pawn must supersede the transient receipt.
        bridge.local_bridge.read_status.return_value = full(10, readback=world_view)
        self.assertEqual(bridge.snapshot()["native_world_view"], proof)
        self.assertIsNone(bridge._local_world_view)
        bridge.remember_local_world_view(initial, {"native_world_view": proof, "native_world_view_local_scope": (9, pawn)})
        bridge.local_bridge.read_status.return_value = full(9, who=pawn + "_replacement")
        self.assertNotIn("native_world_view", bridge.snapshot())
        with self.assertRaisesRegex(RuntimeError, "current guest"):
            bridge.remember_local_world_view(initial, {"native_world_view": proof, "native_world_view_local_scope": (9, "other")})

        # The same opt-in command accepts the full reply when ordinary publication is due.
        async def full_reply(request, timeout):
            nonce = request.decode().split("\t", 1)[0]
            return full(11, readback=world_view, ack=nonce)

        client = self.client(bridge, area, epoch, source, initial)
        bridge.local_bridge.command.side_effect = full_reply
        await service.Client.project_world_view(client)
        self.assertEqual(client.last_game["sequence"], 11)
        self.assertEqual(client.last_game["native_world_view"], proof)

        for replacement, error in (("nonce", "match the request"), ("wrong epoch", "verify the requested frame"),
                                   ("refused", "weather restored"), ("bad rain", "did not verify")):
            with self.subTest(replacement=replacement):
                async def altered(request, timeout):
                    message = await reply(request, timeout)
                    if replacement == "nonce":
                        return message.replace("ack\t", "ack\twrong-")
                    if replacement == "wrong epoch":
                        return message.replace(epoch, uuid.uuid4().hex)
                    if replacement == "refused":
                        return "\n".join(message.splitlines()[:2]).replace("accepted\tapplied", "error\tweather restored") + "\n"
                    return message.removesuffix("1\n") + "0\n"

                client = self.client(bridge, area, epoch, source, initial)
                bridge.local_bridge.command.side_effect = altered
                with self.assertRaisesRegex(RuntimeError, error):
                    await service.Client.project_world_view(client)
                self.assertIsNone(bridge._local_world_view)

    async def test_busy_local_lane_skips_replaceable_weather_before_ordered_pickups(self):
        area = "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P"
        actor = service.WORLD_VIEW_ACTORS[area]
        epoch = uuid.uuid4().hex
        pawn = f"Player_FP_C {area}.CrossRoads_P:PersistentLevel.Player_FP_C_1"
        source = dict(map=area, actor=actor, mode="sample", sequence=13, game_seconds=1000, pitch=20, yaw=40, roll=0,
                      sun_x=0, sun_y=0, sun_z=1, sun_intensity=5, sun_visible=True)
        bridge = runtime.Bridge(Path("unused"), None)
        library = Mock()
        bridge.local_bridge = LocalBridge(library)
        initial = {"state": "connected", "map": area, "sequence": 9, "pawns": {"local": {"name": pawn}},
                   service.native_weather_view.LOCAL_CAPABILITY: True}
        client = self.client(bridge, area, epoch, source, initial)
        submitted = []
        replies = {}
        claim_in_flight, claim_reply = asyncio.Event(), asyncio.Event()
        hold_ticket = 2
        first_visit = epoch
        identity = uuid.uuid4().hex

        def submit(payload, _length):
            nonce, action, visit, *arguments = payload.decode().rstrip("\n").split("\t")
            submitted.append((action, visit, arguments[0]))
            ticket = len(submitted)
            if action == native_world_loot.PRESENT_CLAIM:
                reply = f"pickup-presentation-ack\t{nonce}\taccepted\tpresented\n"
            else:
                sequence = arguments[0]
                reply = (f"native-world-view-reply\t1\t9\t{pawn}\nack\t{nonce}\taccepted\tapplied\n"
                         f"native-world-view\tapplied\t{area}\t{actor}\t{epoch}\t{sequence}\t1000\t20\t40\t0\t0\t0\t1\t1\t5\t"
                         "0.3\t0.4\t0.5\t00:16\t1\t1\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t0\n")
            replies[ticket] = reply.encode()
            return ticket

        async def wait(_function, ticket, _delay):
            if ticket == hold_ticket:
                claim_in_flight.set()
                await claim_reply.wait()
            return len(replies[ticket])

        def copy(ticket, buffer, size):
            ctypes.memmove(buffer, replies[ticket], size)
            return True

        library.SilverfishBridgeSubmitV1.side_effect = submit
        library.SilverfishBridgeCopyV1.side_effect = copy
        with patch("tools.silverfish.local_bridge.asyncio.to_thread", side_effect=wait):
            await client.project_world_view()
            self.assertEqual(client.world_view_cursor, (client.stock_interaction_scope(), 13))
            async with asyncio.TaskGroup() as tasks:
                tasks.create_task(bridge.command(native_world_loot.PRESENT_CLAIM, epoch, identity))
                try:
                    await asyncio.wait_for(claim_in_flight.wait(), 1)
                    source["sequence"] = 14
                    await asyncio.wait_for(client.project_world_view(), 1)
                    self.assertEqual(len(submitted), 2)
                    self.assertEqual(client.world_view_cursor, (client.stock_interaction_scope(), 13))
                    source["sequence"] = 15
                    tasks.create_task(bridge.command(native_world_loot.PRESENT_CLAIM, epoch, identity))
                    await asyncio.sleep(0)
                finally:
                    claim_reply.set()
            await client.project_world_view()
            self.assertEqual(client.world_view_cursor, (client.stock_interaction_scope(), 15))

            for new_visit in (False, True):
                if new_visit:
                    epoch = uuid.uuid4().hex
                    client.zone_epoch = epoch
                    client._complete_game_link(initial)
                    source["sequence"] = 1
                else:
                    client.world_view_projected_at -= 2
                    source["sequence"] = 16
                hold_ticket = len(submitted) + 1
                claim_in_flight.clear()
                claim_reply.clear()
                async with asyncio.TaskGroup() as tasks:
                    tasks.create_task(bridge.command(native_world_loot.PRESENT_CLAIM, epoch, identity))
                    try:
                        await asyncio.wait_for(claim_in_flight.wait(), 1)
                        renewal = tasks.create_task(client.project_world_view())
                        await asyncio.sleep(0)
                        self.assertFalse(renewal.done())
                    finally:
                        claim_reply.set()
                self.assertEqual(client.world_view_cursor, (client.stock_interaction_scope(), source["sequence"]))
        local_view = service.native_weather_view.LOCAL_APPLY
        claim = native_world_loot.PRESENT_CLAIM, first_visit, identity
        self.assertEqual(submitted, [(local_view, first_visit, "13"), claim, claim, (local_view, first_visit, "15"),
                                     claim, (local_view, first_visit, "16"),
                                     (native_world_loot.PRESENT_CLAIM, epoch, identity), (local_view, epoch, "1")])

    async def test_mounted_weather_waits_for_the_visible_local_day_controller(self):
        stock = "DayCycle_SunControler_BP_C /WeatherMod/Maps/RidgeWeather.Weather:PersistentLevel.DayCycle_0"
        derived = "Alpine-Weather_C /Weather-Mod/Maps/Ridge-Weather.Weather-Layer:PersistentLevel.Day-Cycle_0"
        for area, actor in (
            ("/WeatherMod/Maps/Ridge", stock),
            ("/Weather-Mod/Maps/Alpine-Ridge", derived),
            ("/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P", derived),
        ):
            with self.subTest(area=area, actor=actor):
                await self.check_discovered_weather(area, actor)

    async def check_discovered_weather(self, area, actor):
        epoch = uuid.uuid4().hex
        source = dict(map=area, actor=actor, mode="sample", sequence=14, game_seconds=1000, pitch=20, yaw=40, roll=0,
                      sun_x=0, sun_y=0, sun_z=1, sun_intensity=5, sun_visible=True)
        weather = service.native_weather_view
        command = AsyncMock(side_effect=RuntimeError(weather.DAY_UNAVAILABLE))
        client = self.client(SimpleNamespace(command=command), area, epoch, source)
        await client.project_world_view()
        command.assert_not_awaited()

        client.last_game[weather.LOCAL_CAPABILITY] = True
        kind, path = actor.split(" ", 1)
        for malformed in (actor + ".Extra", f"{kind.removesuffix('_C')} {path}",
                          f"{kind} {path.replace('/Maps/', '/../Maps/')}"):
            source["actor"] = malformed
            await client.project_world_view()
        command.assert_not_awaited()

        source["actor"] = actor
        await client.project_world_view()
        await client.project_world_view()
        command.assert_awaited_once()
        self.assertEqual(command.await_args.args[:5], (weather.LOCAL_APPLY, epoch, "14", area, actor))
        self.assertNotIn("native_world_view", client.last_game)

        source["sequence"] = 15
        proof = dict(source, mode="applied", epoch=epoch, save_unchanged=True)
        command.side_effect = None
        command.return_value = {**client.last_game, "native_world_view": proof}
        await client.project_world_view()
        self.assertEqual(client.last_game["native_world_view"], proof)
        self.assertEqual(command.await_count, 2)
        if authored := service.WORLD_VIEW_ACTORS.get(area):
            source.update(actor=authored, sequence=16)
            command.side_effect = RuntimeError(weather.COMPONENTS_UNAVAILABLE)
            await client.project_world_view()
            await client.project_world_view()
            self.assertEqual(command.await_count, 3)
            self.assertEqual(command.await_args.args[:5], (weather.LOCAL_APPLY, epoch, "16", area, authored))

    async def test_repeated_world_sample_after_missing_reply_allows_the_next_sample_and_a_new_binding(self):
        area = "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P"
        actor = service.WORLD_VIEW_ACTORS[area]
        epoch = uuid.uuid4().hex
        source = dict(map=area, actor=actor, mode="sample", sequence=14, game_seconds=1000, pitch=20, yaw=40, roll=0,
                      sun_x=0, sun_y=0, sun_z=1, sun_intensity=5, sun_visible=True)
        command = AsyncMock(side_effect=RuntimeError(service.native_weather_view.ALREADY_OBSERVED))
        client = self.client(SimpleNamespace(command=command), area, epoch, source)
        await client.project_world_view()
        await client.project_world_view()
        command.assert_awaited_once()
        self.assertNotIn("native_world_view", client.last_game)

        source["sequence"] = 15
        proof = dict(source, mode="applied", epoch=epoch, save_unchanged=True)
        command.side_effect = None
        command.return_value = {**client.last_game, "native_world_view": proof}
        await client.project_world_view()
        self.assertEqual(client.last_game["native_world_view"], proof)

        client._complete_game_link({key: value for key, value in client.last_game.items() if key != "native_world_view"})
        await client.project_world_view()
        self.assertEqual(command.await_count, 3)


class SharedStockStageTests(unittest.TestCase):
    def test_stage_links_verified_stock_data_from_a_private_cache(self):
        with TemporaryDirectory(dir=Path.cwd()) as temporary:
            root = Path(temporary).resolve()
            source, loader, cache = (root / name for name in ("source", "loader", "cache"))
            radio = Path("SilverFish/Content/Music/Radio/sample.wav")
            metadata_paths = (runtime.SHIPPING, Path("SilverFish.exe"), radio)
            for relative in (*metadata_paths, *(runtime.PAKS / name for name in runtime.STOCK_PACKAGES)):
                path = source / relative
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(relative.as_posix().encode())
            (source / runtime.MANIFEST).write_text("\n".join(path.as_posix() for path in metadata_paths), encoding="utf-8")
            for relative in ("dwmapi.dll", "ue4ss/UE4SS.dll", "ue4ss/UE4SS-settings.ini"):
                path = loader / relative
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text("ConsoleEnabled = 1\n", encoding="utf-8")
            for relative, stock in ((Path(runtime.STOCK_ARCHIVE.name), runtime.STOCK_ARCHIVE), (radio, radio)):
                path = cache / relative
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes((source / stock).read_bytes())

            work = root / "linked"
            runtime.prepare_game(work, source, loader, None, stock_cache=cache)
            stage = work / "stage"
            self.assertTrue((stage / runtime.STOCK_ARCHIVE).samefile(cache / runtime.STOCK_ARCHIVE.name))
            self.assertTrue((stage / radio).samefile(cache / radio))
            self.assertFalse((stage / runtime.STOCK_ARCHIVE).samefile(source / runtime.STOCK_ARCHIVE))
            self.assertFalse((stage / runtime.SHIPPING).samefile(source / runtime.SHIPPING))
            self.assertIn("ConsoleEnabled = 0", (stage / runtime.SHIPPING.parent /
                                                 "ue4ss/UE4SS-settings.ini").read_text(encoding="utf-8"))

            bad_cache = root / "mismatched"
            bad_cache.mkdir()
            (bad_cache / runtime.STOCK_ARCHIVE.name).write_bytes(b"not the installed archive")
            with self.assertRaisesRegex(ValueError, "differs from the selected game build"):
                runtime.prepare_game(root / "rejected", source, loader, None, stock_cache=bad_cache)
            self.assertFalse((root / "rejected/stage").exists())


class StageBackendTests(unittest.TestCase):
    def setUp(self):
        temporary = TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.work = Path(temporary.name)
        self.stage = self.work / "stage"
        game = self.stage / runtime.SHIPPING
        game.parent.mkdir(parents=True)
        game.write_bytes(b"game fixture")
        self.binaries = game.parent
        self.scripts = self.binaries / runtime.MOD_SCRIPTS
        self.scripts.mkdir(parents=True)
        (self.scripts / "main.lua").write_bytes(b"return nil\n")
        self.manifest = self.stage / "silverfish-coop-stage.json"
        self.metadata = {"schema": 1, "game_build": "a" * 64}
        runtime.write_json(self.manifest, self.metadata)

    def install_cpp_fixture(self):
        hashes = {}
        for key, relative in (("runtime", runtime.CPP_RUNTIME_DLL), ("addon", runtime.CPP_ADDON_DLL)):
            path = self.binaries / relative
            path.parent.mkdir(parents=True, exist_ok=True)
            payload = key.encode("ascii")
            path.write_bytes(payload)
            hashes[key] = hashlib.sha256(payload).hexdigest()
        self.metadata["cpp_death_lab"] = hashes
        runtime.write_json(self.manifest, self.metadata)

    def test_stock_and_cooked_stage_have_distinct_fingerprints(self):
        stock = runtime.staged_build(self.work)
        self.assertRegex(stock, r"^[0-9a-f]{64}$")
        self.assertNotEqual(stock, self.metadata["game_build"])
        self.assertIsNone(runtime.native_death_backend(self.work))
        with patch.object(runtime, "has_native_death_patch", return_value=True):
            self.assertEqual(runtime.native_death_backend(self.work), "overlay")
            self.assertNotEqual(runtime.staged_build(self.work), stock)

    def test_lua_change_makes_old_invitation_incompatible(self):
        script = self.scripts / "commands.lua"
        script.write_bytes(b"return {}\n")
        build = runtime.staged_build(self.work)
        invite = self.work / "invite.json"
        runtime.write_json(invite, {"schema": 1, "game_build": build, "protocol_version": service.PROTOCOL,
                                   "host": "127.0.0.1", "port": 7777, "guest_id": "guest", "character_id": "scout",
                                   "certificate": "fixture", "credential": "fixture"})
        script.write_bytes(b"return {}\r\n")
        self.assertEqual(service.load_invite(invite, runtime.staged_build(self.work))["game_build"], build)

        script.write_bytes(b"return {'another command'}\n")
        with self.assertRaisesRegex(ValueError, "game/mod build are incompatible"):
            service.load_invite(invite, runtime.staged_build(self.work))

        script.unlink()
        self.assertNotEqual(runtime.staged_build(self.work), build)

    def test_portable_manifest_overrides_an_older_root_manifest(self):
        expected = runtime.staged_build(self.work)
        portable = self.stage / runtime.PORTABLE_STAGE_MANIFEST
        runtime.write_json(portable, self.metadata)
        runtime.write_json(self.manifest, {"schema": 1, "game_build": "b" * 64})
        self.assertEqual(runtime.stage_manifest(self.stage), portable)
        self.assertEqual(runtime.staged_build(self.work), expected)
        portable.unlink()
        self.assertEqual(runtime.stage_manifest(self.stage), self.manifest)
        self.assertNotEqual(runtime.staged_build(self.work), expected)

    def test_portable_update_fingerprints_only_its_current_lua_files(self):
        expected = runtime.staged_build(self.work)
        main = self.scripts / "main.lua"
        self.metadata["lua_files"] = {"main.lua": hashlib.sha256(main.read_bytes()).hexdigest()}
        runtime.write_json(self.manifest, self.metadata)
        (self.scripts / "old_release.lua").write_bytes(b"return {'no longer shipped'}\n")
        with runtime.installed_content(self.work, self.stage):
            runtime.verify_installed_lua(self.work)
            self.assertTrue(runtime.staged_script(self.work, "main.lua"))
            self.assertFalse(runtime.staged_script(self.work, "old_release.lua"))
            self.assertEqual(runtime.staged_build(self.work), expected)

            main.write_bytes(b"return nil\r\n")
            self.assertEqual(runtime.staged_build(self.work), expected)
            main.write_bytes(b"return {}\n")
            with self.assertRaisesRegex(ValueError, "differs from the release"):
                runtime.verify_installed_lua(self.work)
            main.unlink()
            with self.assertRaisesRegex(ValueError, "Missing installed co-op script"):
                runtime.verify_installed_lua(self.work)

    def test_portable_lua_inventory_refuses_redirected_file_names(self):
        self.metadata["lua_files"] = {"main.lua": "a" * 64, "../outside.lua": "a" * 64}
        runtime.write_json(self.manifest, self.metadata)
        with self.assertRaisesRegex(ValueError, "file list is invalid"):
            runtime.verify_installed_lua(self.work)

    def test_launcher_code_changes_the_peer_fingerprint(self):
        launcher = self.work / "tools/silverfish/service.py"
        launcher.parent.mkdir(parents=True)
        launcher.write_bytes(b"PROTOCOL = 1\n")
        with patch.object(runtime, "REPO", self.work):
            baseline = runtime.staged_build(self.work)
            launcher.write_bytes(b"PROTOCOL = 2\n")
            self.assertNotEqual(runtime.staged_build(self.work), baseline)

    def test_cpp_stage_is_distinct_and_rejects_changed_binaries(self):
        stock = runtime.staged_build(self.work)
        self.install_cpp_fixture()
        self.assertEqual(runtime.native_death_backend(self.work), "cpp")
        self.assertNotEqual(runtime.staged_build(self.work), stock)
        (self.binaries / runtime.CPP_ADDON_DLL).write_bytes(b"changed add-on")
        with self.assertRaisesRegex(ValueError, "add-on|addon"):
            runtime.staged_build(self.work)

    def test_cpp_stage_rejects_mixed_overlay_or_missing_manifest(self):
        self.install_cpp_fixture()
        with patch.object(runtime, "has_native_death_patch", return_value=True):
            with self.assertRaisesRegex(ValueError, "separate stage"):
                runtime.native_death_backend(self.work)
        self.metadata.pop("cpp_death_lab")
        runtime.write_json(self.manifest, self.metadata)
        with self.assertRaisesRegex(ValueError, "missing its stage manifest"):
            runtime.native_death_backend(self.work)

    @unittest.skipUnless(os.name == "nt", "Uses the Windows game launcher")
    def test_only_headless_launches_use_unreals_offscreen_application(self):
        paths = self.work, self.work / "profile", self.work / "bridge"
        with patch.dict(os.environ), patch("tools.silverfish.win_job.GameProcess") as game:
            os.environ.pop("SILVERFISH_COOP_RENDER_CAPTURE", None)
            for port in (17432, None):
                runtime.launch(*paths, headless=True, port=port)
                command = game.call_args.args[0]
                self.assertIn("-RenderOffScreen", command)
                self.assertIn("-nullrhi", command)

            runtime.launch(*paths, headless=False)
            self.assertNotIn("-RenderOffScreen", game.call_args.args[0])

    @unittest.skipUnless(os.name == "nt", "Uses the Windows game launcher")
    def test_headless_capture_enables_gpu_only_for_the_selected_peer(self):
        paths = self.work, self.work / "profile", self.work / "bridge"
        flag = "SILVERFISH_COOP_RENDER_CAPTURE"
        fixture = "SILVERFISH_COOP_FIXTURE_CAPTURE"
        with patch.dict(os.environ, {fixture: "inherited"}), patch("tools.silverfish.win_job.GameProcess") as game:
            for capture in ("host", "guest", "unknown"):
                os.environ[flag] = capture
                for role, port in (("host", 17432), ("guest", None)):
                    with self.subTest(capture=capture, role=role):
                        runtime.launch(*paths, headless=True, port=port)
                        command = game.call_args.args[0]
                        self.assertEqual("-nullrhi" in command, capture != role)
                        self.assertIn("-RenderOffScreen", command)
                        self.assertIn("DefaultViewportMouseCaptureMode=NoCapture", command)
                        self.assertIn("DefaultViewportMouseLockMode=DoNotLock", command)
                        self.assertNotIn(flag, game.call_args.kwargs["env"])
                        self.assertEqual(game.call_args.kwargs["env"].get(fixture), "1" if capture == role else None)
                        startup = game.call_args.kwargs["startupinfo"]
                        self.assertTrue(startup.dwFlags & runtime.subprocess.STARTF_USESHOWWINDOW)
                        self.assertEqual(startup.wShowWindow, runtime.subprocess.SW_HIDE)

    @unittest.skipUnless(os.name == "nt", "Uses the Windows game launcher")
    def test_title_and_foreground_do_not_use_the_guest_capture_setting(self):
        paths = self.work, self.work / "profile", self.work / "bridge"
        fixture = "SILVERFISH_COOP_FIXTURE_CAPTURE"
        with (patch.dict(os.environ, {"SILVERFISH_COOP_RENDER_CAPTURE": "guest", fixture: "1"}),
              patch("tools.silverfish.win_job.GameProcess") as game):
            runtime.launch(*paths, headless=True, title_fixture=True)
            self.assertIn("-nullrhi", game.call_args.args[0])
            self.assertNotIn(fixture, game.call_args.kwargs["env"])
            runtime.launch(*paths, headless=False)
            self.assertNotIn("-RenderOffScreen", game.call_args.args[0])
            self.assertNotIn(fixture, game.call_args.kwargs["env"])

    @unittest.skipUnless(os.name == "nt", "Uses the Windows game launcher")
    def test_reload_fixture_requires_headless_client_with_reload_input(self):
        self.install_cpp_fixture()
        fixture_flag = "SILVERFISH_COOP_NATIVE_GUEST_RELOAD_FIXTURES"
        input_flag = "SILVERFISH_COOP_NATIVE_GUEST_RELOAD_INPUT"
        paths = self.work, self.work / "profile", self.work / "bridge"
        with patch.dict(os.environ), patch("tools.silverfish.win_job.GameProcess") as game:
            os.environ.pop(fixture_flag, None)
            runtime.launch(*paths, headless=True, native_zones=True, guest_reload_input=True)
            self.assertEqual(game.call_args.kwargs["env"][fixture_flag], "1")
            self.assertEqual(game.call_args.kwargs["env"][input_flag], "1")

            os.environ[fixture_flag] = "1"
            runtime.launch(*paths, headless=False, native_zones=True, guest_reload_input=True)
            self.assertNotIn(fixture_flag, game.call_args.kwargs["env"])
            self.assertEqual(game.call_args.kwargs["env"][input_flag], "1")

            runtime.launch(*paths, headless=True, native_zones=True)
            self.assertNotIn(fixture_flag, game.call_args.kwargs["env"])

    @unittest.skipUnless(os.name == "nt", "Uses the Windows game launcher")
    def test_cqc_enemy_loot_is_explicit_and_independent_from_fixtures(self):
        self.install_cpp_fixture()
        flag = "SILVERFISH_COOP_NATIVE_CQC_LOOT"
        paths = self.work, self.work / "profile", self.work / "bridge"
        host = dict(headless=False, port=17432, native_events=True, native_guest=True, native_zones=True, native_loot_input=True)
        with patch.dict(os.environ, {flag: "1"}), patch("tools.silverfish.win_job.GameProcess") as game:
            runtime.launch(*paths, **host)
            self.assertNotIn(flag, game.call_args.kwargs["env"])
            runtime.launch(*paths, native_dead_bridge_enemy_loot=True, **host)
            self.assertEqual(game.call_args.kwargs["env"][flag], "1")
            self.assertNotIn("SILVERFISH_COOP_NATIVE_FIXTURES", game.call_args.kwargs["env"])
            with self.assertRaisesRegex(ValueError, "native campaign host"):
                runtime.launch(*paths, headless=True, native_zones=True, native_dead_bridge_enemy_loot=True)

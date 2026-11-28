import asyncio
from pathlib import Path
import time
from types import SimpleNamespace
import unittest
from unittest.mock import AsyncMock, Mock
import uuid

from tools.silverfish import native_inventory_layout as layout, runtime, service


AREA = "/Game/Classes/Maps/Maps_OverWorld/Observitory_P"
PAWN = f"Player_FP_C {AREA}.Observitory_P:PersistentLevel.Player_FP_C_2"
OWNER = "aaaaaaaa-aaaa-4aaa-aaaa-aaaaaaaaaaaa"
SESSION, VISIT, SAVE = "1" * 32, "2" * 32, OWNER.replace("-", "")
FIRST, SECOND = "A" * 32, "B" * 32
DELTA = f"0:{FIRST}:-,1:-:{FIRST},8:-:{SECOND}"
MOVE_BACK = f"0:-:{FIRST},1:{FIRST}:-"
SCOPE = SESSION, VISIT, SAVE, AREA, PAWN
NAMESPACE = uuid.UUID("bbbbbbbb-bbbb-4bbb-bbbb-bbbbbbbbbbbb")


def record(sequence, delta=DELTA, scope=SCOPE):
    return ("\t".join((layout.ACTION, *scope, str(sequence), delta))).encode("ascii")


def receipt(edit, *, status="applied"):
    return {layout.RESULT: {"session": SESSION, "visit": VISIT, "map": AREA, "character": OWNER,
                            "sequence": edit.sequence, "delta": edit.delta, "operation_id": edit.operation(NAMESPACE),
                            "status": status}}


class NativeInventoryLayoutTests(unittest.IsolatedAsyncioTestCase):
    def test_valid_deltas_and_exact_input_scopes(self):
        self.assertEqual(layout.parse_input(record(11)), layout.LayoutInput(SCOPE, 11, DELTA))
        invalid = ("", f"0:{FIRST}:{FIRST}", f"00:-:{FIRST}", f"0:{FIRST.lower()}:-",
                   f"8:{FIRST}:-,3:-:{FIRST}", f"0:-:{FIRST},1:-:{FIRST}", f"9:{'0' * 32}:-",
                   f"0:-:{FIRST},", f"0:{FIRST}:-,0:-:{SECOND}", f"0:{FIRST}:-\n0:-:{SECOND}")
        for delta in invalid:
            with self.subTest(delta=delta):
                self.assertIsNone(layout.parse_input(record(11, delta)))
        for malformed in (record(0), record(2**53), record("0001"), record(11, scope=(*SCOPE[:4], "stale pawn"))):
            self.assertIsNone(layout.parse_input(malformed))
        self.assertIsNone(layout.parse_input(b"\x80"))

    def test_memory_input_router_keeps_slot_edits_separate_from_crate_interact(self):
        bridge = runtime.Bridge(Path("."), None)
        crate = b"loot-crate-open\texact crate"
        bridge.local_bridge = SimpleNamespace(
            input_ready=Mock(side_effect=(True, False)),
            read_input=Mock(return_value=(crate, record(11))),
        )
        self.assertEqual(bridge.native_crate_inputs(), [crate])
        self.assertTrue(bridge.resident_inventory_layout_pending())
        self.assertEqual(bridge.resident_inventory_layouts(), [layout.LayoutInput(SCOPE, 11, DELTA)])
        self.assertFalse(bridge.resident_inventory_layout_pending())

    async def test_host_dispatch_authenticates_deduplicates_and_retains_without_a_checkpoint(self):
        host = SimpleNamespace(
            resident_native_host=True, stopping=False, native_checkpoint_unsafe=False, transitioning=False,
            native_requests=asyncio.Queue(), native_request_ready=asyncio.Event(),
            guest_inventory_layouts=layout.HostLayouts(),
            control=SimpleNamespace(generation=SESSION, event=Mock()),
            native_recipients=lambda: {OWNER: {"connected": True, "pawn": PAWN}},
            authenticated_guest=lambda key: ("guest", OWNER) if key == "peer" else None,
            guest_leave_pending=lambda peer: False, guest_lease_ids=lambda: {OWNER: "lease"},
            zone_epoch=VISIT, party={"wipe": None}, last_seen=time.monotonic(), pending_guest_saves={},
            last_game={"mode": "host", "state": "hosting", "map": AREA, "native_guest_save_retention": True},
            pickup_audio=SimpleNamespace(frame=Mock(return_value=None)), checkpoint_native=AsyncMock(),
        )
        host.enqueue_native_request = lambda *args: service.Host.enqueue_native_request(host, *args)
        def queue_save(character, pawn, *, game):
            self.assertIs(game, host.last_game)
            host.pending_guest_saves[character] = pawn, {}
        host.queue_guest_save = Mock(side_effect=queue_save)
        edit = layout.LayoutInput(SCOPE, 11, DELTA)
        commands = []

        async def command(payload, timeout, **kwargs):
            nonce, action, *args = payload.decode("ascii").rstrip("\n").split("\t")
            commands.append((action, *args))
            if action == "native-guest-save-retain":
                self.assertEqual(args, [PAWN, OWNER])
                return (f"native-guest-save-retention-reply\t1\t{nonce}\t{AREA}\t{PAWN}\t{OWNER}\taccepted\t"
                        "retained exact co-op guest inventory\n")
            self.assertEqual(args, [PAWN, OWNER, DELTA, f"op:{edit.operation(NAMESPACE)}"])
            if len(commands) == 2:
                raise TimeoutError
            return f"{layout.REPLY}\t1\t{nonce}\t{AREA}\t{PAWN}\t{OWNER}\t{args[-1]}\talready-applied\n"

        bridge = runtime.Bridge(Path("."), None)
        bridge.local_bridge = SimpleNamespace(command=command)
        bridge.resident_host_native_status = True
        request = {"action": layout.ACTION, "target": edit.target, "operation_id": edit.operation(NAMESPACE)}

        async def dispatch(request):
            current = asyncio.create_task(service.Host.guest_request(host, "peer", request))
            await asyncio.wait_for(host.native_request_ready.wait(), 1)
            await service.Host.service_guest_native_requests(host, bridge)
            return await current

        self.assertEqual(service.Host.guest_request(host, "unknown", request), {"ok": False, "error": "guest_not_active"})
        result = await dispatch(request)
        self.assertEqual(result, {"ok": True, **receipt(edit, status="already-applied")})
        self.assertEqual(host.pending_guest_saves, {OWNER: (PAWN, {})})
        self.assertEqual(await dispatch(request), result)
        conflict = dict(request, target=edit.target.replace(DELTA, MOVE_BACK))
        self.assertEqual(await dispatch(conflict), {"ok": False, "error": "native_inventory_layout_sequence_conflict"})
        stale = dict(request, target=edit.target.replace(VISIT, "3" * 32))
        self.assertEqual(await dispatch(stale), {"ok": False, "error": "native_inventory_layout_host_unavailable"})
        self.assertEqual(len(commands), 3)
        self.assertEqual(commands[1], commands[2])
        self.assertFalse(host.native_checkpoint_unsafe)
        host.queue_guest_save.assert_called_once()
        host.checkpoint_native.assert_not_awaited()

    async def test_guest_sends_edits_in_order_and_flushes_before_leave(self):
        relay = layout.GuestLayouts()
        edits = [layout.LayoutInput(SCOPE, 11, DELTA), layout.LayoutInput(SCOPE, 12, MOVE_BACK)]
        first_replied = asyncio.Event()

        async def deliver(action, operation, target):
            edit = next(candidate for candidate in edits if candidate.operation(NAMESPACE) == operation)
            self.assertEqual((action, target), (layout.ACTION, edit.target))
            if edit is edits[0]:
                await first_replied.wait()
            return receipt(edit)

        client = SimpleNamespace(
            last_game={"native_resident_guest_status": True, "save_scope": SAVE},
            stock_interaction_scope=lambda: (SESSION, VISIT, AREA, PAWN), invite={"character_id": OWNER}, control=Mock(),
            bridge=SimpleNamespace(local_bridge=object(), input_namespace=NAMESPACE,
                                   resident_inventory_layouts=Mock(side_effect=(edits, [])),
                                   wake_guest_update=Mock()),
            gameplay_action=AsyncMock(side_effect=deliver),
        )
        self.assertTrue(await relay.poll(client, True))
        await asyncio.sleep(0)
        self.assertTrue(await relay.poll(client, True))
        client.gameplay_action.assert_awaited_once_with(layout.ACTION, edits[0].operation(NAMESPACE), edits[0].target)
        first_replied.set()
        await relay.flush(client)
        self.assertEqual([call.args[1] for call in client.gameplay_action.await_args_list],
                         [edit.operation(NAMESPACE) for edit in edits])
        self.assertFalse(relay.pending)
        await relay.close()

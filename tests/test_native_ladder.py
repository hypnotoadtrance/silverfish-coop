import asyncio
from collections import deque
import time
from types import SimpleNamespace
import unittest
from unittest.mock import AsyncMock, Mock, call
import uuid

from tools.silverfish import native_ladder, service
from tools.silverfish.travel import CROSSROADS


SESSION, VISIT, SCOPE = (letter * 32 for letter in "abc")
CHARACTER = "5c96df27-dc9d-539f-8334-8629ab283fca"
PAWN = f"Player_FP_C {CROSSROADS}.CrossRoads_P:PersistentLevel.Player_FP_C_1"


class NativeLadderTests(unittest.IsolatedAsyncioTestCase):
    def test_resident_inputs_keep_visit_and_ladder_order(self):
        def captured(mode, index, epoch=VISIT):
            fields = (SESSION, epoch, SCOPE, CROSSROADS, PAWN, str(index), f"ladder:{mode}:5,-7,9")
            return native_ladder.INPUT + ("\t".join(fields) + "\n").encode("ascii")

        captures = [captured("mount", 1, "e" * 32), captured("mount", 2), captured("release", 3)]
        client = service.Client.__new__(service.Client)
        client.bridge = SimpleNamespace(input_namespace=uuid.NAMESPACE_OID,
                                        resident_ladder_records=Mock(side_effect=[captures, []]))
        client.host_session, client.zone_epoch, client.expected_zone = SESSION, VISIT, CROSSROADS
        client.last_game = {"save_scope": "f" * 32}
        pending = deque()
        self.assertEqual(list(native_ladder.resident_inputs(client, None, pending)), [])
        self.assertEqual(len(pending), 2)
        client.last_game = {"save_scope": SCOPE}
        self.assertEqual(list(native_ladder.resident_inputs(client, (SESSION, VISIT, CROSSROADS, PAWN), pending)), [
            (uuid.uuid5(uuid.NAMESPACE_OID, f"{SESSION}:{VISIT}:{SCOPE}:ladder:{index}").hex, f"ladder:{mode}:5,-7,9")
            for index, mode in ((2, "mount"), (3, "release"))
        ])
        self.assertFalse(pending)

    async def test_authenticated_resident_mount_and_release_use_the_exact_guest(self):
        host = SimpleNamespace(
            last_game={"state": "hosting", "save_scope": SCOPE, "map": CROSSROADS},
            last_seen=time.monotonic(), zone_epoch=VISIT, native_guest=True, native_zones=True,
            resident_native_host=True, stopping=False, transitioning=False,
            native_checkpoint_unsafe=False, _checkpoint_guard_scope=None,
            native_recipients=lambda: {CHARACTER: {"connected": True, "pawn": PAWN}},
            party={"players": {CHARACTER: {"downed": False}}, "wipe": None},
            authenticated_guest=lambda peer: ("guest", CHARACTER) if peer == "peer" else None,
            guest_leave_pending=lambda _: False,
            native_requests=asyncio.Queue(), native_request_ready=asyncio.Event(),
            pickup_audio=SimpleNamespace(frame=lambda *args, **kwargs: None),
        )
        host.enqueue_native_request = lambda *args: service.Host.enqueue_native_request(host, *args)
        host.native_request_visit = lambda: service.Host.native_request_visit(host)
        host.native_request_refusal = lambda *args, **kwargs: service.Host.native_request_refusal(host, *args, **kwargs)
        host.next_guest_native_request = lambda: service.Host.next_guest_native_request(host)
        host.guest_lease_ids = lambda: {CHARACTER: "lease"}
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[
            {"ack": {"message": "mounted"}},
            RuntimeError(native_ladder.WAITING_FOR_SNAP),
            {"ack": {"message": "released"}},
        ]))

        def request(edge, visit=VISIT):
            return {"action": native_ladder.ACTION, "operation_id": uuid.uuid4().hex, "zone_epoch": VISIT,
                    "target": f"{visit}@ladder:{edge}:5,-7,9"}

        async def dispatch(body):
            accepted = service.Host.guest_request(host, "peer", body)
            self.assertTrue(asyncio.iscoroutine(accepted), accepted)
            async with asyncio.TaskGroup() as tasks:
                pending = tasks.create_task(accepted)
                await asyncio.wait_for(host.native_request_ready.wait(), 1)
                await service.Host.service_guest_native_requests(host, bridge)
                return await asyncio.wait_for(pending, 1)

        unauthorized = service.Host.guest_request(host, "unknown", request("mount"))
        self.assertEqual(unauthorized, {"ok": False, "error": "guest_not_active"})
        mount, release = request("mount"), request("release")
        self.assertEqual(await dispatch(mount), {"ok": True, "native_ladder": {"state": "mounted"}})
        self.assertEqual(await dispatch(release), {"ok": False, "error": native_ladder.WAITING_FOR_SNAP})
        self.assertEqual(await dispatch(release), {"ok": True, "native_ladder": {"state": "released"}})
        self.assertEqual(await dispatch(request("release", SESSION)), {"ok": False, "error": "ladder_scope_unavailable"})
        self.assertEqual(bridge.command.await_args_list, [
            call(native_ladder.COMMAND, SCOPE, VISIT, CROSSROADS, CHARACTER, PAWN, edge, "5", "-7", "9",
                 body["operation_id"], timeout=2, update_status=False)
            for edge, body in (("mount", mount), ("release", release), ("release", release))
        ])

    async def test_waiting_release_reuses_operation_and_cannot_replay_after_travel(self):
        scope = SESSION, VISIT, CROSSROADS, PAWN
        target = "ladder:release:5,-7,9"
        operation = "d" * 32
        for travel in (False, True):
            with self.subTest(travel=travel):
                current = scope
                released = {"ok": True, "native_ladder": {"state": "released"}}
                attempts = 0

                async def reply(*args):
                    nonlocal attempts, current
                    attempts += 1
                    if attempts == 1:
                        if travel:
                            current = SESSION, "e" * 32, CROSSROADS, PAWN
                        raise ValueError(native_ladder.WAITING_FOR_SNAP)
                    return released

                client = SimpleNamespace(stock_interaction_scope=lambda: current, gameplay_action=AsyncMock(side_effect=reply))
                if travel:
                    with self.assertRaisesRegex(ValueError, "ladder_scope_unavailable"):
                        await native_ladder.report(client, scope, operation, target)
                else:
                    self.assertEqual(await native_ladder.report(client, scope, operation, target), released)
                self.assertEqual(client.gameplay_action.await_args_list,
                                 [call(native_ladder.ACTION, operation, f"{VISIT}@{target}")] * (1 if travel else 2))

    def test_ladder_reply_cannot_accept_other_pawn_action_or_operation(self):
        request = ["fixture", native_ladder.COMMAND, SCOPE, VISIT, CROSSROADS, CHARACTER, PAWN, "mount", "5", "-7", "9",
                   "d" * 32]
        base = [native_ladder.REPLY, "1", request[0], *request[2:7], request[11]]
        encode = lambda fields: "\t".join(fields) + "\n"
        self.assertEqual(native_ladder.parse_reply(encode([*base, "accepted", "mounted"]), request),
                         {"ack": {"message": "mounted"}})
        with self.assertRaisesRegex(RuntimeError, "did not match"):
            native_ladder.parse_reply(encode([*base[:-2], PAWN + "0", base[-1], "accepted", "mounted"]), request)
        with self.assertRaisesRegex(RuntimeError, "did not match"):
            native_ladder.parse_reply(encode([*base[:-1], "e" * 32, "accepted", "mounted"]), request)
        with self.assertRaisesRegex(RuntimeError, "did not verify"):
            native_ladder.parse_reply(encode([*base, "accepted", "released"]), request)

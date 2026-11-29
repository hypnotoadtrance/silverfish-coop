import asyncio
import time
from types import SimpleNamespace
import unittest
from unittest.mock import AsyncMock, call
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

        bridge = SimpleNamespace(
            input_namespace=uuid.NAMESPACE_OID,
            resident_ladder_records=lambda: [captured("mount", 1, "e" * 32), captured("mount", 2), captured("release", 3)],
        )
        client = SimpleNamespace(last_game={"save_scope": SCOPE}, bridge=bridge)
        self.assertEqual(list(native_ladder.resident_inputs(client, (SESSION, VISIT, CROSSROADS, PAWN))), [
            (uuid.uuid5(uuid.NAMESPACE_OID, f"{SESSION}:{VISIT}:{SCOPE}:ladder:{index}").hex, f"ladder:{mode}:5,-7,9")
            for index, mode in ((2, "mount"), (3, "release"))
        ])

    async def test_authenticated_resident_mount_and_release_use_the_exact_guest(self):
        host = SimpleNamespace(
            last_game={"state": "hosting", "save_scope": SCOPE, "map": CROSSROADS},
            last_seen=time.monotonic(), zone_epoch=VISIT, native_guest=True, native_zones=True,
            resident_native_host=True, stopping=False, transitioning=False,
            native_recipients=lambda: {CHARACTER: {"connected": True, "pawn": PAWN}},
            party={"players": {CHARACTER: {"downed": False}}, "wipe": None},
            authenticated_guest=lambda peer: ("guest", CHARACTER) if peer == "peer" else None,
            guest_leave_pending=lambda _: False,
            native_requests=asyncio.Queue(), native_request_ready=asyncio.Event(),
            pickup_audio=SimpleNamespace(frame=lambda *args, **kwargs: None),
        )
        host.enqueue_native_request = lambda *args: service.Host.enqueue_native_request(host, *args)
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[{"ack": {"message": state}}
                                                                for state in ("mounted", "released")]))

        def request(edge, visit=VISIT):
            return {"action": native_ladder.ACTION, "operation_id": uuid.uuid4().hex,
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
        for edge, state in (("mount", "mounted"), ("release", "released")):
            with self.subTest(edge=edge):
                self.assertEqual(await dispatch(request(edge)), {"ok": True, "native_ladder": {"state": state}})
        self.assertEqual(await dispatch(request("release", SESSION)), {"ok": False, "error": "ladder_scope_unavailable"})
        self.assertEqual(bridge.command.await_args_list, [
            call(native_ladder.COMMAND, SCOPE, VISIT, CROSSROADS, CHARACTER, PAWN, edge, "5", "-7", "9",
                 timeout=2, update_status=False)
            for edge in ("mount", "release")
        ])

    def test_ladder_reply_cannot_accept_other_pawn_or_action(self):
        request = ["fixture", native_ladder.COMMAND, SCOPE, VISIT, CROSSROADS, CHARACTER, PAWN, "mount", "5", "-7", "9"]
        base = [native_ladder.REPLY, "1", request[0], *request[2:7]]
        encode = lambda fields: "\t".join(fields) + "\n"
        self.assertEqual(native_ladder.parse_reply(encode([*base, "accepted", "mounted"]), request),
                         {"ack": {"message": "mounted"}})
        with self.assertRaisesRegex(RuntimeError, "did not match"):
            native_ladder.parse_reply(encode([*base[:-1], PAWN + "0", "accepted", "mounted"]), request)
        with self.assertRaisesRegex(RuntimeError, "did not verify"):
            native_ladder.parse_reply(encode([*base, "accepted", "released"]), request)

import time
from types import SimpleNamespace
import unittest
from unittest.mock import AsyncMock
import uuid

from tools.silverfish import native_ladder, party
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

    async def test_resident_mount_uses_exact_guest_scope_and_skips_legacy_command(self):
        host = SimpleNamespace(
            last_game={"state": "hosting", "save_scope": SCOPE, "map": CROSSROADS},
            last_seen=time.monotonic(), zone_epoch=VISIT, native_guest=True, native_zones=True,
            resident_native_host=True, stopping=False, transitioning=False,
            native_recipients=lambda: {CHARACTER: {"connected": True, "pawn": PAWN}},
            party={"players": {CHARACTER: {"downed": False}}, "wipe": None},
        )
        bridge = SimpleNamespace(command=AsyncMock(return_value={"ack": {"message": "mounted"}}))
        result = await native_ladder.apply(host, bridge, CHARACTER, f"{VISIT}@ladder:mount:5,-7,9")
        self.assertEqual(result, {"native_ladder": {"state": "mounted"}})
        bridge.command.assert_awaited_once_with(native_ladder.COMMAND, SCOPE, VISIT, CROSSROADS, CHARACTER,
                                                PAWN, "mount", "5", "-7", "9", timeout=2, update_status=False)
        with self.assertRaisesRegex(party.RuleError, "ladder_scope_unavailable"):
            await native_ladder.apply(host, bridge, CHARACTER, f"{SESSION}@ladder:release:5,-7,9")
        self.assertEqual(bridge.command.await_count, 1)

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

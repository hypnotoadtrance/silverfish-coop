from types import SimpleNamespace
import unittest
from unittest.mock import AsyncMock, Mock
import uuid

from tools.silverfish import native_mindcore as core, native_resident_tape as tape
from tools.silverfish.native_tape_profiles import DRILL, PUMP


SESSION, EPOCH, SAVE = "a" * 32, "b" * 32, "c" * 32
BLANK, FILLED = "D" * 32, "E" * 32
OWNER = "d" * 32


def pawn(area):
    return f"Player_FP_C {area}.{area.rsplit('/', 1)[-1]}:PersistentLevel.Player_FP_C_1"


def reply(request, status, body=()):
    header = (request[1] + "-reply", "1", request[0], *request[2:], status)
    rows = (header, body) if body else (header,)
    return "".join("\t".join(row) + "\n" for row in rows)


class ResidentTapeTests(unittest.IsolatedAsyncioTestCase):
    def test_scoped_press_and_host_receipt_reject_the_wrong_station_or_owner(self):
        scope = SESSION, EPOCH, SAVE, PUMP.map, pawn(PUMP.map)
        fields = (tape.INPUT.decode().rstrip("\t"), *scope, "3", "eather_pump")
        self.assertEqual(tape.parse_press("\t".join(fields).encode()), (scope, 3, "eather_pump"))
        self.assertIsNone(tape.parse_press("\t".join((*fields[:-1], "drill_test_results")).encode()))

        request = ("ticket", tape.AUTHORITY, SAVE, PUMP.map, OWNER, scope[-1], "eather_pump", "convert", BLANK, FILLED)
        body = (PUMP.prefix, PUMP.verb("convert"), PUMP.map, scope[-1], PUMP.station,
                "exchanged", BLANK, FILLED, "-", "0", "0", "1", "1", "0", "0")
        self.assertEqual(tape.parse_reply(reply(request, "exchanged", body), request)["filled_guid"], FILLED)
        with self.assertRaises(RuntimeError):
            tape.parse_reply(reply((*request[:4], "f" * 32, *request[5:]), "exchanged", body), request)
        with self.assertRaises(ValueError):
            tape.parse_reply(reply(request, "exchanged", (*body[:4], DRILL.station, *body[5:])), request)

    def test_mindcore_preflight_uses_exact_discovered_results_guid(self):
        request = ("ticket", tape.AUTHORITY, SAVE, core.MAP, OWNER, pawn(core.MAP), "mindcore", "preflight", "-", "-")
        report = ("native-mindcore-tape", core.MAP, core.PREFLIGHT, pawn(core.MAP), FILLED, "owned", "1")
        self.assertEqual(tape.parse_reply(reply(request, "owned", report), request)["guid"], FILLED)
        with self.assertRaises(RuntimeError):
            tape.parse_reply(reply(request, "owned", report), (*request[:8], BLANK, "-"))
        with self.assertRaisesRegex(RuntimeError, "native_mindcore_refused_guest_results_unverified"):
            tape.parse_reply(reply(request, "native_mindcore_refused_guest_results_unverified"), request)

    async def test_two_local_presses_project_only_the_exact_converted_guest_row(self):
        name = pawn(PUMP.map)
        scope = SESSION, EPOCH, SAVE, PUMP.map, name
        gameplay = AsyncMock(side_effect=[
            {PUMP.key: dict(map=PUMP.map, pawn=name, operation=PUMP.verb("preflight"), blank_guid=BLANK)},
            {"effect": PUMP.effect + "_exchanged", "owner": OWNER, "blank_guid": BLANK, "filled_guid": FILLED},
        ])
        events = Mock(side_effect=[[(scope, 1, "eather_pump")], [(scope, 2, "eather_pump")],
                                   [((SESSION, "f" * 32, SAVE, PUMP.map, name), 3, "eather_pump")]])
        command = AsyncMock()
        client = SimpleNamespace(last_game={"save_scope": SAVE}, invite={"character_id": OWNER}, control=Mock(),
                                 stock_interaction_scope=lambda: (SESSION, EPOCH, PUMP.map, name),
                                 bridge=SimpleNamespace(resident_guest_native_status=True, input_namespace=uuid.uuid4(),
                                                        resident_tape_inputs=events, command=command), gameplay_action=gameplay)
        worker = tape.GuestTape(client)
        await worker.poll(True)
        self.assertEqual([call.args[0] for call in command.await_args_list], [tape.NOTICE])
        await worker.poll(True)
        await worker.poll(True)
        self.assertEqual(gameplay.await_count, 2)
        self.assertEqual(command.await_args_list[1].args,
                         (tape.PROJECT, PUMP.map, EPOCH, f"{SESSION}@{SAVE}@{name}", "eather_pump", BLANK, FILLED))
        self.assertIsNone(worker.projection)

import unittest

from tools.silverfish import native_blue, native_dream, native_resident_dream as dream, party
from tools.silverfish.travel import CROSSROADS, EXCHANGE, OBSERVATORY, SLATE


TOKEN = "13BC" * 8
GUID = "FACE" * 8
PAWN = f"Player_FP_C {CROSSROADS}.CrossRoads_P:PersistentLevel.Player_FP_C_2"


def request(verb, kind="stardust", *details):
    return ("e" * 32, dream.COMMAND, TOKEN.lower(), CROSSROADS, PAWN, verb, kind, *details)


def reply(sent, status, *body):
    header = (dream.COMMAND + "-reply", "1", sent[0], *sent[2:7], status)
    return "\t".join(header) + "\n" + ("\t".join(body) + "\n" if body else "")


class ResidentDreamReceipts(unittest.TestCase):
    def test_route_also_requires_the_exact_scoped_stock_return_bed(self):
        sent = request("route", "fruiting-stardust")
        actor = native_blue.BED_IDS[OBSERVATORY]
        response = reply(sent, "ready", SLATE, "Tarot_Night", OBSERVATORY, actor)
        route = dream.parse_reply(response, sent)
        self.assertEqual((route["source"], route["pawn"], route["destination"]), (CROSSROADS, PAWN, SLATE))
        self.assertEqual((route["return_map"], route["return_bed"]), (OBSERVATORY, actor))
        self.assertEqual((route["visit_seconds"], route["startup_seconds"], route["fade_seconds"]), (180, 0, 2))
        for wrong in (response.replace(PAWN, "different pawn"),
                      reply(sent, "ready", EXCHANGE, "Tarot_Night", OBSERVATORY, actor),
                      reply(sent, "ready", SLATE, "Tarot_Night", OBSERVATORY, "SavePoint_BP_C_1-OtherMap-")):
            with self.subTest(wrong=wrong), self.assertRaises(RuntimeError):
                dream.parse_reply(wrong, sent)

    def test_mounted_return_retains_the_exact_hyphenated_rest_marker(self):
        sent = request("route", "fruiting-stardust")
        area = "/CoopPack/Maps/Shelter-West"
        bed = "/CoopPack/Maps/Upper-Floor.Upper-Floor:PersistentLevel.Camp-Bed_2"
        route = dream.parse_reply(reply(sent, "ready", SLATE, "Tarot_Night", area, bed), sent)
        self.assertEqual((route["return_map"], route["return_bed"]), (area, bed))
        proof = {"destination": area, "placement": "arrow", "location": [1, 2, 3],
                 "actor": f"Custom-SavePoint_C {bed}"}
        trip = {**route, "phase": "returning", "guid": GUID}
        game = {"state": "hosting", "map": area, "native_authored_arrival": proof}
        dream.verify_arrival(game, trip)
        with self.assertRaises(RuntimeError):
            dream.verify_arrival({**game, "native_authored_arrival": {
                **proof, "actor": proof["actor"].replace("Upper-Floor.Upper-Floor", "Lower-Floor.Lower-Floor"),
            }}, trip)

    def test_effects_receipt_binds_operation_and_verified_reputation(self):
        sent = request("effects", "stardust", TOKEN, EXCHANGE, "-", "use")
        proof = dream.parse_reply(reply(sent, "applied", TOKEN, EXCHANGE, "-", "-80", "-70", "1800"), sent)
        self.assertEqual((proof["before"], proof["after"], proof["tarot"], proof["stock_event"], proof["presentation_ms"]),
                         (-80, -70, "", "Player_Teleport", 1800))
        for wrong in (reply(sent, "applied", GUID, EXCHANGE, "-", "-80", "-70", "1800"),
                      reply(sent, "applied", TOKEN, EXCHANGE, "-", "-80", "-80", "1800"),
                      reply(sent, "applied", TOKEN, EXCHANGE, "-", "0", "2147483648", "1800"),
                      reply(sent, "applied", TOKEN, EXCHANGE, "-", "1", "2", "5801"),
                      reply(sent, "applied", TOKEN, EXCHANGE, "-", "1", "2", "1800") + "injected\n"):
            with self.subTest(wrong=wrong), self.assertRaises(RuntimeError):
                dream.parse_reply(wrong, sent)
        with self.assertRaisesRegex(RuntimeError, "mutation_unverified_native_dream_effects"):
            dream.parse_reply(reply(sent, "mutation_unverified_native_dream_effects"), sent)
        recover = (*sent[:-1], "recover")
        self.assertEqual(dream.parse_reply(reply(recover, "applied", TOKEN, EXCHANGE, "-", "-80", "-70", "0"),
                                           recover)["presentation_ms"], 0)
        with self.assertRaises(RuntimeError):
            dream.parse_reply(reply(recover, "applied", TOKEN, EXCHANGE, "-", "-80", "-70", "1800"), recover)

    def test_travel_arguments_and_markers_follow_the_committed_phase(self):
        original = native_dream.begin(party.load_party(None), GUID, 2, native_dream.STOCK_PAYLOAD, OBSERVATORY,
                                      "", source=CROSSROADS, kind="stardust", tarot="")
        with self.assertRaises(ValueError):
            dream.travel_arguments(TOKEN, CROSSROADS, EXCHANGE, "host-slot", native_dream.visit(original))
        departing = native_dream.effects_applied(original)
        trip = native_dream.visit(departing)
        self.assertEqual(dream.travel_arguments(TOKEN, CROSSROADS, EXCHANGE, "host-slot", trip),
                         [TOKEN, "outbound", CROSSROADS, EXCHANGE, "-", "stardust", GUID, "1", "host-slot"])
        with self.assertRaises(ValueError):
            dream.travel_arguments(TOKEN, CROSSROADS, SLATE, "host-slot", trip)
        exchange = {"state": "hosting", "map": EXCHANGE, "native_authored_arrival": {
            "destination": EXCHANGE, "placement": "player_start", "location": [1, 2, 3],
            "actor": f"PlayerStart {EXCHANGE}.Exchange_01_P:PersistentLevel.PlayerStart_1",
        }}
        dream.verify_arrival(exchange, trip)
        rt = native_dream.visit(native_dream.returning(native_dream.arrived(departing, 10.0)))
        self.assertEqual(dream.travel_arguments(TOKEN, EXCHANGE, OBSERVATORY, "host-slot", rt),
                         [TOKEN, "return", EXCHANGE, OBSERVATORY, "-", "stardust", GUID, "-", "host-slot"])
        observatory = {"state": "hosting", "map": OBSERVATORY, "native_authored_arrival": {
            "destination": OBSERVATORY, "placement": "arrow", "location": [1, 2, 3],
            "actor": f"SavePoint_BP_C {OBSERVATORY}.Observitory_P:PersistentLevel.SavePoint_BP_C_3",
        }}
        dream.verify_arrival(observatory, rt)
        with self.assertRaises(RuntimeError):
            dream.verify_arrival(exchange, rt)

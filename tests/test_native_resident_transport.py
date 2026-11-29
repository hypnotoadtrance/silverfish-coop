import unittest

from tools.silverfish import native_gold, native_red, native_resident_transport as transport, party
from tools.silverfish.travel import CROSSROADS, GOLD_NEXUS, LAB_E206


SCOPE = "1234" * 8
GUID = "DEAB" * 8
PAWN = f"Player_FP_C {CROSSROADS}.CrossRoads_P:PersistentLevel.Player_FP_C_1"


class ResidentTransportTests(unittest.TestCase):
    def test_receipt_reuses_only_the_exact_current_host(self):
        fields = (SCOPE, CROSSROADS, PAWN, "12", "gold", GUID, "action_use", "15", "0", "80")
        edge = transport.INPUT + "\t".join(fields).encode() + b"\n"
        game = {"save_scope": SCOPE, "map": CROSSROADS, "state": "hosting", "pawns": {"local": {"name": PAWN}}}
        kind, request = transport.parse_input(edge, game)
        self.assertEqual((kind, request.guid, request.location), ("gold", GUID, (15., 0., 80.)))
        self.assertIsNone(transport.parse_input(edge, {**game, "save_scope": "f" * 32}))
        self.assertIsNone(transport.parse_input(edge.replace(b"\t80\n", b"\tnan\n"), game))

    def test_stock_reply_validates_exact_debit(self):
        request = ("a" * 32, transport.STOCK, SCOPE, CROSSROADS, PAWN, "stardust", "debit", GUID, "5", "-")
        header = (transport.REPLY, "1", request[0], *request[2:8], "accepted", "decremented")
        reply = "\t".join((*header, "4", "-")) + "\n"
        self.assertEqual(transport.parse_reply(reply, request)["quantity"], 4)
        with self.assertRaises(RuntimeError):
            transport.parse_reply("\t".join((*header, "3", "-")) + "\n", request)
        with self.assertRaises(RuntimeError):
            transport.parse_reply(reply.replace(GUID, "D" * 32), request)

    def test_already_debited_cube_requires_exact_absent_guid_receipt(self):
        request = ("a" * 32, transport.STOCK, SCOPE, CROSSROADS, PAWN, "gold", "debit", GUID, "0", "-")
        header = (transport.REPLY, "1", request[0], *request[2:8], "accepted", "absent")
        reply = "\t".join((*header, "0", "-")) + "\n"
        self.assertEqual(transport.parse_reply(reply, request)["state"], "absent")
        with self.assertRaises(RuntimeError):
            transport.parse_reply(reply.replace(GUID, "D" * 32), request)
        with self.assertRaises(RuntimeError):
            transport.parse_reply("\t".join((*header, "1", "-")) + "\n", request)

    def test_gold_requires_the_committed_destination_and_stock_spawn(self):
        state = native_gold.begin(party.load_party(None), GUID, CROSSROADS)
        route = transport.committed_route(state, CROSSROADS, GOLD_NEXUS, native_gold.ARRIVAL, gold_guid=GUID)
        self.assertIsNotNone(route)
        proof = {"destination": GOLD_NEXUS, "placement": "player_start", "location": [0, 0, 150],
                 "actor": f"PlayerStart {GOLD_NEXUS}.GoldNexus_P:PersistentLevel.PlayerStart_1"}
        snapshot = {"state": "hosting", "map": GOLD_NEXUS, "native_authored_arrival": proof}
        route.verify_arrival(snapshot)
        with self.assertRaises(RuntimeError):
            route.verify_arrival({**snapshot, "native_authored_arrival": {**proof, "actor": PAWN}})
        self.assertIsNone(transport.committed_route(state, CROSSROADS, GOLD_NEXUS, "WrongStart", gold_guid=GUID))

    def test_red_requires_the_same_checkpointed_draw(self):
        state = native_red.begin(party.load_party(None), GUID, CROSSROADS, LAB_E206)
        draw = native_red.ledger(state)["pending"]
        route = transport.committed_route(state, CROSSROADS, LAB_E206, native_red.ARRIVAL, random_plan=("red", draw))
        self.assertIsNotNone(route)
        self.assertEqual(route.arguments(SCOPE, "generation"),
                         [SCOPE, CROSSROADS, LAB_E206, native_red.ARRIVAL, "red", GUID, "generation"])
        self.assertIsNone(transport.committed_route(state, CROSSROADS, LAB_E206, native_red.ARRIVAL,
                                                    random_plan=("red", {**draw, "guid": "D" * 32})))

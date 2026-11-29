import unittest
from types import SimpleNamespace
from unittest.mock import AsyncMock, Mock

from tools.silverfish import native_blue, native_gold, native_red, native_resident_transport as transport, party
from tools.silverfish.local_bridge import LocalCommandReplyUnavailable
from tools.silverfish.service import Host
from tools.silverfish.travel import CROSSROADS, GOLD_NEXUS, LAB_E206, OBSERVATORY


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

    def test_blue_rest_receipt_binds_the_host_and_exact_saved_bed(self):
        request = ("a" * 32, transport.REST_ROUTE, SCOPE, CROSSROADS, PAWN)
        header = (transport.REST_ROUTE + "-reply", "1", request[0], *request[2:], "ready", OBSERVATORY)
        bed = native_blue.BED_IDS[OBSERVATORY]
        self.assertEqual(transport.parse_rest_reply("\t".join((*header, bed)) + "\n", request),
                         {"source": CROSSROADS, "pawn": PAWN, "destination": OBSERVATORY, "bed": bed})
        rest = transport.parse_rest_reply("\t".join((*header, "-")) + "\n", request)
        self.assertEqual(rest["bed"], "")
        for invalid in ("\t".join((*header, "SavePoint_BP_C_1-Observitory_P-")) + "\n",
                        "\t".join((*header, bed)).replace(SCOPE, "f" * 32) + "\n"):
            with self.assertRaises(RuntimeError):
                transport.parse_rest_reply(invalid, request)

    def test_blue_default_rest_marker_is_the_authored_bed(self):
        state = native_blue.begin(party.load_party(None), GUID, CROSSROADS, OBSERVATORY, "")
        pending = native_blue.ledger(state)["pending"]
        route = transport.committed_route(state, CROSSROADS, OBSERVATORY, "Bed", blue_plan=pending)
        self.assertEqual(route.arguments(SCOPE, "generation"),
                         [SCOPE, CROSSROADS, OBSERVATORY, "-", "blue", GUID, "generation"])
        proof = {"destination": OBSERVATORY, "placement": "arrow", "location": [0, 0, 150],
                 "actor": f"SavePoint_BP_C {OBSERVATORY}.Observitory_P:PersistentLevel.SavePoint_BP_C_3"}
        snapshot = {"state": "hosting", "map": OBSERVATORY, "native_authored_arrival": proof}
        route.verify_arrival(snapshot)
        alternate = f"LevelExit_Spawn_BP_C {OBSERVATORY}.Observitory_P:PersistentLevel.LevelExit_Spawn_BP_C_1"
        route.verify_arrival({**snapshot, "native_authored_arrival": {**proof, "placement": "alternate",
                                                                    "actor": alternate}})
        with self.assertRaises(RuntimeError):
            route.verify_arrival({**snapshot, "native_authored_arrival": {
                **proof, "actor": f"PlayerStart {OBSERVATORY}.Observitory_P:PersistentLevel.PlayerStart_4",
                "placement": "player_start",
            }})
        self.assertIsNone(transport.committed_route(state, CROSSROADS, OBSERVATORY, "Bed", blue_plan={
            **pending, "bed": native_blue.BED_IDS[OBSERVATORY],
        }))


class ResidentSameMapRedTests(unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        self.state = native_red.begin(party.load_party(None), GUID, LAB_E206, LAB_E206)
        self.draw = native_red.ledger(self.state)["pending"]
        self.route = transport.committed_route(self.state, LAB_E206, LAB_E206, native_red.ARRIVAL,
                                               random_plan=("red", self.draw))
        self.character = "12345678-1234-1234-1234-123456789abc"
        self.roles = {"host": "host", "guest": self.character}
        self.roster = ("driver", ("guest connection",), (self.character,))
        self.host_slot = "host_checkpoint"
        self.guest_slot = "guest_checkpoint"
        self.last_game = {"sequence": 10, "state": "hosting", "map": LAB_E206, "save_scope": SCOPE,
                          "pawns": {"local": {"name": PAWN}}}
        self.observed = {**self.last_game, "sequence": 12, "native_authored_arrival": {
            "destination": LAB_E206, "placement": "arrow", "location": [10, 20, 150],
            "actor": f"LevelExit_Spawn_BP_C {LAB_E206}.Lab_E206_P:PersistentLevel.LevelExit_Spawn_BP_C_181",
        }}
        self.host = SimpleNamespace(
            roles=Mock(return_value=self.roles), travel_refusal=Mock(return_value=None),
            travel_party_proof=Mock(return_value=self.roster),
            committed_travel_departure=Mock(return_value=(self.host_slot, {self.character: {"slot": self.guest_slot}})),
            checkpoint_native=AsyncMock(side_effect=(1, 2)), native_profile=SimpleNamespace(id=SCOPE),
            zone_epoch="stable-visit", last_game=self.last_game, party=self.state,
            control=SimpleNamespace(event=Mock()),
            authoritative_pawns=Mock(return_value={"host": {"location": [10, 20, 150]},
                                                    self.character: {"location": [150, 20, 150]}}),
        )

        async def fresh(predicate, **_kwargs):
            self.assertTrue(predicate(self.observed))
            return self.observed

        self.bridge = SimpleNamespace(command=AsyncMock(return_value={
            "sequence": 11, "ack": {"message": "stock red cube party warped"},
        }), wait_for=AsyncMock(side_effect=fresh))

    async def test_same_map_warp_keeps_the_visit_and_exact_checkpoint_roster(self):
        result = await Host.place_resident_scripted_party(self.host, self.bridge, self.roles, self.route)
        self.assertTrue(result["ok"])
        self.assertTrue(result["in_zone"])
        self.assertEqual(result["travel_epoch"], "stable-visit")
        self.assertEqual(native_red.ledger(self.host.party)["spent"][GUID], "arrived")
        self.assertEqual(self.host.checkpoint_native.await_count, 2)
        self.bridge.command.assert_awaited_once_with(
            transport.TRAVEL, SCOPE, LAB_E206, LAB_E206, native_red.ARRIVAL, "red", GUID, self.host_slot,
            self.character, self.guest_slot, timeout=5, update_status=False)

    async def test_missing_warp_reply_preserves_the_committed_draw(self):
        self.bridge.command.side_effect = LocalCommandReplyUnavailable("delayed native receipt")
        result = await Host.place_resident_scripted_party(self.host, self.bridge, self.roles, self.route)
        self.assertFalse(result["ok"])
        self.assertTrue(result["pending"])
        self.assertEqual(native_red.ledger(self.host.party)["pending"], self.draw)
        self.assertEqual(self.host.checkpoint_native.await_count, 1)
        self.bridge.wait_for.assert_not_awaited()

    async def test_same_map_preflight_carries_no_committed_generation(self):
        self.bridge.command.return_value = {"ack": {"message": "stock red cube party warp ready"}}
        await transport.preflight_same_map_red(self.bridge, SCOPE, LAB_E206, GUID)
        self.bridge.command.assert_awaited_once_with(
            transport.TRAVEL, SCOPE, LAB_E206, LAB_E206, native_red.ARRIVAL, "red", GUID, "-",
            timeout=4, update_status=False)

    async def test_same_map_blue_warp_finalizes_the_blue_ledger(self):
        bed = native_blue.BED_IDS[OBSERVATORY]
        self.host.party = native_blue.begin(party.load_party(None), GUID, OBSERVATORY, OBSERVATORY, bed)
        route = transport.committed_route(self.host.party, OBSERVATORY, OBSERVATORY, "Bed",
                                          blue_plan=native_blue.ledger(self.host.party)["pending"])
        self.host.last_game["map"] = self.observed["map"] = OBSERVATORY
        self.observed["native_authored_arrival"].update(
            destination=OBSERVATORY, actor=f"SavePoint_BP_C {OBSERVATORY}.Observitory_P:PersistentLevel.SavePoint_BP_C_3")
        self.bridge.command.return_value["ack"]["message"] = "stock blue cube party warped"
        result = await Host.place_resident_scripted_party(self.host, self.bridge, self.roles, route)
        self.assertTrue(result["ok"])
        self.assertEqual(result["entrance"], "Bed")
        self.assertEqual(result["travel_epoch"], self.host.zone_epoch)
        self.assertEqual(native_blue.ledger(self.host.party)["spent"][GUID], "arrived")
        self.bridge.command.assert_awaited_once_with(
            transport.TRAVEL, SCOPE, OBSERVATORY, OBSERVATORY, bed, "blue", GUID, self.host_slot,
            self.character, self.guest_slot, timeout=5, update_status=False)

    async def test_delayed_blue_debit_keeps_the_committed_trip_pending(self):
        self.host.party = native_blue.begin(party.load_party(None), GUID, LAB_E206, OBSERVATORY, "")
        self.host.allowed_maps = {LAB_E206, OBSERVATORY}
        self.host.native_zones = self.host.resident_native_host = True
        self.host.stopping = False
        self.host.blue_route = AsyncMock(return_value=(self.last_game, {"destination": OBSERVATORY, "bed": ""}))
        self.host.checked_cube = AsyncMock(side_effect=LocalCommandReplyUnavailable("delayed stock debit"))
        self.host.switch_zone = AsyncMock()
        result = await Host.resume_blue(self.host, self.bridge, None, recovery=False)
        self.assertEqual(result, {"ok": False, "pending": True, "error": "delayed stock debit"})
        self.assertFalse(self.host.stopping)
        self.assertEqual(native_blue.ledger(self.host.party)["spent"][GUID], "committed")
        self.host.switch_zone.assert_not_awaited()

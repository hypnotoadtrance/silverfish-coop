import unittest
from types import SimpleNamespace
from unittest.mock import AsyncMock, Mock, patch

from tools.silverfish import native_blue, native_gold, native_green, native_purple, native_red
from tools.silverfish import native_resident_transport as transport, party
from tools.silverfish.local_bridge import LocalCommandReplyUnavailable
from tools.silverfish.service import Host
from tools.silverfish.travel import BOROUGH, CROSSROADS, DEAD_BRIDGE, FOREST, GOLD_NEXUS, LAB_E206, OBSERVATORY, SCIENTIST_SHOP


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
        with self.assertRaises(LocalCommandReplyUnavailable):
            transport.parse_reply(reply.replace(GUID, "D" * 32), request)
        with self.assertRaises(LocalCommandReplyUnavailable):
            transport.parse_reply("\t".join((*header, "1", "-")) + "\n", request)
        refused = reply.replace("accepted\tabsent", "error\tstock_cube_debit_refused")
        with self.assertRaisesRegex(RuntimeError, "^stock_cube_debit_refused$") as refusal:
            transport.parse_reply(refused, request)
        self.assertNotIsInstance(refusal.exception, LocalCommandReplyUnavailable)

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
        for invalid in ("\t".join((*header, "SavePoint_BP_C_1-OtherMap-")) + "\n",
                        "\t".join((*header, bed)).replace(SCOPE, "f" * 32) + "\n"):
            with self.assertRaises(RuntimeError):
                transport.parse_rest_reply(invalid, request)

    def test_blue_return_checks_the_saved_mounted_bed(self):
        destination = "/CoopPack/Maps/Shelter"
        bed = "CampBed_2-Shelter-"
        route = transport.Travel("blue", GUID, CROSSROADS, destination, "Bed", bed)
        actor = f"BP_CustomSavePoint_C {destination}.Shelter:PersistentLevel.CampBed_2"
        proof = {"destination": destination, "placement": "arrow", "location": [0, 0, 150], "actor": actor}
        game = {"state": "hosting", "map": destination, "native_authored_arrival": proof}
        route.verify_arrival(game)
        for replacement in (actor.replace("CampBed_2", "CampBed_1"), actor.replace("/CoopPack/", "/OtherPack/")):
            with self.assertRaises(RuntimeError):
                route.verify_arrival({**game, "native_authored_arrival": {**proof, "actor": replacement}})

    def test_blue_return_distinguishes_identically_named_beds_in_streamed_levels(self):
        destination = "/CoopPack/Maps/Shelter"
        bed = "/CoopPack/Maps/North-Wing.North-Wing:PersistentLevel.CampBed_2"
        request = ("a" * 32, transport.REST_ROUTE, SCOPE, CROSSROADS, PAWN)
        receipt = "\t".join((transport.REST_ROUTE + "-reply", "1", request[0], *request[2:],
                             "ready", destination, bed)) + "\n"
        self.assertEqual(transport.parse_rest_reply(receipt, request)["bed"], bed)
        state = native_blue.begin(party.new_party(), GUID, CROSSROADS, destination, bed)
        route = transport.committed_route(state, CROSSROADS, destination, "Bed",
                                          blue_plan=native_blue.ledger(state)["pending"])
        actor = f"BP_Custom-SavePoint_C {bed}"
        proof = {"destination": destination, "placement": "arrow", "location": [0, 0, 150], "actor": actor}
        game = {"state": "hosting", "map": destination, "native_authored_arrival": proof}
        route.verify_arrival(game)
        duplicate = actor.replace("North-Wing.North-Wing", "South-Wing.South-Wing")
        with self.assertRaises(RuntimeError):
            route.verify_arrival({**game, "native_authored_arrival": {**proof, "actor": duplicate}})
        start = f"PlayerStart {destination}.Shelter:PersistentLevel.PlayerStart_1"
        fallback = {**proof, "actor": start, "placement": "fallback_start"}
        route.verify_arrival({**game, "native_authored_arrival": fallback})
        with self.assertRaises(RuntimeError):
            route.verify_arrival({**game, "native_authored_arrival": {
                **fallback, "actor": start.replace("Shelter.Shelter", "Nearby.Nearby"),
            }})
        persistent = transport.Travel("blue", GUID, CROSSROADS, destination, "Bed", "CampBed_2-Shelter-")
        with self.assertRaises(RuntimeError):
            persistent.verify_arrival({**game, "native_authored_arrival": fallback})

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

    def test_green_options_require_exact_scope_and_stock_faction_ranks(self):
        request = ("a" * 32, transport.GREEN_OPTIONS, SCOPE, CROSSROADS, PAWN)
        fields = (transport.GREEN_OPTIONS + "-reply", "1", request[0], *request[2:], "ready", "1", "4", "2", "0")
        reply = "\t".join(fields) + "\n"
        self.assertEqual(transport.parse_green_options(reply, request),
                         (*native_green.ALWAYS, BOROUGH, SCIENTIST_SHOP, DEAD_BRIDGE, FOREST))
        for invalid in (reply.replace(SCOPE, "f" * 32), reply.replace("\t4\t", "\t7\t"), "\t".join(fields[:-1]) + "\n"):
            with self.assertRaises(RuntimeError):
                transport.parse_green_options(invalid, request)

    def test_green_and_purple_require_the_committed_draw_and_exact_stock_marker(self):
        examples = (
            ("green", native_green, DEAD_BRIDGE, "alternate", "LevelExit_Spawn_BP_C", "LevelExit_Spawn_BP_C_4"),
            ("purple", native_purple, CROSSROADS, "player_start", "PlayerStart", "PlayerStart_2"),
        )
        for kind, module, destination, placement, cls, name in examples:
            with self.subTest(kind=kind):
                state = module.begin(party.load_party(None), GUID, CROSSROADS, destination)
                committed = module.ledger(state)["pending"]
                route = transport.committed_route(state, CROSSROADS, destination, module.ARRIVAL,
                                                  random_plan=(kind, committed))
                self.assertEqual(route.arguments(SCOPE, "generation"),
                                 [SCOPE, CROSSROADS, destination, "Bed", kind, GUID, "generation"])
                prefix = f"{cls} {destination}.{destination.rsplit('/', 1)[-1]}:PersistentLevel."
                proof = {"destination": destination, "placement": placement, "location": [1, 2, 3], "actor": prefix + name}
                game = {"state": "hosting", "map": destination, "native_authored_arrival": proof}
                route.verify_arrival(game)
                with self.assertRaises(RuntimeError):
                    route.verify_arrival({**game, "native_authored_arrival": {**proof, "actor": prefix + name + "9"}})
                self.assertIsNone(transport.committed_route(state, CROSSROADS, destination, module.ARRIVAL,
                                                            random_plan=(kind, {**committed, "guid": "AB" * 16})))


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
        self.bridge.command.side_effect = TimeoutError("delayed native receipt")
        result = await Host.place_resident_scripted_party(self.host, self.bridge, self.roles, self.route)
        self.assertFalse(result["ok"])
        self.assertTrue(result["pending"])
        self.assertEqual(native_red.ledger(self.host.party)["pending"], self.draw)
        self.assertEqual(self.host.checkpoint_native.await_count, 1)
        self.bridge.wait_for.assert_not_awaited()

    async def test_same_map_warp_settles_after_the_party_moves_away_from_the_verified_marker(self):
        self.host.authoritative_pawns.return_value = {
            "host": {"location": [600, 20, 150]}, self.character: {"location": [750, 20, 150]},
        }
        result = await Host.place_resident_scripted_party(self.host, self.bridge, self.roles, self.route)
        self.assertTrue(result["ok"])
        self.assertEqual(native_red.ledger(self.host.party)["spent"][GUID], "arrived")
        self.assertEqual(self.host.checkpoint_native.await_count, 2)
        self.bridge.command.assert_awaited_once()

    async def test_same_map_warp_does_not_commit_against_a_changed_roster(self):
        self.host.travel_party_proof.side_effect = (
            self.roster, self.roster, ("other-driver", self.roster[1], self.roster[2]),
        )
        result = await Host.place_resident_scripted_party(self.host, self.bridge, self.roles, self.route)
        self.assertEqual(result, {"ok": False, "error": "scripted_travel_warp_roster_changed", "pending": True})
        self.assertEqual(native_red.ledger(self.host.party)["spent"][GUID], "committed")
        self.assertEqual(self.host.checkpoint_native.await_count, 1)

    async def test_same_map_preflight_carries_no_committed_generation(self):
        self.bridge.command.return_value = {"ack": {"message": "stock red cube party warp ready"}}
        await transport.preflight_same_map(self.bridge, SCOPE, self.route)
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
        self.host.checked_cube = AsyncMock(side_effect=TimeoutError("delayed stock debit"))
        self.host.switch_zone = AsyncMock()
        result = await Host.resume_blue(self.host, self.bridge, None, recovery=False)
        self.assertEqual(result, {"ok": False, "pending": True, "error": "delayed stock debit"})
        self.assertFalse(self.host.stopping)
        self.assertEqual(native_blue.ledger(self.host.party)["spent"][GUID], "committed")
        self.host.switch_zone.assert_not_awaited()

    async def test_restart_requalifies_a_pending_blue_trip_to_a_mounted_map(self):
        destination = "/ShelterPack/Maps/ServiceRoom"
        bed = "SavePoint_BP_C_0-ServiceRoom-"
        self.host.party = native_blue.begin(party.load_party(None), GUID, LAB_E206, destination, bed)
        party.add_player(self.host.party, "host")
        self.host.allowed_maps = {LAB_E206}
        self.host.native_zones = self.host.resident_native_host = True
        self.host.stopping = self.host.transitioning = self.host.native_checkpoint_unsafe = False
        self.host.resident_bags = SimpleNamespace(pending=False)
        self.host.resume_gold = AsyncMock()
        self.host.resume_blue = Host.resume_blue.__get__(self.host)
        self.host.travel_refusal = Host.travel_refusal.__get__(self.host)
        self.host.blue_route = AsyncMock(return_value=(self.last_game, {"destination": destination, "bed": bed}))
        self.host.checked_cube = AsyncMock(return_value=(self.last_game, {"state": "absent"}))
        self.host.switch_zone = AsyncMock(return_value={"ok": True, "map": destination, "revision": 7})
        self.bridge.resident_transport_requests = Mock(return_value=())
        pawns = {
            "host": {"map": LAB_E206, "location": [0, 0, 0]},
            self.character: {"map": LAB_E206, "location": [2000, 0, 0]},
        }
        self.host.authoritative_pawns.return_value = pawns

        async def qualify(bridge, proposed, roles):
            self.assertIs(bridge, self.bridge)
            self.assertEqual(proposed, destination)
            self.assertEqual(roles, self.roles)
            if self.host.qualify_discovered_destination.await_count == 1:
                return {"ok": False, "error": "guest_destination_package_unavailable",
                        "characters": [self.character]}
            self.host.allowed_maps.add(destination)
            if self.host.qualify_discovered_destination.await_count == 2:
                pawns[self.character]["location"] = [2000, 0, 0]
            return None

        self.host.qualify_discovered_destination = AsyncMock(side_effect=qualify)
        await Host.service_resident_transport(self.host, self.bridge, None)
        self.host.qualify_discovered_destination.assert_not_awaited()

        for expected, error in (
            (1, "guest_destination_package_unavailable"), (2, "travel_blocked"),
        ):
            pawns[self.character]["location"] = [100, 0, 0]
            self.host._resident_transport_retry_at = 0
            await Host.service_resident_transport(self.host, self.bridge, None)
            self.assertEqual(self.host.qualify_discovered_destination.await_count, expected)
            self.assertEqual(self.host.control.event.call_args.kwargs["result"]["error"], error)
            self.assertIsNotNone(native_blue.ledger(self.host.party)["pending"])
            self.assertFalse(self.host.transitioning)
            self.assertFalse(self.host.stopping)
            self.host.checked_cube.assert_not_awaited()
            self.host.switch_zone.assert_not_awaited()

        pawns[self.character]["location"] = [100, 0, 0]
        self.host._resident_transport_retry_at = 0
        await Host.service_resident_transport(self.host, self.bridge, None)
        self.assertEqual(self.host.qualify_discovered_destination.await_count, 3)
        self.host.checked_cube.assert_awaited_once_with(self.bridge, "blue", "debit", GUID)
        self.host.switch_zone.assert_awaited_once_with(
            self.bridge, None, destination, "Bed", self.roles,
            blue_plan=native_blue.ledger(self.host.party)["pending"])
        self.assertFalse(self.host.transitioning)
        self.assertIsNone(self.host._resident_travel_source)

    async def test_lost_gold_debit_reply_recovers_without_stopping_the_host(self):
        self.host.party = native_gold.begin(party.load_party(None), GUID, LAB_E206)
        party.add_player(self.host.party, "host")
        self.host.allowed_maps = {LAB_E206, GOLD_NEXUS}
        self.host.native_zones = self.host.resident_native_host = True
        self.host.stopping = self.host.transitioning = self.host.native_checkpoint_unsafe = False
        self.host._resident_travel_source = None
        self.host.resume_gold = Host.resume_gold.__get__(self.host)
        self.host.resume_blue = AsyncMock()
        self.bridge.resident_transport_requests = Mock(return_value=())
        self.host.checked_cube = AsyncMock(side_effect=(
            TimeoutError("lost stock debit receipt"),
            (self.last_game, {"state": "absent"}),
        ))
        self.host.switch_zone = AsyncMock(return_value={"ok": True, "map": GOLD_NEXUS, "revision": 7})

        result = await self.host.resume_gold(self.bridge, None, recovery=False)
        self.assertEqual(result, {"ok": False, "pending": True, "error": "lost stock debit receipt"})
        self.assertFalse(self.host.stopping)
        self.assertEqual(native_gold.ledger(self.host.party)["spent"][GUID], "committed")
        self.host.switch_zone.assert_not_awaited()

        await Host.service_resident_transport(self.host, self.bridge, None)
        self.assertFalse(self.host.stopping)
        self.assertFalse(self.host.transitioning)
        self.assertIsNone(self.host._resident_travel_source)
        self.assertEqual([entry.args for entry in self.host.checked_cube.await_args_list],
                         [(self.bridge, "gold", "debit", GUID)] * 2)
        self.host.switch_zone.assert_awaited_once_with(
            self.bridge, None, GOLD_NEXUS, native_gold.ARRIVAL, self.roles, gold_guid=GUID)
        self.host.control.event.assert_called_once_with(
            "gold_travel_recovered", guid=GUID, debit="absent", map=GOLD_NEXUS, revision=7)

    async def test_drawn_cubes_retry_the_original_debit_after_a_timeout(self):
        self.host.native_zones = self.host.resident_native_host = True
        for kind, module, destination in (
            ("red", native_red, LAB_E206), ("green", native_green, BOROUGH),
            ("purple", native_purple, CROSSROADS),
        ):
            with self.subTest(cube=kind):
                self.host.party = module.begin(party.new_party(), GUID, LAB_E206, destination)
                self.host.allowed_maps = {LAB_E206, destination}
                self.host.stopping = False
                self.host.switch_zone = AsyncMock(return_value={"ok": True, "map": destination, "revision": 7})
                self.host.checked_cube = AsyncMock(side_effect=(
                    TimeoutError("lost debit receipt"), (self.last_game, {"state": "absent"}),
                ))
                pending = module.ledger(self.host.party)["pending"]
                result = await Host.resume_random_cube(self.host, self.bridge, None, kind, recovery=False)
                self.assertEqual(result, {"ok": False, "pending": True, "error": "lost debit receipt"})
                self.assertFalse(self.host.stopping)
                self.assertIs(module.ledger(self.host.party)["pending"], pending)
                self.host.switch_zone.assert_not_awaited()

                self.assertTrue((await Host.resume_random_cube(self.host, self.bridge, None, kind, recovery=True))["ok"])
                self.host.switch_zone.assert_awaited_once_with(
                    self.bridge, None, destination, module.ARRIVAL, self.roles, random_plan=(kind, pending))
                self.assertEqual([entry.args for entry in self.host.checked_cube.await_args_list],
                                 [(self.bridge, kind, "debit", GUID)] * 2)

    async def test_native_green_qualifies_same_map_before_committing_draw(self):
        self.host.party = party.load_party(None)
        party.add_player(self.host.party, "host")
        self.host.native_zones = self.host.resident_native_host = True
        self.host.allowed_maps = {OBSERVATORY}
        self.host.stopping = self.host.transitioning = False
        self.host.item_travel_pending = Mock(return_value=False)
        pawn = f"Player_FP_C {OBSERVATORY}.Observitory_P:PersistentLevel.Player_FP_C_1"
        self.host.last_game = {**self.last_game, "map": OBSERVATORY, "pawns": {"local": {"name": pawn}}}
        self.host.checked_cube = AsyncMock(return_value=(self.host.last_game, {"state": "present"}))
        self.host.resume_random_cube = AsyncMock(return_value={"ok": True})
        self.bridge.snapshot = Mock(return_value=self.host.last_game)
        self.bridge.command.side_effect = (native_green.candidates({2: 0, 8: 0, 4: 0, 5: 0}),
                                           {"ack": {"message": "stock green cube party warp ready"}})
        intent = native_gold.GoldRequest(12, OBSERVATORY, pawn, GUID, "action_use", (0, 0, 0))
        relay = object()
        self.host.settle_checkpoint_reports = AsyncMock(side_effect=(False, True))
        with patch.object(native_green, "draw", return_value=OBSERVATORY) as draw:
            blocked = await Host.activate_random_cube(self.host, self.bridge, relay, intent, "green")
            self.assertEqual(blocked, {"ok": False, "error": "native_departure_reports_pending"})
            draw.assert_not_called()
            self.host.checkpoint_native.assert_not_awaited()
            result = await Host.activate_random_cube(self.host, self.bridge, relay, intent, "green")
        self.assertTrue(result["ok"])
        self.host.settle_checkpoint_reports.assert_awaited_with(self.bridge, relay, self.roles, kind="green")
        draw.assert_called_once()
        self.assertEqual([entry.args[0] for entry in self.bridge.command.await_args_list],
                         [transport.GREEN_OPTIONS, transport.TRAVEL])
        self.assertEqual(native_green.ledger(self.host.party)["pending"]["destination"], OBSERVATORY)
        self.assertFalse(self.host.transitioning)

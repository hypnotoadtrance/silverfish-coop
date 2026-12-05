from pathlib import Path
from functools import partial
from tempfile import TemporaryDirectory
import time
from types import SimpleNamespace
import unittest
from unittest.mock import AsyncMock, Mock

from tools.silverfish.__main__ import execute, parser
from tools.silverfish import authored_loot, content_paths, native_board_contract, native_map_preflight, native_stock_door, native_stock_switch
from tools.silverfish.authored_routes import AUTHORED_ROUTES, MAPS, ROUTE_MAPS, AuthoredRoute
from tools.silverfish.control import write_json
from tools.silverfish.generate_authored_exit_registry import render, render_wall_routes
from tools.silverfish.service import Host
from tools.silverfish.travel import (
    BEACH, CISTERN, CROSSROADS, DEAD_BRIDGE, EAST_WING, GOLD_NEXUS, NORTHEAST_RAIL, OBSERVATORY, RAIL_YARD,
    RUIN_FIELDS, SCI_TUNNEL, SCIENTIST_SHOP, SLUMS,
)


class NativeAuthoredDispatchTests(unittest.IsolatedAsyncioTestCase):
    def host(self, *, allowed=frozenset({CROSSROADS, CISTERN})):
        host = SimpleNamespace(
            resident_native_host=True, expanded_zones=True, stopping=False, transitioning=False,
            item_travel_pending=Mock(return_value=False), native_checkpoint_unsafe=False,
            last_game={"state": "hosting", "map": CROSSROADS, "native_zone_party_guard": True},
            roles=Mock(return_value={"host": "host"}), allowed_maps=allowed,
            zone_epoch="a" * 32, travel_refusal=Mock(return_value=None),
            switch_zone=AsyncMock(return_value={"ok": True}), map_preflight=None,
            settle_checkpoint_reports=AsyncMock(return_value=True), relay=None,
            observe_host_frame=Mock(), guest_lease_ids=Mock(return_value={}),
        )
        host.qualify_discovered_destination = partial(Host.qualify_discovered_destination, host)
        host.native_request_visit = partial(Host.native_request_visit, host)
        return host

    async def test_exact_stock_door_uses_crossing_ticket_and_current_regroup(self):
        host, bridge = self.host(), SimpleNamespace(command=AsyncMock())
        route, = (route for route in AUTHORED_ROUTES if route.source == CROSSROADS and route.destination == CISTERN)
        result = await Host.travel_authored(host, bridge, None, route, exit_crossing=14)
        self.assertEqual(result, {"ok": True})
        host.travel_refusal.assert_called_once_with(CISTERN, {"host": "host"}, exit_crossing=None)
        host.switch_zone.assert_awaited_once_with(bridge, None, CISTERN, route.entrance, {"host": "host"},
                                               authored_plan=route, recheck_party=True, exit_crossing=14)
        bridge.command.assert_not_awaited()
        self.assertFalse(host.transitioning)
        self.assertIsNone(host._resident_travel_source)

    async def test_door_without_discovery_or_catalog_identity_refuses_before_checkpoint(self):
        host, bridge = self.host(), SimpleNamespace(command=AsyncMock())
        route = AuthoredRoute(CROSSROADS, CISTERN, "new_door", "door", "CustomDoor_1", "-", 0)
        result = await Host.travel_authored(host, bridge, None, route, exit_crossing=14)
        self.assertEqual(result, {"ok": False, "error": "authored_door_destination_unverified"})
        bridge.command.assert_not_awaited()
        host.switch_zone.assert_not_awaited()

    async def test_discovered_door_only_departs_on_a_stock_ticket_and_verified_map(self):
        host = self.host()
        destination = "/Shelter-Pack/Maps/Service-Room"
        route = AuthoredRoute(CROSSROADS, destination, "ServiceHatch", "door", "CustomDoor_1", "-", 7, discovered=True)
        bridge = SimpleNamespace(command=AsyncMock(return_value={"ack": {"message": "map-package:missing"}}),
                                 snapshot=Mock(return_value=None))
        self.assertEqual(await Host.travel_authored(host, bridge, None, route),
                         {"ok": False, "error": "exit_crossing_unavailable"})
        bridge.command.assert_not_awaited()
        self.assertEqual(await Host.travel_authored(host, bridge, None, route, exit_crossing=24),
                         {"ok": False, "error": "destination_package_unavailable"})
        host.switch_zone.assert_not_awaited()
        bridge.command.return_value = {"ack": {"message": "map-package:world"}}
        self.assertEqual(await Host.travel_authored(host, bridge, None, route, exit_crossing=24), {"ok": True})
        host.travel_refusal.assert_called_once_with(destination, {"host": "host"}, exit_crossing=None)
        host.switch_zone.assert_awaited_once_with(bridge, None, destination, "ServiceHatch", {"host": "host"},
                                                authored_plan=route, recheck_party=True, exit_crossing=24)

    def test_hyphenated_map_keeps_the_same_persistent_and_streamed_actor_scope(self):
        area = "/Shelter-Pack/Maps/Service-Room"
        streamed = "/Shelter-Pack/Maps/Lower-Hall_Instance_23"
        persistent_path = f"{area}.Service-Room:PersistentLevel.Actor_C_7"
        streamed_path = f"{streamed}.Lower-Hall:PersistentLevel.Actor_C_7"
        self.assertEqual(content_paths.actor_source_map(persistent_path), area)
        self.assertEqual(content_paths.actor_source_map(f"{area}|{streamed_path}"), area)
        self.assertTrue(native_stock_door.matches_area(f"Actor_C {persistent_path}", area))
        self.assertTrue(native_stock_door.matches_area(f"stream:Actor_C {streamed_path}", area))
        self.assertEqual(native_stock_switch.actor_package(f"Actor_C {streamed_path}"), streamed)
        self.assertTrue(native_board_contract.board_matches_map(f"Actor_C {persistent_path}", area))
        self.assertTrue(native_board_contract.board_matches_map(f"stream:Actor_C {streamed_path}", area))
        runtime_crate = f"LootCrate_Small_BP_C /Game/Test/Test.Test_C runtime:{area}:17|{streamed}.Lower-Hall:PersistentLevel"
        self.assertEqual(authored_loot.crate_area(runtime_crate), area)
        self.assertFalse(native_stock_door.matches_area(f"Actor_C {persistent_path}", CROSSROADS))
        self.assertIsNone(content_paths.actor_source_map(persistent_path.replace(".Service-Room", ".Other-Room")))
        for invalid in ("/Shelter-Pack/../Service-Room", "/Shelter-Pack//Service-Room", area + "?listen"):
            self.assertFalse(native_map_preflight.valid_campaign_package(invalid))

    async def test_discovered_overlap_requires_cooked_map_before_switch(self):
        host = self.host()
        target = "/Game/Maps/StockCompatibleAddition"
        route = AuthoredRoute(CROSSROADS, target, "new_exit", "overlap", "CustomExit_1", "-", 10, discovered=True)
        bridge = SimpleNamespace(command=AsyncMock(return_value={"ack": {"message": "map-package:missing"}}),
                                 snapshot=Mock(return_value=None))
        self.assertEqual(await Host.travel_authored(host, bridge, None, route, exit_crossing=15),
                         {"ok": False, "error": "destination_package_unavailable"})
        host.switch_zone.assert_not_awaited()
        self.assertNotIn(target, host.allowed_maps)
        bridge.command.return_value = {"ack": {"message": "map-package:world"}}
        self.assertEqual(await Host.travel_authored(host, bridge, None, route, exit_crossing=15), {"ok": True})
        self.assertIn(target, host.allowed_maps)
        host.travel_refusal.assert_called_once_with(target, {"host": "host"}, exit_crossing=15)

    def test_native_package_reply_names_the_requested_package_and_ticket(self):
        request = ("a" * 32, "native-map-package", CISTERN, "register")
        raw = f"{native_map_preflight.STOCK_REPLY}\t1\t{request[0]}\t{CISTERN}\tworld\n"
        self.assertEqual(native_map_preflight.parse_stock_reply(raw, request)["ack"]["message"], "map-package:world")
        self.assertEqual(native_map_preflight.parse_stock_reply(raw.replace("\tworld", "\tunavailable"), request)["ack"]["message"],
                         "map-package:unavailable")
        with self.assertRaisesRegex(RuntimeError, "requested stock map package"):
            native_map_preflight.parse_stock_reply(raw.replace(CISTERN, OBSERVATORY), request)



class AuthoredRouteCliTests(unittest.IsolatedAsyncioTestCase):
    async def test_routes_preserve_distinct_pads_and_require_a_fresh_connected_view(self):
        with TemporaryDirectory() as directory:
            path = Path(directory) / "clients" / "scout" / "run" / "status.json"
            path.parent.mkdir(parents=True)
            session = {"active": True, "role": "client", "state": "connected", "updated_unix": time.time(),
                       "zone_epoch": "a" * 32, "gameplay_fresh": True,
                       "game": {"state": "connected", "map": GOLD_NEXUS}}
            write_json(path, session)
            options = parser().parse_args(["--work", directory, "routes", "--profile", "scout"])
            result = await execute(options)
            self.assertTrue(result["live"])
            self.assertEqual(result["zone_epoch"], session["zone_epoch"])
            self.assertEqual(len(result["routes"]), 7)
            pads = [row["actor"] for row in result["routes"] if row["entrance"] == "Nexus_CrossRoads"]
            self.assertEqual(pads, ["Level_Exit_BP_C_178", "Level_Exit_BP_C_181", "Level_Exit_BP_C_182"])

            for changes in ({"gameplay_fresh": False}, {"updated_unix": time.time() - 30},
                            {"game": {"state": "traveling", "map": GOLD_NEXUS}}):
                write_json(path, {**session, **changes})
                suppressed = await execute(options)
                self.assertFalse(suppressed["live"])
                self.assertEqual(suppressed["routes"], [])
                self.assertIsNone(suppressed["zone_epoch"])


class AuthoredRouteTests(unittest.TestCase):
    def test_all_catalog_maps_are_reachable_from_core(self):
        self.assertEqual(len(AUTHORED_ROUTES), 145)
        self.assertEqual(len(MAPS), 54)
        self.assertEqual(ROUTE_MAPS - MAPS, {GOLD_NEXUS})
        self.assertEqual(len({(row.source, row.actor) for row in AUTHORED_ROUTES}), len(AUTHORED_ROUTES))
        reached = {CROSSROADS, DEAD_BRIDGE, OBSERVATORY, CISTERN}
        while True:
            connected = reached | {row.destination for row in AUTHORED_ROUTES if row.source in reached}
            if connected == reached:
                break
            reached = connected
        self.assertEqual(reached, MAPS)

    def test_golden_nexus_has_seven_outbound_stock_pads(self):
        swamp = "/Game/Classes/Maps/Maps_OverWorld/Swamp_01_P"
        pads = [entry for entry in AUTHORED_ROUTES if entry.source == GOLD_NEXUS]
        self.assertFalse(any(entry.destination == GOLD_NEXUS for entry in AUTHORED_ROUTES))
        expected = {
            178: (CROSSROADS, "Nexus_CrossRoads", 278), 179: (NORTHEAST_RAIL, "Nexus_M35", 705),
            180: (swamp, "Nexus_Swamp", 3), 181: (CROSSROADS, "Nexus_CrossRoads", 278),
            182: (CROSSROADS, "Nexus_CrossRoads", 278), 183: (SLUMS, "Nexus_Slums", 287),
            184: (BEACH, "Nexus_Beach", 139),
        }
        self.assertEqual(len(pads), len(expected))
        native, walls = render(), render_wall_routes()
        self.assertIn(f'inline constexpr World GoldNexus_P{{STR("{GOLD_NEXUS}.GoldNexus_P")', native)
        self.assertIn(f'["{GOLD_NEXUS}"] = {{', walls)
        for actor_id, (destination, tag, marker_id) in expected.items():
            actor = f"Level_Exit_BP_C_{actor_id}"
            pad, = [entry for entry in pads if entry.actor == actor]
            self.assertEqual((pad.destination, pad.entrance, pad.arrival_actor, pad.kind, pad.travel_time_step),
                             (destination, tag, f"LevelExit_Spawn_BP_C_{marker_id}", "overlap", 1))
            self.assertIn(f'{{ actor = "{actor}", kind = "overlap", entrance = "{tag}" }}', walls)

    def test_overlaps_preserve_stock_marker_and_clock_step(self):
        route, = (entry for entry in AUTHORED_ROUTES if entry.source == CROSSROADS and entry.destination == RAIL_YARD)
        self.assertEqual((route.kind, route.entrance, route.actor, route.arrival_actor, route.travel_time_step),
                         ("overlap", "Depot_Cross_Rail", "Level_Exit_BP_C_1", "LevelExit_Spawn_BP_C_0", 20))
        self.assertIsNone(route.child)
        self.assertIsNone(route.arrival_child)

    def test_door_preserves_both_exact_child_exports(self):
        route, = (entry for entry in AUTHORED_ROUTES if entry.source == CROSSROADS and entry.destination == CISTERN)
        self.assertEqual((route.kind, route.entrance, route.actor, route.arrival_actor),
                         ("door", "CR_Cstrn", "Dungeon_TransitionDoor_BP_C_1", "Dungeon_TransitionDoor_BP_C_1"))
        self.assertEqual(route.child, "Level_Exit_BP_GEN_VARIABLE_Level_Exit_BP_C_CAT_268")
        self.assertEqual(route.arrival_child, "LevelExit_Spawn_BP_GEN_VARIABLE_LevelExit_Spawn_BP_C_CAT_178")

    def test_stock_gated_doors_and_reverse_routes_preserve_exact_children(self):
        for source, destination, tag, actor_id, arrival_id, child_id, arrival_child_id in (
            (CISTERN, SCI_TUNNEL, "Cistern_Sci", 2, 0, 346, 0),
            (EAST_WING, SCIENTIST_SHOP, "RgIn", 1, 4, 1, 588),
            (RUIN_FIELDS, SCIENTIST_SHOP, "Market_Flood", 2, 2, 191, 5),
        ):
            actor, marker = f"Dungeon_TransitionDoor_BP_C_{actor_id}", f"Dungeon_TransitionDoor_BP_C_{arrival_id}"
            with self.subTest(source=source, tag=tag):
                route, = (entry for entry in AUTHORED_ROUTES if entry.source == source and entry.actor == actor)
                self.assertEqual((route.destination, route.arrival_actor, route.entrance, route.kind),
                                 (destination, marker, tag, "door"))
                self.assertEqual(route.child, f"Level_Exit_BP_GEN_VARIABLE_Level_Exit_BP_C_CAT_{child_id}")
                self.assertEqual(route.arrival_child, f"LevelExit_Spawn_BP_GEN_VARIABLE_LevelExit_Spawn_BP_C_CAT_{arrival_child_id}")
                reverse, = (entry for entry in AUTHORED_ROUTES if entry.source == destination and entry.actor == marker)
                self.assertEqual((reverse.destination, reverse.arrival_actor, reverse.entrance), (source, actor, tag))
                self.assertEqual(reverse.child, f"Level_Exit_BP_GEN_VARIABLE_Level_Exit_BP_C_CAT_{arrival_child_id}")
                self.assertEqual(reverse.arrival_child, f"LevelExit_Spawn_BP_GEN_VARIABLE_LevelExit_Spawn_BP_C_CAT_{child_id}")
                self.assertIsNone(route.arrival_entrance)

    def test_observatory_dock_uses_a_destination_only_tag_override(self):
        dock = "/Game/Classes/Maps/Maps_Dungeons/Tut_Dock_P"
        departing, = (entry for entry in AUTHORED_ROUTES if entry.source == OBSERVATORY and entry.destination == dock)
        returning, = (entry for entry in AUTHORED_ROUTES if entry.source == dock and entry.destination == OBSERVATORY)
        self.assertEqual((departing.entrance, departing.arrival_entrance), ("Obs_Dock", None))
        self.assertEqual((returning.actor, returning.arrival_actor, returning.travel_time_step),
                         ("Level_Exit_BP_C_1", "LevelExit_Spawn_BP_C_213", 10))
        self.assertEqual((returning.entrance, returning.arrival_entrance), ("Obs_Dock", "Obs_Docke"))
        native = render()
        walls = render_wall_routes()
        self.assertIn('Route{detail::Tut_Dock_P, detail::Observitory_P, Mode::overlap,\n'
                      '            STR("Level_Exit_BP_C_1"), STR("Obs_Dock"), STR("LevelExit_Spawn_BP_C_213"), '
                      '10, {}, {}, STR("Obs_Docke")}', native)
        self.assertIn(f'["{dock}"] = {{\n'
                      '        { actor = "Level_Exit_BP_C_1", kind = "overlap", entrance = "Obs_Dock" },', walls)
        self.assertNotIn("Obs_Docke", walls)

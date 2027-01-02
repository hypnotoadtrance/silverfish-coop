import asyncio
from dataclasses import replace
import time
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import ANY, AsyncMock, Mock, call, patch

from tools.silverfish import native_enemy_loot, native_loot, native_map_preflight, native_session_exit, native_world_loot
from tools.silverfish.authored_routes import AUTHORED_ROUTES
from tools.silverfish.link import HostLink
from tools.silverfish.local_bridge import LocalCommandReplyUnavailable
from tools.silverfish.native_roster import RosterEnrollment
from tools.silverfish.runtime import Bridge, MENU, NATIVE_RESIDENT_HOST_STATUS
from tools.silverfish.service import Host

from tools.silverfish.travel import PLAYTEST_MAPS, travel_decision

SOURCE, DESTINATION = sorted(PLAYTEST_MAPS)


def pawn(location=(0, 0, 0), *, zone=SOURCE):
    return {"map": zone, "location": location}


class TravelGateTests(unittest.TestCase):
    def test_guest_cannot_initiate_travel(self):
        decision = travel_decision("guest", SOURCE, DESTINATION, (), {"host": pawn()})
        self.assertEqual(decision, {
            "allowed": False, "blockers": [{"id": "host", "reason": "host_only"}],
        })

    def test_rejects_unknown_maps_and_current_map(self):
        for source, target, reason in (
            ("Unknown", DESTINATION, "unknown_source"),
            (SOURCE, "Unknown", "unknown_destination"),
            (SOURCE, SOURCE, "same_zone"),
        ):
            with self.subTest(reason=reason):
                decision = travel_decision("host", source, target, (), {"host": pawn()})
                self.assertFalse(decision["allowed"])
                self.assertEqual(decision["blockers"], [{"id": "host", "reason": reason}])

    def test_exact_3d_radius_is_inclusive(self):
        positions = {"host": pawn([200, 100, 20]), "guest": pawn([200, 1000, 1220])}
        self.assertEqual(travel_decision("host", SOURCE, DESTINATION, ("host", "guest"), positions), {
            "allowed": True, "blockers": [],
        })
        positions["guest"]["location"][2] += 0.01
        decision = travel_decision("host", SOURCE, DESTINATION, ("guest",), positions)
        self.assertEqual(decision["blockers"], [{"id": "guest", "reason": "too_far"}])

    def test_reports_active_and_in_grace_blockers_in_stable_order(self):
        active_ids = ("z-far", "a-reserved", "b-stale", "c-invalid", "a-reserved")
        positions = {
            "host": pawn(),
            "z-far": pawn((0, 0, 1600)),
            "b-stale": pawn(zone=DESTINATION),
            "c-invalid": pawn([0, 0, float("nan")]),
            "inactive": pawn((0, 0, 3000)),
        }
        self.assertEqual(travel_decision("host", SOURCE, DESTINATION, active_ids, positions), {
            "allowed": False, "blockers": [
                {"id": "a-reserved", "reason": "missing_pawn"},
                {"id": "b-stale", "reason": "wrong_zone"},
                {"id": "c-invalid", "reason": "invalid_position"},
                {"id": "z-far", "reason": "too_far"},
            ],
        })

    def test_requires_valid_host_position_in_source(self):
        self.assertEqual(travel_decision("host", SOURCE, DESTINATION, (), {}), {
            "allowed": False, "blockers": [{"id": "host", "reason": "missing_pawn"}],
        })
        self.assertEqual(travel_decision("host", SOURCE, DESTINATION, (), {"host": pawn(zone=DESTINATION)}), {
            "allowed": False, "blockers": [{"id": "host", "reason": "wrong_zone"}],
        })
        self.assertEqual(travel_decision("host", SOURCE, DESTINATION, (), {"host": pawn((True, 0, 0))}), {
            "allowed": False, "blockers": [{"id": "host", "reason": "invalid_position"}],
        })

    def test_reverse_route_on_the_other_playtest_map(self):
        self.assertTrue(travel_decision("host", DESTINATION, SOURCE, (), {"host": pawn(zone=DESTINATION)})["allowed"])

    def test_approved_same_map_placement_still_enforces_the_party_radius(self):
        positions = {"host": pawn(), "guest": pawn((1500, 0, 0))}
        roles = ("host", "guest")
        self.assertFalse(travel_decision("host", SOURCE, SOURCE, roles, positions)["allowed"])
        self.assertTrue(travel_decision("host", SOURCE, SOURCE, roles, positions,
                                        allow_same_zone=True)["allowed"])
        positions["guest"] = pawn((1501, 0, 0))
        blocked = travel_decision("host", SOURCE, SOURCE, roles, positions, allow_same_zone=True)
        self.assertEqual(blocked["blockers"], [{"id": "guest", "reason": "too_far"}])


class AuthoredCrossingEventTests(unittest.TestCase):
    def test_mounted_campaign_world_can_publish_stock_player_identity(self):
        area = "/CommunityWorld/Maps/Outpost"
        pawn = f"Player_FP_C {area}.Outpost:PersistentLevel.Player_FP_C_1"
        bridge = Bridge(Path("unused"), Mock())
        status = ("schema\t1\nseq\t7\n" f"session\thost\thosting\t{area}\t0\t0\n"
                  f"native-avatar-outfit\t5\t{pawn}\t-\t-\n")
        frame = bridge._parse_status(status)
        self.assertEqual(frame["native_avatar_outfits"]["5"]["pawn"], pawn)
        self.assertIsNone(bridge._parse_status(status.replace(".Outpost:", ".Other:")))
        self.assertIn("Invalid authoritative outfit identity", bridge.status_error)

    def test_unregistered_exit_uses_its_live_route_and_requires_a_crossing_ticket(self):
        route = next(row for row in AUTHORED_ROUTES if row.kind == "overlap")
        fields = ["authored-request", "4", route.source, route.destination, "LiveEntrance_8", "CustomExit_72",
                  "discovered-overlap", "37", "19"]
        pending = ["\t".join(row).encode() for row in (
            fields, fields[:-1], [*fields[:5], route.actor, *fields[6:]],
            [*fields[:3], "/Game/Classes/Maps/../Other", *fields[4:]], [*fields[:7], "2147483648", "19"],
        )]
        bridge = Bridge(Path("unused"), Mock())
        bridge.local_bridge = Mock(input_ready=lambda: bool(pending), read_input=lambda limit: [
            pending.pop(0) for _ in range(min(limit, len(pending)))
        ])
        (sequence, live_route, ticket), = bridge.authored_zone_requests()
        self.assertEqual((sequence, ticket), (4, 19))
        self.assertEqual((live_route.source, live_route.destination, live_route.kind, live_route.discovered),
                         (route.source, route.destination, "overlap", True))
        self.assertEqual((live_route.entrance, live_route.actor, live_route.travel_time_step),
                         ("LiveEntrance_8", "CustomExit_72", 37))

    def test_discovered_door_requires_a_ticket_from_the_native_hook(self):
        door = next(route for route in AUTHORED_ROUTES if route.kind == "door")
        fields = ("authored-request", "5", door.source, door.destination, "BackDoor", "RuntimeDoor_22",
                  "discovered-door", "12")
        with tempfile.TemporaryDirectory() as directory:
            bridge = Bridge(Path(directory), Mock())
            (bridge.directory / "native-authored-exit-events").write_text(
                "\t".join((*fields, "2")) + "\n" + "\t".join(fields) + "\n", encoding="utf-8")
            (sequence, route, ticket), = bridge.authored_zone_requests()
        self.assertEqual((sequence, route.kind, route.discovered, ticket), (5, "door", True, 2))
        self.assertEqual((route.entrance, route.arrival_actor, route.travel_time_step), ("BackDoor", "-", 12))

    def test_exact_stock_exits_carry_a_positive_ticket(self):
        overlap = next(route for route in AUTHORED_ROUTES if route.kind == "overlap")
        door = next(route for route in AUTHORED_ROUTES if route.kind == "door")

        def event(sequence, route, *tail):
            step = "-" if route.travel_time_step is None else str(route.travel_time_step)
            return "\t".join(("authored-request", str(sequence), route.source, route.destination, route.entrance,
                              route.actor, route.kind, step, *tail)) + "\n"

        with tempfile.TemporaryDirectory() as directory:
            bridge = Bridge(Path(directory), Mock())
            (bridge.directory / "native-authored-exit-events").write_text(
                event(1, door) + event(2, overlap) + event(3, overlap, "17") + event(4, door, "18")
                + event(5, overlap, "0") + event(6, overlap, str(2**53)), encoding="utf-8", newline="")
            self.assertEqual(bridge.authored_zone_requests(),
                             [(1, door, None), (2, overlap, None), (3, overlap, 17), (4, door, 18)])
            self.assertEqual(bridge.authored_zone_requests(), [])
            standard = f"request\t7\t{SOURCE}\t{DESTINATION}".encode()
            pending = [event(1, door).strip().encode(), standard, event(3, overlap, "17").strip().encode(),
                       event(4, door, "18").strip().encode()]
            bridge.local_bridge = Mock(input_ready=lambda: bool(pending), read_input=lambda limit: [
                pending.pop(0) for _ in range(min(limit, len(pending)))
            ])
            # Other collectors can drain the native FIFO first without losing either exit type.
            self.assertEqual(bridge.native_crate_inputs(), [])
            self.assertEqual(bridge.native_zone_requests(), [(7, SOURCE, DESTINATION, None)])
            self.assertEqual(bridge.authored_zone_requests(), [(1, door, None), (3, overlap, 17), (4, door, 18)])
            self.assertEqual(bridge.native_zone_requests(), [])
            self.assertEqual(bridge.authored_zone_requests(), [])


class DepartureGateTests(unittest.IsolatedAsyncioTestCase):
    async def test_lost_native_departure_refusal_is_recovered_from_the_host_status(self):
        route = next(route for route in AUTHORED_ROUTES if route.kind == "overlap")
        scope, command_id = "b" * 32, "e" * 32
        for loss in (TimeoutError("lost departure reply"), "unreadable reply"):
            with self.subTest(loss=loss):
                bridge = Bridge(Path("unused"), Mock())
                bridge.process.poll.return_value = None
                bridge.local_bridge = SimpleNamespace(command=AsyncMock(
                    side_effect=loss if isinstance(loss, Exception) else None, return_value=loss))
                refusal = {"id": command_id, "result": "error", "message": "exit_crossing_unavailable"}
                frame = {
                    "sequence": 7, NATIVE_RESIDENT_HOST_STATUS: True, "mode": "host", "state": "hosting",
                    "map": route.source, "save_scope": scope, "ack": refusal,
                }
                bridge.snapshot = Mock(side_effect=(
                    dict(frame, ack=dict(refusal, id="f" * 32)),
                    dict(frame, save_scope="wrong"),
                    dict(frame, map=route.destination),
                    dict(frame, ack=dict(refusal, result="accepted")),
                    frame,
                ))
                with self.assertRaisesRegex(RuntimeError, "^exit_crossing_unavailable$") as recovered:
                    await bridge.command("native-resident-host-travel", scope, route.source, route.destination,
                                         command_id=command_id)
                self.assertNotIsInstance(recovered.exception, LocalCommandReplyUnavailable)
                bridge.local_bridge.command.assert_awaited_once()
                self.assertEqual(bridge.snapshot.call_count, 5)

    async def test_native_departure_receipt_distinguishes_a_lost_ack_from_an_explicit_refusal(self):
        bridge = Bridge(Path("unused"), Mock())
        bridge.local_bridge = SimpleNamespace(command=AsyncMock())
        bridge.wait_for = AsyncMock(side_effect=TimeoutError("no matching host status"))

        def reply(payload, _timeout, *, matching, result):
            ticket, action, scope, *_ = payload.decode().strip().split("\t")
            if not matching:
                ticket = "1" * 32
            return f"native-resident-host-reply\t1\t{ticket}\t{action}\t7\t{result}\t{scope}\texit_crossing_unavailable\n"

        bridge.local_bridge.command.side_effect = lambda payload, timeout: reply(
            payload, timeout, matching=False, result="accepted")
        with self.assertRaises(LocalCommandReplyUnavailable):
            await bridge.command("native-resident-host-travel", "scope", SOURCE, DESTINATION)
        bridge.wait_for.assert_awaited_once()
        bridge.wait_for.reset_mock()

        bridge.local_bridge.command.side_effect = lambda payload, timeout: reply(
            payload, timeout, matching=True, result="error")
        with self.assertRaisesRegex(RuntimeError, "^exit_crossing_unavailable$") as refusal:
            await bridge.command("native-resident-host-travel", "scope", SOURCE, DESTINATION)
        self.assertNotIsInstance(refusal.exception, LocalCommandReplyUnavailable)
        bridge.wait_for.assert_not_awaited()

    def host(self, source, destination):
        host = Host.__new__(Host)
        host.resident_bags = SimpleNamespace(pending={})
        host.world_loot = native_world_loot.Projection()
        host.zone_epoch = "source-visit"
        host.relay = None
        host.guest = None
        host.last_game = self.frame(source, 1, 1500)
        host.last_seen = time.monotonic()
        host.party = {"wipe": None, "pending_spawns": {}}
        host.allowed_maps = frozenset((source, destination))
        host.native_profile = object()
        host.native_guest = False
        host.expanded_zones = True
        host.enrollment = None
        host.world_flush_supported = True
        host.transitioning = host.stopping = False
        host.roles = Mock(return_value={"host": "host", "guest": "scout"})
        host.item_travel_pending = Mock(return_value=False)
        host.control = Mock()
        host.begin_zone_guests = Mock()
        host.flush_native_world = AsyncMock()

        async def checkpoint(_bridge, _candidate=None):
            if host.last_game["map"] != source:
                return 2
            host.last_game = self.frame(source, 2, 1500)
            return 1

        host.checkpoint_native = AsyncMock(side_effect=checkpoint)
        return host

    @staticmethod
    def frame(source, sequence, distance, *, driver="d1", guarded=False):
        guest_controller, guest_pawn = "PlayerControler_FP_C guest-controller", "Player_FP_C guest-pawn"
        return {
            "mode": "host", "state": "hosting", "map": source, "sequence": sequence,
            "server_connection": False, "remote_clients": 1, "native_zone_party_guard": guarded,
            "native_roster": {"state": "qualified", "driver": driver, "count": 1, "connections": [
                {"state": "ready", "id": "c1", "connection": "IpConnection game-guest",
                 "controller": guest_controller, "pawn": guest_pawn},
            ]},
            "pawns": {
                "local": {"name": "host-pawn", "controller": "host-controller", "location": [0, 0, 0], "health": 100},
                "guest": {"name": guest_pawn, "controller": guest_controller,
                          "location": [distance, 0, 0], "health": 100},
            },
        }

    def bridge(self, checkpoint_frame, latest_frame):
        async def wait_for(condition, *, timeout):
            self.assertFalse(condition(checkpoint_frame))
            if latest_frame is None:
                raise TimeoutError
            self.assertTrue(condition(latest_frame))
            return latest_frame

        return Mock(command=AsyncMock(side_effect=AssertionError("Denied travel reached the game bridge")),
                    wait_for=AsyncMock(side_effect=wait_for))

    async def test_overlap_arrival_uses_live_tag_while_door_keeps_its_placed_identity(self):
        overlap = next(route for route in AUTHORED_ROUTES if route.kind == "overlap")
        door = next(route for route in AUTHORED_ROUTES if route.kind == "door")
        for route in (overlap, door):
            host = self.host(route.source, route.destination)
            basename = route.destination.rsplit("/", 1)[-1]
            level = f"{route.destination}.{basename}:PersistentLevel."
            actor = (f"CommunityArrival_C {level}RenamedMarker_5" if route is overlap
                     else f"Dungeon_TransitionDoor_BP_C {level}{route.arrival_actor}")
            proof = {"destination": route.destination, "actor": actor, "placement": "arrow", "location": [1, 2, 3]}
            snapshot = {"state": "hosting", "map": route.destination, "native_authored_arrival": proof}
            bridge = Mock(command=AsyncMock(return_value=snapshot))
            self.assertIs(await host.authored_arrival(bridge, route), snapshot)
            bridge.command.assert_awaited_once_with(
                "native-authored-arrival", route.arrival_entrance or route.entrance, route.kind,
                route.arrival_actor if route is door else "-", timeout=7)
            proof["actor"] = actor.replace(level, "/Game/Other.Other:PersistentLevel.")
            with self.assertRaisesRegex(RuntimeError, "arrival could not be verified"):
                await host.authored_arrival(bridge, route)

    async def test_overlap_arrival_retries_missing_marker_in_a_loading_sublevel(self):
        route = next(route for route in AUTHORED_ROUTES if route.kind == "overlap")
        host = self.host(route.source, route.destination)
        fallback = self.frame(route.destination, 4, 0)
        fallback["native_authored_arrival"] = {
            "destination": route.destination, "actor": "host-pawn",
            "placement": "stock-spawn:entrance-unavailable", "location": [1, 2, 3],
        }
        arrived = self.frame(route.destination, 5, 0)
        arrived["native_authored_arrival"] = {
            "destination": route.destination, "actor": "ModArrival_C /Game/Mod/Streamed.Streamed:PersistentLevel.Marker",
            "placement": "streamed-arrow", "location": [4, 5, 6],
        }
        bridge = Mock(command=AsyncMock(side_effect=(fallback, arrived)))
        self.assertIs(await host.authored_arrival(bridge, route), arrived)
        self.assertEqual(bridge.command.await_count, 2)

    async def test_overlap_arrival_can_keep_verified_stock_spawn_when_tag_is_ambiguous(self):
        route = next(route for route in AUTHORED_ROUTES if route.kind == "overlap")
        host = self.host(route.source, route.destination)
        proof = {"destination": route.destination, "actor": "host-pawn",
                 "placement": "stock-spawn:duplicate-entrance-tag", "location": [1, 2, 3]}
        snapshot = self.frame(route.destination, 4, 0)
        snapshot["native_authored_arrival"] = proof
        bridge = Mock(command=AsyncMock(return_value=snapshot))
        self.assertIs(await host.authored_arrival(bridge, route), snapshot)
        host.control.event.assert_called_once_with("native_authored_arrival_fallback", map=route.destination,
                                                  entrance=route.entrance, reason="duplicate-entrance-tag")
        proof["actor"] = "some-other-pawn"
        with self.assertRaisesRegex(RuntimeError, "arrival could not be verified"):
            await host.authored_arrival(bridge, route)

    async def test_ordinary_and_authored_travel_recheck_positions_after_checkpoint(self):
        route = AUTHORED_ROUTES[0]
        for source, destination, plan in ((SOURCE, DESTINATION, None), (route.source, route.destination, route)):
            with self.subTest(source=source):
                host = self.host(source, destination)
                bridge = self.bridge(self.frame(source, 2, 1500), self.frame(source, 3, 1501))
                if plan:
                    result = await host.travel_authored(bridge, None, plan)
                else:
                    result = await host.travel(bridge, None, destination)
                self.assertEqual(result, {"ok": False, "error": "travel_blocked",
                                          "blockers": [{"id": "scout", "reason": "too_far"}]})
                host.flush_native_world.assert_awaited_once_with(bridge)
                host.checkpoint_native.assert_awaited_once_with(bridge)
                host.begin_zone_guests.assert_not_called()
                bridge.command.assert_not_awaited()
                self.assertFalse(host.transitioning)
                self.assertFalse(host.stopping)

    async def test_a_stock_departure_hold_leaves_the_live_party_on_the_source_map(self):
        route = next(route for route in AUTHORED_ROUTES if route.kind == "overlap")
        for refusal in ("stock_kill_volume_recovery_in_progress", "stock_live_dig_checkpoint_pending"):
            with self.subTest(refusal=refusal):
                host = self.host(route.source, route.destination)
                host.last_game = self.frame(route.source, 1, 1500, guarded=True)
                source = self.frame(route.source, 3, 1500, guarded=True)
                bridge = self.bridge(self.frame(route.source, 2, 1500), source)
                bridge.command.side_effect = None
                bridge.command.return_value = {"sequence": 3, "ack": {"message": refusal}}

                result = await host.travel_authored(bridge, None, route)

                self.assertEqual(result, {"ok": False, "error": refusal})
                self.assertIs(host.last_game, source)
                host.begin_zone_guests.assert_not_called()
                self.assertFalse(host.stopping)
                self.assertFalse(host.transitioning)

    async def test_a_compact_enemy_loot_hold_reads_a_fresh_source_snapshot(self):
        route = next(route for route in AUTHORED_ROUTES if route.kind == "overlap")
        host = self.host(route.source, route.destination)
        host.native_dead_bridge_enemy_loot = True
        host.last_game = self.frame(route.source, 1, 1500, guarded=True)
        checked = self.frame(route.source, 3, 1500, guarded=True)
        fresh = self.frame(route.source, 4, 1500, guarded=True)
        bridge = self.bridge(self.frame(route.source, 2, 1500), checked)
        bridge.command.side_effect = (
            {"sequence": 3, "ack": {"message": native_enemy_loot.PENDING}},
            {"sequence": 4, "ack": {"message": native_enemy_loot.PENDING}},
        )

        async def wait_for(predicate, *, timeout):
            if bridge.wait_for.await_count == 1:
                self.assertTrue(predicate(checked))
                return checked
            self.assertFalse(predicate(checked))
            self.assertFalse(predicate(dict(fresh, map=route.destination)))
            self.assertTrue(predicate(fresh))
            return fresh

        bridge.wait_for.side_effect = wait_for
        with (patch.dict(native_enemy_loot.BY_MAP, {route.source: Mock(actors=["fixture"])}),
              patch.object(native_enemy_loot, "pending", return_value=True),
              patch.object(native_enemy_loot, "observe", new_callable=AsyncMock, return_value=False) as settle):
            result = await host.travel_authored(bridge, None, route)

        self.assertEqual(result, {"ok": False, "error": native_enemy_loot.PENDING})
        settle.assert_awaited_once_with(host, bridge)
        self.assertIs(host.last_game, fresh)
        host.begin_zone_guests.assert_not_called()
        self.assertFalse(host.stopping)

    async def test_crossing_reaches_live_native_guard_when_host_outruns_regroup_radius(self):
        route = next(route for route in AUTHORED_ROUTES if route.kind == "overlap")
        host = self.host(route.source, route.destination)
        host.last_game = self.frame(route.source, 1, 1750, guarded=True)
        bridge = self.bridge(self.frame(route.source, 2, 1500), self.frame(route.source, 3, 1900, guarded=True))
        bridge.command.side_effect = None
        bridge.command.return_value = {"ack": {"message": "exit_crossing_unavailable"}}

        result = await host.travel_authored(bridge, None, route, exit_crossing=17)

        self.assertEqual(result, {"ok": False, "error": "exit_crossing_unavailable"})
        host.flush_native_world.assert_awaited_once_with(bridge)
        host.checkpoint_native.assert_awaited_once_with(bridge)
        bridge.command.assert_awaited_once_with(
            "travel-party", route.destination, route.source, f"{route.travel_time_step or 0}:17", "d1",
            "host-pawn", "host-controller", "c1", "IpConnection game-guest",
            "PlayerControler_FP_C guest-controller", "Player_FP_C guest-pawn")
        host.begin_zone_guests.assert_not_called()
        self.assertFalse(host.transitioning)
        self.assertFalse(host.stopping)

    def resident_crossing(self):
        route = next(route for route in AUTHORED_ROUTES if route.kind == "overlap")
        host = self.host(route.source, route.destination)
        host.native_profile = SimpleNamespace(id="1" * 32)
        host.zone_epoch = "2" * 32
        host.internal_port = 17000
        host.pending_guest_saves = {}
        host.resident_guest_states = {}
        character = "5c862b18-581d-4135-9843-d6f4c47d411d"
        host.roles.return_value = {"host": "host", "guest": character}

        def source(sequence):
            return {**self.frame(route.source, sequence, 400, guarded=True), NATIVE_RESIDENT_HOST_STATUS: True,
                    "save_scope": host.native_profile.id}

        host.last_game = source(1)
        host_slot = "SFCoop_" + "3" * 32
        guest_frame = {"slot": "SFCoop_" + "4" * 32, "map": route.source, "character_id": character}
        host.store = Mock()
        host.store.status.return_value = {
            "revision": 10, "world": {"map": route.source, "native_host_save": {"map": route.source, "slot": host_slot}},
            "characters": [{"character_id": character, "state": {"native_guest_save": guest_frame}}],
        }
        bridge = Mock(command=AsyncMock(), wait_for=AsyncMock())
        arguments = ("native-resident-host-travel", host.native_profile.id, route.source, route.destination,
                     route.entrance, "17", str(route.travel_time_step), host_slot, character, guest_frame["slot"])
        return host, bridge, route, source, guest_frame, arguments

    async def test_departure_services_a_late_report_before_accepting_guest_readiness(self):
        host, bridge, _, _, guest_frame, _ = self.resident_crossing()
        character = guest_frame["character_id"]
        host.native_checkpoint_unsafe = False
        host.native_request_ready = asyncio.Event()
        host.native_requests = asyncio.Queue()
        host.authenticated_guest = Mock(side_effect=lambda peer: ("guest", character) if peer == "peer" else None)
        host.snapshot_for_guest = Mock(return_value={"ok": True})
        transport = HostLink(("127.0.0.1", 17000), Mock(), None)
        offered, applied = asyncio.Event(), asyncio.Event()
        transport.send_gameplay_change = Mock(side_effect=lambda _: offered.set())

        async def apply_pending(_bridge):
            self.assertEqual(host.native_requests.get_nowait(), "guest reload")
            applied.set()

        host.service_guest_native_batch = AsyncMock(side_effect=apply_pending)
        departure = asyncio.create_task(host.settle_checkpoint_reports(bridge, transport, host.roles()))
        self.addAsyncCleanup(self.cancel_departure, departure)
        await asyncio.wait_for(offered.wait(), .5)
        report = host.departure_reports
        epoch, nonce, pending = report.epoch, report.nonce, report.pending
        self.assertFalse(host.transitioning or departure.done())
        ready = {"action": "snapshot", "zone_epoch": epoch, "native_departure_ready": nonce}
        self.assertEqual(host.guest_request("unknown", ready), {"ok": False, "error": "guest_not_active"})
        host.guest_request("peer", dict(ready, zone_epoch="a" * 32))
        host.guest_request("peer", dict(ready, native_departure_ready="b" * 32))
        self.assertEqual(pending, {character})

        host.native_requests.put_nowait("guest reload")
        host.native_request_ready.set()
        await asyncio.wait_for(applied.wait(), .5)
        self.assertFalse(departure.done())
        host.guest_request("peer", ready)
        self.assertTrue(await asyncio.wait_for(departure, .5))
        self.assertIsNone(host.departure_reports)
        host.control.event.assert_called_once_with("native_departure_reports_checked", epoch=epoch, kind="exit",
                                                   awaiting=0, interrupted=False)

    async def test_departure_times_out_with_the_source_intact(self):
        host, bridge, route, _, guest_frame, _ = self.resident_crossing()
        host.native_checkpoint_unsafe = False
        host.native_request_ready = asyncio.Event()
        host.native_requests = asyncio.Queue()
        host.switch_zone = AsyncMock(return_value={"ok": True})
        host.authenticated_guest = Mock(return_value=("guest", guest_frame["character_id"]))
        host.snapshot_for_guest = Mock(return_value={"ok": True})
        transport = HostLink(("127.0.0.1", 17000), Mock(), None)
        offers = []
        transport.send_gameplay_change = Mock(side_effect=lambda _: offers.append(host.departure_reports.nonce))
        with patch("tools.silverfish.service._DEPARTURE_SETTLE_SECONDS", 0.01):
            self.assertEqual(await host.travel_authored(bridge, transport, route, exit_crossing=17),
                             {"ok": False, "error": "native_departure_reports_pending"})
        host.switch_zone.assert_not_awaited()
        self.assertFalse(host.transitioning)
        self.assertIsNone(host.departure_reports)
        host.control.event.assert_called_once_with("native_departure_reports_checked", epoch=host.zone_epoch,
                                                   kind="exit", awaiting=1, interrupted=False)
        retry = asyncio.create_task(host.travel_authored(bridge, transport, route, exit_crossing=17))
        self.addAsyncCleanup(self.cancel_departure, retry)
        await asyncio.sleep(0)
        self.assertNotEqual(offers[0], offers[1])
        ready = {"action": "snapshot", "zone_epoch": host.zone_epoch, "native_departure_ready": offers[0]}
        host.guest_request("peer", ready)
        self.assertEqual(host.departure_reports.pending, {guest_frame["character_id"]})
        host.guest_request("peer", dict(ready, native_departure_ready=offers[1]))
        self.assertEqual(await asyncio.wait_for(retry, .5), {"ok": True})
        host.switch_zone.assert_awaited_once()

    async def test_offline_character_in_grace_does_not_block_a_new_rest(self):
        host, bridge, _, _, guest_frame, _ = self.resident_crossing()
        host.native_checkpoint_unsafe = False
        host.native_request_ready = asyncio.Event()
        host.native_requests = asyncio.Queue()
        host.guest = {"character_id": guest_frame["character_id"], "disconnected": time.monotonic()}
        transport = HostLink(("127.0.0.1", 17000), Mock(), None)
        transport.send_gameplay_change = Mock()
        self.assertTrue(await asyncio.wait_for(host.settle_checkpoint_reports(
            bridge, transport, host.roles(), kind="rest"), .5))
        transport.send_gameplay_change.assert_not_called()

    async def test_stock_exit_requires_new_readiness_after_a_guest_reconnects(self):
        host, bridge, route, _, guest_frame, _ = self.resident_crossing()
        character = guest_frame["character_id"]
        del host.roles
        host.native_checkpoint_unsafe = False
        host.native_request_ready = asyncio.Event()
        host.native_requests = asyncio.Queue()
        host.guest_pawn = "Player_FP_C guest-pawn"
        host.guest = {"guest_id": "peer", "character_id": character, "lease_id": "lease",
                      "entered": True, "disconnected": None}
        host.consume_guest_leave = Mock(return_value=False)
        host.snapshot_for_guest = Mock(return_value={"ok": True})
        host.switch_zone = AsyncMock(return_value={"ok": True})
        transport = HostLink(("127.0.0.1", 17000), Mock(), None)
        offered = asyncio.Event()
        transport.send_gameplay_change = Mock(side_effect=lambda _: offered.set())
        original_roles = host.roles()

        async def start_exit():
            offered.clear()
            departure = asyncio.create_task(host.travel_authored(bridge, transport, route, exit_crossing=17))
            self.addAsyncCleanup(self.cancel_departure, departure)
            await asyncio.wait_for(offered.wait(), .5)
            report = host.departure_reports
            return departure, {"action": "snapshot", "zone_epoch": report.epoch, "native_departure_ready": report.nonce}

        interrupted, old_ready = await start_exit()
        host.disconnected("peer")
        self.assertEqual(host.roles(), original_roles)
        host.guest["disconnected"] = None
        host.guest_request("peer", old_ready)
        self.assertEqual(await asyncio.wait_for(interrupted, .5),
                         {"ok": False, "error": "native_departure_reports_pending"})
        host.switch_zone.assert_not_awaited()
        self.assertFalse(host.transitioning or host.stopping)
        self.assertIsNone(host.departure_reports)

        retry, new_ready = await start_exit()
        host.guest_request("peer", old_ready)
        self.assertNotEqual(new_ready["native_departure_ready"], old_ready["native_departure_ready"])
        self.assertEqual(host.departure_reports.pending, {character})
        host.guest_request("peer", new_ready)
        self.assertEqual(await asyncio.wait_for(retry, .5), {"ok": True})
        host.switch_zone.assert_awaited_once()

    @staticmethod
    async def cancel_departure(task):
        if not task.done():
            task.cancel()
            await asyncio.gather(task, return_exceptions=True)

    async def test_resident_crossing_keeps_source_visit_until_destination_checkpoint(self):
        await self.verify_resident_crossing()

    async def test_resident_crossing_recovers_when_departure_reply_is_lost(self):
        for missing_reply in (LocalCommandReplyUnavailable("receipt lost"), TimeoutError("receipt timed out")):
            with self.subTest(error=type(missing_reply).__name__):
                await self.verify_resident_crossing(missing_reply)

    async def test_resident_crossing_keeps_the_source_after_stock_restores_its_listener(self):
        for lost_reply in (False, True):
            with self.subTest(lost_reply=lost_reply):
                host, bridge, route, source, guest_frame, arguments = self.resident_crossing()
                host.settle_checkpoint_reports = AsyncMock(return_value=True)
                host.reopen_zone_guests = AsyncMock()
                original_visit = host.zone_epoch
                transport = HostLink(("127.0.0.1", 17000), Mock(), None)
                transport.restrict_game_routes({"peer"})
                transport.refresh_game_routes = AsyncMock()
                command_id = None
                message = "zone travel requested"
                restored_reason = "stock_zone_travel_restored_source"

                async def checkpoint(_bridge, *, require_guest_frames):
                    self.assertEqual(require_guest_frames, {guest_frame["character_id"]})
                    host.last_game = source(2)
                    return 10

                async def depart(*args, **options):
                    nonlocal command_id
                    command_id = options.get("command_id")
                    self.assertEqual(args, arguments)
                    self.assertFalse(transport._native_route_permitted("peer"))
                    if lost_reply:
                        raise LocalCommandReplyUnavailable("the reply was lost")
                    return {"sequence": 4, "ack": {"id": command_id, "result": "accepted", "message": message}}

                async def wait_for(predicate, *, timeout):
                    if bridge.wait_for.await_count == 1:
                        self.assertTrue(predicate(source(3)))
                        return source(3)
                    restored = {**source(6), "diagnostic": restored_reason}
                    accepted = {"id": command_id, "result": "accepted", "message": message}
                    self.assertFalse(predicate(source(5)))
                    self.assertFalse(predicate(dict(restored, save_scope="wrong")))
                    self.assertFalse(predicate(dict(restored, native_roster=dict(restored["native_roster"], driver="d2"))))
                    self.assertFalse(predicate(dict(restored, sequence=3)))
                    self.assertFalse(transport._native_route_permitted("peer"))
                    if lost_reply:
                        self.assertFalse(predicate(dict(restored, ack=dict(accepted, id="f" * 32))))
                        self.assertFalse(predicate(dict(restored, ack=dict(accepted, result="error"))))
                        self.assertTrue(predicate(dict(restored, ack=accepted)))
                        # A later bridge command can replace the generic status acknowledgement.
                        restored["sequence"] += 1
                    self.assertTrue(predicate(restored))
                    return restored

                host.checkpoint_native.side_effect = checkpoint
                bridge.command.side_effect = depart
                bridge.wait_for.side_effect = wait_for
                with patch("tools.silverfish.service.verify_loopback_socket"):
                    result = await host.travel_authored(bridge, transport, route, exit_crossing=17)
                self.assertEqual(result, {"ok": False, "error": restored_reason})
                self.assertEqual(host.last_game["map"], route.source)
                self.assertEqual(host.zone_epoch, original_visit)
                self.assertFalse(host.stopping or host.transitioning)
                self.assertTrue(transport._native_route_permitted("peer"))
                host.begin_zone_guests.assert_not_called()
                host.reopen_zone_guests.assert_not_awaited()
                transport.refresh_game_routes.assert_not_awaited()
                host.checkpoint_native.assert_awaited_once()

    async def verify_resident_crossing(self, missing_reply=None):
        host, bridge, route, source, guest_frame, arguments = self.resident_crossing()
        host.expanded_zones = False
        character = guest_frame["character_id"]
        source_visit = host.zone_epoch
        source_pawn = source(1)["pawns"]["guest"]["name"]
        host.enrollment = RosterEnrollment()
        transport = HostLink(("127.0.0.1", 17000), Mock(), None)
        transport.restrict_game_routes({"peer"})
        host.settle_checkpoint_reports = AsyncMock(return_value=True)
        host.begin_zone_guests.side_effect = lambda relay: relay.restrict_game_routes(set())
        area = route.destination
        arrival = {
            **self.frame(area, 5, 0, driver="d2", guarded=True),
            NATIVE_RESIDENT_HOST_STATUS: True, "save_scope": host.native_profile.id, "remote_clients": 0,
            "native_roster": {"state": "qualified", "driver": "d2", "count": 0, "connections": []},
            "native_authored_arrival": {
                "destination": area, "actor": f"LevelExit_Spawn_BP_C {area}.{area.rsplit('/', 1)[-1]}:PersistentLevel.Marker",
                "placement": "arrow", "location": [1, 2, 3],
            },
        }
        del arrival["pawns"]["guest"]

        async def checkpoint(_bridge, _candidate=None, *, require_guest_frames=frozenset()):
            if host.last_game["map"] == route.source:
                self.assertEqual(require_guest_frames, {character})
                host.last_game = source(2)
                return 10
            self.assertEqual(host.snapshot_for_guest("peer", "guest"), {
                "ok": True, "zone_epoch": source_visit, "zone": route.source, "viewer_role": "guest",
                "travel_in_progress": True, "gameplay": {},
            })
            self.assertFalse(transport._native_route_permitted("peer"))
            self.assertNotIn(character, host.pending_guest_saves)
            host.reopen_zone_guests.assert_not_awaited()
            return 11

        async def wait_for(predicate, *, timeout):
            if bridge.wait_for.await_count == 1:
                self.assertFalse(predicate(source(2)))
                self.assertTrue(predicate(source(3)))
                return source(3)
            self.assertFalse(predicate(dict(arrival, save_scope="wrong")))
            if missing_reply:
                self.assertFalse(predicate(source(4)))
                self.assertFalse(predicate(dict(arrival, sequence=3)))
                self.assertFalse(predicate(dict(arrival, native_authored_arrival={})))
                self.assertFalse(predicate(dict(arrival, native_roster=dict(arrival["native_roster"], driver="d1"))))
                self.assertFalse(predicate(dict(arrival, remote_clients=1)))
            else:
                self.assertFalse(predicate(dict(arrival, sequence=4)))
            self.assertTrue(predicate(arrival))
            return arrival

        async def depart(*args, command_id):
            self.assertEqual(args, arguments)
            self.assertRegex(command_id, r"^[0-9a-f]{32}$")
            self.assertFalse(transport._native_route_permitted("peer"))
            host.pending_guest_saves[character] = (source_pawn, {"map": route.source})
            if missing_reply:
                raise missing_reply
            return {"sequence": 4, "ack": {"message": "zone travel requested"}}

        host.checkpoint_native.side_effect = checkpoint
        host.reopen_zone_guests = AsyncMock()
        bridge.wait_for.side_effect = wait_for
        bridge.command.side_effect = depart
        with patch("tools.silverfish.service.verify_loopback_socket"):
            result = await host.travel_authored(bridge, transport, route, exit_crossing=17)

        self.assertEqual(result, {"ok": True, "map": area, "entrance": route.entrance,
                                  "travel_epoch": host.zone_epoch, "revision": 11})
        self.assertNotEqual(host.zone_epoch, source_visit)
        self.assertIsNone(host._resident_travel_source)
        host.reopen_zone_guests.assert_awaited_once_with(
            transport, host.roles(), {"guest": {"map": route.source, "location": [400, 0, 0], "health": 100}},
            committed={character: guest_frame},
        )
        host.flush_native_world.assert_not_awaited()
        bridge.command.assert_awaited_once()
        host.begin_zone_guests.assert_called_once_with(transport)
        self.assertFalse(host.stopping)

    async def test_resident_travel_recovers_immediately_after_falling_back_to_title(self):
        for missing_reply in (None, LocalCommandReplyUnavailable("receipt lost")):
            with self.subTest(missing_reply=bool(missing_reply)):
                await self.verify_resident_crossing_returns_to_title(missing_reply)

    async def verify_resident_crossing_returns_to_title(self, missing_reply):
        host, bridge, route, source, guest_frame, arguments = self.resident_crossing()
        host.settle_checkpoint_reports = AsyncMock(return_value=True)
        host.reopen_zone_guests = AsyncMock()
        title = {"sequence": 5, "map": MENU, "mode": "host", "state": "opening",
                 "server_connection": False, "remote_clients": 0}

        async def checkpoint(_bridge, *, require_guest_frames):
            self.assertEqual(require_guest_frames, {guest_frame["character_id"]})
            host.last_game = source(2)
            return 10

        async def wait_for(predicate, *, timeout):
            if bridge.wait_for.await_count == 1:
                self.assertTrue(predicate(source(3)))
                return source(3)
            self.assertFalse(predicate(dict(title, sequence=3 if missing_reply else 4)))
            self.assertFalse(predicate(dict(title, remote_clients=1)))
            self.assertFalse(predicate(dict(title, map=route.destination)))
            predicate(title)
            self.fail("A confirmed stock title sample should trigger recovery at once")

        host.checkpoint_native.side_effect = checkpoint
        bridge.wait_for.side_effect = wait_for
        bridge.command.return_value = {"sequence": 4, "ack": {"message": "zone travel requested"}}
        bridge.command.side_effect = missing_reply
        bridge.snapshot.return_value = title

        with patch("tools.silverfish.service.verify_loopback_socket") as verify_listener:
            with self.assertRaisesRegex(RuntimeError, "active co-op host returned to the title"):
                await host.travel_authored(bridge, None, route, exit_crossing=17)

        self.assertEqual(host.session_stop_reason, native_session_exit.HOST_RETURNED_TO_TITLE)
        self.assertTrue(host.stopping)
        self.assertFalse(host.transitioning)
        host.checkpoint_native.assert_awaited_once()
        host.reopen_zone_guests.assert_not_awaited()
        verify_listener.assert_not_called()
        bridge.command.assert_awaited_once_with(*arguments, command_id=ANY)
        failure, = [entry.kwargs for entry in host.control.event.call_args_list if entry.args == ("zone_travel_failed",)]
        self.assertEqual((failure["stage"], failure["observed_map"]), ("destination_listener", MENU))

    async def test_destination_roster_wait_stops_when_the_host_returns_to_title(self):
        host, bridge, route, _, guest_frame, _ = self.resident_crossing()
        host.enrollment = RosterEnrollment()
        host.reopen_zone_guests = AsyncMock()
        host.last_game = {**self.frame(route.destination, 5, 0), NATIVE_RESIDENT_HOST_STATUS: True}
        title = {"sequence": 6, "map": MENU, "mode": "idle", "state": "ready",
                 "server_connection": False, "remote_clients": 0}

        async def wait_for(predicate, *, timeout):
            self.assertFalse(predicate(dict(title, sequence=4)))
            predicate(title)
            self.fail("A confirmed stock title sample should end the roster wait")

        bridge.wait_for.side_effect = wait_for
        with self.assertRaisesRegex(RuntimeError, "active co-op host returned to the title"):
            await host.reopen_travel_roster(bridge, None, host.roles(), {}, host.last_game, "d1",
                                            committed={guest_frame["character_id"]: guest_frame})

        self.assertEqual(host.session_stop_reason, native_session_exit.HOST_RETURNED_TO_TITLE)
        self.assertTrue(host.stopping)
        host.reopen_zone_guests.assert_not_awaited()

    async def test_refused_resident_crossing_releases_that_crossing_without_retiring_the_roster(self):
        host, bridge, route, source, guest_frame, arguments = self.resident_crossing()
        host.expanded_zones = False

        async def checkpoint(_bridge, *, require_guest_frames):
            self.assertEqual(require_guest_frames, {guest_frame["character_id"]})
            host.last_game = source(2)
            return 10

        host.checkpoint_native.side_effect = checkpoint
        bridge.authored_zone_requests.return_value = [(1, route, 17)]
        bridge.wait_for.return_value = source(3)
        bridge.command.side_effect = [RuntimeError("exit_crossing_unavailable"), {}]

        await host.service_authored_zone_requests(bridge, None)

        self.assertEqual(bridge.command.await_args_list, [
            call(*arguments, command_id=ANY),
            call("native-resident-host-travel-release", host.native_profile.id, "17", timeout=3),
        ])
        host.begin_zone_guests.assert_not_called()
        self.assertEqual(host.last_game["map"], route.source)
        self.assertFalse(host.stopping)

    async def test_discovered_route_requires_a_native_ticket_and_installed_destination(self):
        route = replace(next(route for route in AUTHORED_ROUTES if route.kind == "overlap"), discovered=True)
        host = self.host(route.source, route.destination)
        host.last_game = self.frame(route.source, 1, 500, guarded=True)
        bridge = Mock(command=AsyncMock(return_value={"ack": {"message": "map-package:missing"}}),
                      snapshot=Mock(return_value=None))
        self.assertEqual(await host.travel_authored(bridge, None, route),
                         {"ok": False, "error": "exit_crossing_unavailable"})
        bridge.command.assert_not_awaited()
        invalid = replace(route, destination="/CustomCampaign/Maps/Arena")
        self.assertEqual(await host.travel_authored(bridge, None, invalid, exit_crossing=17),
                         {"ok": False, "error": "destination_package_unavailable"})
        bridge.command.assert_awaited_once_with("native-map-package", invalid.destination, "register",
                                               timeout=3, skip_if_busy=True)
        host.checkpoint_native.assert_not_awaited()

    async def test_unlisted_world_requires_every_guest_and_matches_current_visit(self):
        route = replace(next(route for route in AUTHORED_ROUTES if route.kind == "overlap"), discovered=True,
                        destination="/Game/Classes/Maps/Custom/Arena")
        for installed in (False, True):
            host = self.host(route.source, route.source)
            host.last_game = self.frame(route.source, 1, 500, guarded=True)
            host.zone_epoch = "source-visit"
            host.roles.return_value = {"host": "host", "guest": "scout", "guest2": "miner"}
            host.travel_refusal = Mock(return_value=None)
            host.switch_zone = AsyncMock(return_value={"ok": True})
            next_frame = self.frame(route.source, 2, 500, guarded=True)
            bridge = Mock(command=AsyncMock(return_value={"ack": {"message": "map-package:world"}}),
                          snapshot=Mock(return_value=next_frame))
            travel = asyncio.create_task(host.travel_authored(bridge, None, route, exit_crossing=17))
            await asyncio.sleep(0)
            preflight = host.map_preflight
            self.assertIsNotNone(preflight)
            self.assertIs(host.last_game, next_frame)
            nonce, package = preflight.offer("scout")
            self.assertEqual(package, route.destination)
            self.assertIsNone(preflight.offer("outsider"))
            preflight.receive("miner", "expired-visit", [nonce, True])
            preflight.receive("scout", host.zone_epoch, [nonce, True])
            await asyncio.sleep(0)
            self.assertFalse(travel.done())
            preflight.receive("miner", host.zone_epoch, [nonce, installed])
            result = await travel
            self.assertIsNone(host.map_preflight)
            if installed:
                self.assertEqual(result, {"ok": True})
                self.assertIn(route.destination, host.allowed_maps)
                host.switch_zone.assert_awaited_once()
            else:
                self.assertEqual(result, {"ok": False, "error": "guest_destination_package_unavailable",
                                          "characters": ["miner"]})
                self.assertNotIn(route.destination, host.allowed_maps)
                host.switch_zone.assert_not_awaited()
                host.checkpoint_native.assert_not_awaited()

    async def test_locked_scripted_travel_cannot_reuse_a_replaced_guest_map_vote(self):
        destination = "/ShelterPack/Maps/ServiceRoom"
        for replaced in (None, "lease", "runtime"):
            with self.subTest(replaced=replaced):
                host = self.host(SOURCE, SOURCE)
                host.transitioning = True
                host.guest_lease_ids = Mock(return_value={"scout": "original"})
                host.native_request_peers = Mock(return_value=("guest1",))
                host.relay = Mock(spec=HostLink, guest_runtime_id=Mock(return_value="original"))
                bridge = Mock(command=AsyncMock(return_value={"ack": {"message": "map-package:world"}}),
                              snapshot=Mock(return_value=None))
                result = asyncio.create_task(host.qualify_discovered_destination(bridge, destination, host.roles()))
                await asyncio.sleep(0)
                preflight = host.map_preflight
                self.assertIsNotNone(preflight)
                host.relay.send_gameplay_change.assert_called_once_with(host.zone_epoch)
                nonce, _ = preflight.offer("scout")
                if replaced == "lease":
                    host.guest_lease_ids.return_value = {"scout": "replacement"}
                elif replaced == "runtime":
                    host.relay.guest_runtime_id.return_value = "replacement"
                preflight.receive("scout", host.zone_epoch, [nonce, True])
                outcome = await result
                if replaced is None:
                    self.assertIsNone(outcome)
                    self.assertIn(destination, host.allowed_maps)
                else:
                    self.assertEqual(outcome, {"ok": False, "error": "travel_source_changed"})
                    self.assertNotIn(destination, host.allowed_maps)
                self.assertIsNone(host.map_preflight)
                self.assertTrue(host.transitioning)

    async def test_timed_out_guest_map_probe_does_not_claim_the_map_is_missing(self):
        host = self.host(SOURCE, SOURCE)
        destination = "/ShelterPack/Maps/ServiceRoom"
        bridge = Mock(command=AsyncMock(return_value={"ack": {"message": "map-package:world"}}),
                      snapshot=Mock(return_value=None))
        with patch.object(native_map_preflight, "_VOTE_WINDOW", .05):
            outcome = await host.qualify_discovered_destination(bridge, destination, host.roles())
        self.assertEqual(outcome, {"ok": False, "error": "guest_destination_package_unconfirmed", "characters": ["scout"]})
        self.assertNotIn(destination, host.allowed_maps)
        self.assertIsNone(host.map_preflight)

    async def test_host_map_probe_retries_without_interrupting_source_actions(self):
        host = self.host(SOURCE, SOURCE)
        host.last_game[NATIVE_RESIDENT_HOST_STATUS] = True
        host.roles.return_value = {"host": "host"}
        destination = "/ShelterPack/Maps/ServiceRoom"
        host.service_guest_native_batch = AsyncMock()
        attempts = 0

        async def probe(*args, **kwargs):
            nonlocal attempts
            attempts += 1
            if attempts == 1:
                return {"ack": {"message": "map-package:unavailable"}}
            host.service_guest_native_batch.assert_awaited_once_with(bridge)
            self.assertIsNone(host.map_preflight)
            self.assertNotIn(destination, host.allowed_maps)
            return {"ack": {"message": "map-package:world"}}

        bridge = Mock(command=AsyncMock(side_effect=probe), snapshot=Mock(return_value=None))
        self.assertIsNone(await host.qualify_discovered_destination(bridge, destination, host.roles()))
        self.assertEqual(attempts, 2)
        self.assertIn(destination, host.allowed_maps)
        host.checkpoint_native.assert_not_awaited()

    async def test_unconfirmed_host_map_probe_refuses_travel_without_a_checkpoint(self):
        host = self.host(SOURCE, SOURCE)
        destination = "/ShelterPack/Maps/ServiceRoom"
        bridge = Mock(command=AsyncMock(return_value={"ack": {"message": "map-package:unavailable"}}),
                      snapshot=Mock(return_value=None))
        with patch.object(native_map_preflight, "_VOTE_WINDOW", .02):
            outcome = await host.qualify_discovered_destination(bridge, destination, host.roles())
        self.assertEqual(outcome, {"ok": False, "error": "destination_package_unconfirmed"})
        self.assertNotIn(destination, host.allowed_maps)
        self.assertIsNone(host.map_preflight)
        host.checkpoint_native.assert_not_awaited()

    async def test_host_map_probe_stops_after_the_source_visit_changes(self):
        host = self.host(SOURCE, SOURCE)
        destination = "/ShelterPack/Maps/ServiceRoom"

        async def probe(*args, **kwargs):
            host.zone_epoch = "new-visit"
            return {"ack": {"message": "map-package:unavailable"}}

        bridge = Mock(command=AsyncMock(side_effect=probe), snapshot=Mock(return_value=None))
        outcome = await host.qualify_discovered_destination(bridge, destination, host.roles())
        self.assertEqual(outcome, {"ok": False, "error": "travel_source_changed"})
        self.assertIsNone(host.map_preflight)
        self.assertNotIn(destination, host.allowed_maps)
        bridge.command.assert_awaited_once()

    async def test_mounted_map_wait_keeps_current_guest_actions_running(self):
        host = self.host(SOURCE, SOURCE)
        host.last_game[NATIVE_RESIDENT_HOST_STATUS] = True
        destination = "/ShelterPack/Maps/ServiceRoom"
        bridge = Mock(command=AsyncMock(return_value={"ack": {"message": "map-package:world"}}),
                      snapshot=Mock(return_value=None))
        serviced = asyncio.Event()
        resume = asyncio.Event()

        async def service_guest(bridge_used):
            self.assertIs(bridge_used, bridge)
            self.assertFalse(host.transitioning)
            self.assertNotIn(destination, host.allowed_maps)
            serviced.set()
            await resume.wait()

        host.service_guest_native_batch = AsyncMock(side_effect=service_guest)
        check = asyncio.create_task(host.qualify_discovered_destination(bridge, destination, host.roles()))
        try:
            await asyncio.wait_for(serviced.wait(), timeout=1)
            preflight = host.map_preflight
            nonce, _ = preflight.offer("scout")
            preflight.receive("scout", host.zone_epoch, [nonce, True])
            self.assertFalse(check.done())
            resume.set()
            self.assertIsNone(await check)
            self.assertIn(destination, host.allowed_maps)
            host.service_guest_native_batch.assert_awaited_once_with(bridge)
        finally:
            if not check.done():
                check.cancel()
                with self.assertRaises(asyncio.CancelledError):
                    await check

    async def test_mounted_map_deadline_does_not_cancel_an_in_progress_action(self):
        preflight = native_map_preflight.Preflight("/ShelterPack/Maps/ServiceRoom", "visit", {"scout"})
        settled = False

        async def finish_action():
            nonlocal settled
            await asyncio.sleep(.03)
            settled = True

        with patch.object(native_map_preflight, "_VOTE_WINDOW", .01):
            self.assertFalse(await preflight.wait(lambda: True, finish_action))
        self.assertTrue(settled)
        self.assertEqual(preflight.pending, {"scout"})
        self.assertFalse(preflight.missing)

    async def test_crossing_cannot_survive_an_application_roster_change(self):
        route = next(route for route in AUTHORED_ROUTES if route.kind == "overlap")
        host = self.host(route.source, route.destination)
        host.last_game = self.frame(route.source, 1, 1750, guarded=True)
        host.roles.side_effect = [{"host": "host", "guest": "scout"}, {"host": "host", "guest": "new-scout"}]
        bridge = self.bridge(self.frame(route.source, 2, 1500), self.frame(route.source, 3, 1900, guarded=True))

        self.assertEqual(await host.travel_authored(bridge, None, route, exit_crossing=17),
                         {"ok": False, "error": "travel_source_changed"})
        bridge.command.assert_not_awaited()

    async def test_rejects_departure_without_fresh_same_world_census(self):
        for latest, error in ((None, "game_snapshot_unavailable"),
                              (self.frame(SOURCE, 3, 500, driver="d2"), "travel_source_changed"),
                              (self.frame(DESTINATION, 3, 500), "travel_source_changed")):
            with self.subTest(error=error, latest=latest):
                host = self.host(SOURCE, DESTINATION)
                bridge = self.bridge(self.frame(SOURCE, 2, 1500), latest)
                self.assertEqual(await host.travel(bridge, None, DESTINATION), {"ok": False, "error": error})
                host.begin_zone_guests.assert_not_called()
                bridge.command.assert_not_awaited()
                self.assertFalse(host.transitioning)
                self.assertFalse(host.stopping)

    async def test_guarded_departure_checks_live_party_before_retiring_and_reopens_after_accept(self):
        route = AUTHORED_ROUTES[0]
        for acknowledgement in ("travel_blocked:1", "zone travel requested"):
            with self.subTest(acknowledgement=acknowledgement):
                host = self.host(route.source, route.destination)
                host.internal_port = 17000
                host.last_game["native_zone_loading_support"] = True
                host.zone_epoch = "source"
                host.crate_publication = native_loot.RollPublication()
                host.public_gameplay = Mock(return_value={})
                host.relay = host.prop_carry_bridge = None
                transport = HostLink(("127.0.0.1", 17000), Mock(), None)
                transport.restrict_game_routes({"old-guest"})
                source = self.frame(route.source, 3, 1500, guarded=True)
                destination = self.frame(route.destination, 4, 0, driver="d2", guarded=True)
                bridge = self.bridge(self.frame(route.source, 2, 1500), source)
                host.authored_arrival = AsyncMock(return_value=destination)

                async def depart(*fields, **options):
                    if fields[0] == "native-zone-loading-start":
                        self.assertEqual(host.snapshot_for_guest("peer", "guest")["loading_zone"], route.destination)
                        self.assertNotIn("zone_fade_from", host.snapshot_for_guest("peer", "guest"))
                        host.checkpoint_native.assert_awaited_once_with(bridge)
                        self.assertTrue(transport._native_route_permitted("old-guest"))
                        return {"native_zone_loading_cover": route.destination, "native_zone_loading_cue": {
                            "destination": route.destination, "seat": "host", "dispatched": True,
                        }}
                    if fields[0] == "native-zone-loading-clear":
                        self.assertNotIn("loading_zone", host.snapshot_for_guest("peer", "guest"))
                        return {}
                    self.assertEqual(fields, ("travel-party", route.destination, route.source,
                                              str(route.travel_time_step or 0), "d1", "host-pawn", "host-controller",
                                              "c1", "IpConnection game-guest", "PlayerControler_FP_C guest-controller",
                                              "Player_FP_C guest-pawn"))
                    self.assertFalse(transport._native_route_permitted("old-guest"))
                    host.begin_zone_guests.assert_not_called()
                    return {"ack": {"message": acknowledgement}}

                async def wait_for(condition, *, timeout):
                    if bridge.wait_for.await_count == 1:
                        self.assertTrue(condition(source))
                        return source
                    self.assertTrue(condition(destination))
                    return destination

                def retire(active_transport):
                    self.assertFalse(active_transport._native_route_permitted("old-guest"))
                    active_transport.restrict_game_routes(set())

                async def reopen(active_transport, roles, _prior):
                    self.assertFalse(active_transport._native_route_permitted("old-guest"))
                    self.assertEqual(roles, {"host": "host", "guest": "scout"})
                    active_transport.restrict_game_routes({"old-guest"})

                bridge.command.side_effect = depart
                bridge.wait_for.side_effect = wait_for
                host.begin_zone_guests.side_effect = retire
                host.reopen_zone_guests = AsyncMock(side_effect=reopen)
                with (patch("tools.silverfish.service.verify_loopback_socket"),
                      patch("tools.silverfish.service.asyncio.sleep", new_callable=AsyncMock) as fade):
                    result = await host.travel_authored(bridge, transport, route)
                fade.assert_awaited_once_with(1)
                self.assertEqual(bridge.command.await_args_list[0],
                                 call("native-zone-loading-start", route.destination, timeout=2))
                self.assertEqual(bridge.command.await_args_list[-1],
                                 call("native-zone-loading-clear", route.destination, timeout=2))
                host.control.event.assert_any_call("zone_transition_presentation", destination=route.destination,
                                                   seat="host", cue=True, covered=True)
                self.assertTrue(transport._native_route_permitted("old-guest"))
                snapshot = host.snapshot_for_guest("peer", "guest")
                if acknowledgement == "zone travel requested":
                    self.assertEqual(snapshot["zone_fade_from"], route.source)
                else:
                    self.assertNotIn("zone_fade_from", snapshot)
                self.assertFalse(transport._native_route_permitted("other-guest"))
                self.assertFalse(host.transitioning)
                self.assertFalse(host.stopping)
                if acknowledgement == "zone travel requested":
                    self.assertTrue(result["ok"])
                    self.assertEqual(result["map"], route.destination)
                    self.assertIs(host.last_game, destination)
                    self.assertEqual(result["revision"], 2)
                    host.begin_zone_guests.assert_called_once_with(transport)
                    host.reopen_zone_guests.assert_awaited_once()
                else:
                    self.assertEqual(result, {"ok": False, "error": "travel_blocked",
                                              "blockers": [{"id": "scout", "reason": "too_far"}]})
                    host.begin_zone_guests.assert_not_called()
                    host.reopen_zone_guests.assert_not_awaited()

    async def test_observatory_travel_waits_for_the_new_empty_roster_before_guest_reservation(self):
        for arrival_has_pawn in (True, False):
            with self.subTest(arrival_has_pawn=arrival_has_pawn):
                await self.verify_observatory_roster_settles(arrival_has_pawn)

    async def verify_observatory_roster_settles(self, arrival_has_pawn):
        route = next(route for route in AUTHORED_ROUTES
                     if route.source.endswith("/Observitory_P") and route.destination.endswith("/CrossRoads_P"))
        host = self.host(route.source, route.destination)
        host.internal_port = 17000
        host.guest = {"guest_id": "old-guest", "character_id": "scout"}
        host.enrollment = RosterEnrollment()
        host.saved_native_guest = Mock(return_value=None)
        host.begin_zone_guests.side_effect = lambda _transport: host.enrollment.begin_travel()
        source = self.frame(route.source, 3, 1500, guarded=True)
        host.enrollment.observe(source)
        listener = self.frame(route.destination, 5, 0, driver="d2", guarded=True)
        listener["remote_clients"] = 0
        listener["native_roster"].update(count=0, connections=[])
        arrival = {**listener, "sequence": 4, "native_roster": {"state": "unavailable"},
                   "native_authored_arrival": {"actor": route.arrival_actor}}
        if not arrival_has_pawn:
            arrival["pawns"] = {}
        old_driver = {**listener, "native_roster": {**listener["native_roster"], "driver": "d1"}}
        other_pawn = {**listener, "pawns": {"local": {"name": "another-host"}}}
        missing_pawn = {**listener, "pawns": {}}
        foreign_connection = self.frame(route.destination, 5, 0, driver="d2", guarded=True)
        transport = HostLink(("127.0.0.1", 17000), Mock(), None)
        transport.restrict_game_routes({"old-guest"})
        bridge = Mock(command=AsyncMock(return_value={"ack": {"message": "zone travel requested"}}))
        host.authored_arrival = AsyncMock(return_value=arrival)

        async def wait_for(condition, *, timeout):
            if bridge.wait_for.await_count == 1:
                self.assertTrue(condition(source))
                return source
            if bridge.wait_for.await_count == 2:
                self.assertTrue(condition(arrival))
                return arrival
            self.assertFalse(transport._native_route_permitted("old-guest"))
            self.assertIsNone(host.enrollment.pending)
            for premature in (source, arrival, old_driver, missing_pawn, foreign_connection):
                self.assertFalse(condition(premature), premature)
            if arrival_has_pawn:
                self.assertFalse(condition(other_pawn))
            self.assertTrue(condition(listener))
            return listener

        async def refresh():
            self.assertFalse(transport._native_route_permitted("old-guest"))
            self.assertIs(host.last_game, listener)

        bridge.wait_for = AsyncMock(side_effect=wait_for)
        transport.refresh_game_routes = AsyncMock(side_effect=refresh)
        with patch("tools.silverfish.service.verify_loopback_socket") as verify_listener:
            result = await host.travel_authored(bridge, transport, route)

        self.assertTrue(result["ok"], result)
        self.assertFalse(host.stopping)
        self.assertIs(host.last_game, listener)
        self.assertEqual(host.awaiting_zone_guest, "scout")
        reservation = host.enrollment.pending
        self.assertEqual((reservation.guest_id, reservation.character_id, reservation.driver),
                         ("old-guest", "scout", "d2"))
        verify_listener.assert_called_once_with(bridge.process.pid, 17000)
        transport.refresh_game_routes.assert_awaited_once()
        self.assertTrue(transport._native_route_permitted("old-guest"))
        self.assertFalse(transport._native_route_permitted("other-guest"))
        host.control.event.assert_any_call("zone_travel_ready", source=route.source, destination=route.destination,
                                           entrance=route.entrance, epoch=result["travel_epoch"], revision=2,
                                           authored_arrival=arrival["native_authored_arrival"])

    async def test_guarded_departure_rejects_unattributed_native_connection(self):
        host = self.host(SOURCE, DESTINATION)
        snapshot = self.frame(SOURCE, 3, 100, guarded=True)
        snapshot["remote_clients"] = snapshot["native_roster"]["count"] = 2
        snapshot["native_roster"]["connections"].append({
            "state": "joining", "id": "c2", "connection": "IpConnection unknown",
            "controller": None, "pawn": None,
        })
        bridge = self.bridge(self.frame(SOURCE, 2, 1500), snapshot)
        self.assertEqual(await host.travel(bridge, None, DESTINATION),
                         {"ok": False, "error": "native_roster_unavailable"})
        host.begin_zone_guests.assert_not_called()
        bridge.command.assert_not_awaited()

    async def test_refused_authored_request_releases_its_source_without_requiring_a_ready_scope(self):
        route = AUTHORED_ROUTES[0]
        for current, expected_release in ((route.source, True), (route.destination, False)):
            with self.subTest(current=current):
                host = self.host(route.source, route.destination)
                host.next_zone_heartbeat = float("inf")
                host.matrix_supported = False
                host.last_game = self.frame(current, 3, 100, guarded=True)
                host.travel_authored = AsyncMock(return_value={"ok": False, "error": "native_roster_unavailable"})
                bridge = Mock(command=AsyncMock(side_effect=RuntimeError("The source scope disappeared")),
                              native_rest_requests=Mock(return_value=()),
                              authored_zone_requests=Mock(return_value=((1, route, None),)),
                              native_cube_requests=Mock(return_value=()),
                              native_zone_requests=Mock(return_value=()))
                await host.service_native_zones(bridge, None, time.monotonic())
                if expected_release:
                    bridge.command.assert_awaited_once_with("native-exit-release", route.source, timeout=3)
                else:
                    bridge.command.assert_not_awaited()
                self.assertFalse(host.stopping)


if __name__ == "__main__":
    unittest.main()

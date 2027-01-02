import asyncio
import contextlib
from contextlib import asynccontextmanager
from copy import deepcopy
import json
from pathlib import Path
from tempfile import TemporaryDirectory
from types import SimpleNamespace
import unittest
from unittest.mock import ANY, AsyncMock, Mock, call, patch
import uuid

from tools.silverfish import (
    gameplay_snapshot, guest_request_scope, guest_weapon_profiles, interaction_timing, native_flashlight, native_guest_weapon,
    native_loot, native_pickup_audio,
    native_player_avatar, native_resident_placed_pickup, native_stock_door, native_stock_quest_journal, native_world_loot,
    runtime, service,
)
from tools.silverfish.authored_loot import full_name
from tools.silverfish.join_admission import JoinRefused
from tools.silverfish.local_bridge import LocalBridge
from tools.silverfish.multi_host import MultiHost
from tools.silverfish.travel import CROSSROADS, OBSERVATORY, PLAYTEST_MAPS


BASELINE_REQUEST = {"action": "snapshot", gameplay_snapshot.BASE: "",
                    gameplay_snapshot.FIELD_UPDATES: gameplay_snapshot.DEVICE_STATE_LEVEL}


class SessionInputSchedulingTests(unittest.IsolatedAsyncioTestCase):
    def guest(self, request):
        control = Mock()
        transport = SimpleNamespace(address=("127.0.0.1", 7777), request=request, session_end=None, connected=True)
        bridge = Mock()
        bridge.native_prop_carry_inputs.return_value = []
        client = service.Client(control, transport, {"character_id": "guest"}, bridge)
        self.addAsyncCleanup(client.cancel_gameplay_snapshot)
        return client

    async def test_guest_utility_clears_recover_after_a_lost_snapshot_without_an_early_retry(self):
        avatar = native_player_avatar
        light = native_flashlight
        epoch = "a" * 32
        pawn = f"Player_FP_C {OBSERVATORY}.Observitory_P:PersistentLevel.Player_FP_C_3"
        helmet = "/Game/Classes/Armor_Items/Helm_TacLight.Helm_TacLight_C"
        transform = "@0.00@0.00@0.00@0.00@0.00@0.00@1.00@1.00@1.00"
        meshes = (f"/Game/Assets/StaticMeshes/Mesh_Props/PropActor_Meshes/{name}.{name}"
                  for name in ("SM_Item_Lighter_Flip_01", "SM_Item_Lighter_Flip_Lid_01"))
        lighter = "|".join("s@" + mesh + transform for mesh in meshes) + "~closed"
        capability = {avatar.KEY: {"lighter_modes": {}, "visor_players": []}, light.GUEST_SUPPORT: True}
        host = SimpleNamespace(
            authenticated_guest=lambda _: ("guest", "guest"), stopping=False, departure_reports=None,
            map_preflight=None, zone_epoch=epoch, native_guest=True, transitioning=False,
            native_recipients=lambda: {"guest": {"connected": True, "pawn": pawn}}, last_seen=10.,
            resident_native_host=False, party={"players": {"guest": {"downed": False}}},
            last_game={avatar.KEY: {"3": {"pawn": pawn, "head": helmet, "weapon": lighter}},
                       light.GUEST_AUTHORITY: {"3": {"pawn": pawn, "profile": None}}},
            guest_avatar_lighters={}, guest_avatar_visors={}, guest_flashlights={},
            gameplay_snapshots=gameplay_snapshot.HostSnapshots(),
            snapshot_for_guest=lambda *_: {"ok": True, "zone": OBSERVATORY, "zone_epoch": epoch, "gameplay": capability},
        )

        clears = {avatar.GUEST_LIGHTER: "-", avatar.GUEST_VISOR: "-", light.GUEST_SOURCE: None}
        lost_clear = False

        async def submit(payload, *, timeout):
            nonlocal lost_clear
            if not lost_clear and all(key in payload and payload[key] == value for key, value in clears.items()):
                lost_clear = True
                raise service.link.LinkError("transport_unavailable")
            return service.Host.guest_request(host, "peer", payload)

        request = AsyncMock(side_effect=submit)
        client = self.guest(request)
        client.zone_epoch, client.expected_zone = epoch, OBSERVATORY
        client.last_game = {"state": "connected", "map": OBSERVATORY, "pawns": {"local": {"name": pawn}}}
        client.gameplay = capability
        local = {avatar.LOCAL_LIGHTER: "lit", avatar.LOCAL_VISOR: helmet,
                 light.GUEST_SOURCE: {"pawn": pawn, "sample": [8, 1, True]}}
        client.last_game.update(local)
        now = 10.
        with patch.object(service, "time", SimpleNamespace(monotonic=lambda: now)):
            await client.refresh_gameplay(project=False)
            self.assertTrue(all((host.guest_avatar_lighters, host.guest_avatar_visors, host.guest_flashlights)))
            for field in local:
                del client.last_game[field]
            now = 10.1
            await client.refresh_gameplay(project=False)
            self.assertTrue(lost_clear)
            self.assertTrue(all((host.guest_avatar_lighters, host.guest_avatar_visors, host.guest_flashlights)))

            now = 10.3
            await client.refresh_gameplay(project=False)
            self.assertEqual(request.await_count, 2)

            now = 10.61
            await client.refresh_gameplay(project=False)
            sent = request.await_args.args[0]
            self.assertEqual({field: sent.get(field, "missing") for field in clears}, clears)
            self.assertFalse(any((host.guest_avatar_lighters, host.guest_avatar_visors, host.guest_flashlights)))

            # A replacement report stops the clear for that utility immediately.
            now = 10.7
            client.last_game[avatar.LOCAL_VISOR] = helmet
            await client.refresh_gameplay(project=False)
            self.assertEqual(request.await_args.args[0][avatar.GUEST_VISOR], helmet)
            self.assertIn(pawn, host.guest_avatar_visors)

            now = 11.7
            host.last_seen = now
            await client.refresh_gameplay(project=False)
            sent = request.await_args.args[0]
            self.assertEqual(sent[avatar.GUEST_VISOR], helmet)
            self.assertFalse({avatar.GUEST_LIGHTER, light.GUEST_SOURCE} & sent.keys())

    async def test_join_mounted_map_keeps_admission_until_registry_confirms_package(self):
        area = "/CommunityPack/Maps/Shelter"
        changes = (
            (("unavailable", "world"), None, False),
            (("missing",), "host_map_unavailable", False),
            (("world",), "host_unavailable", True),
        )
        for statuses, reason, disconnected in changes:
            with self.subTest(statuses=statuses, disconnected=disconnected):
                client = self.guest(AsyncMock())
                client.invite.update(guest_id="peer", credential="secret", game_build="build")
                client.transport.runtime_id = None
                client.transport.game_access = True
                client.transport.disconnect = AsyncMock()
                client.dynamic_maps = True
                replies = iter(statuses)

                async def probe(*args, **kwargs):
                    if disconnected:
                        client.transport.game_access = False
                    return {"ack": {"message": f"map-package:{next(replies)}"}}

                client.bridge.command = AsyncMock(side_effect=probe)
                admission = {"accepted": True, "session_id": "a" * 32, "zone_epoch": "b" * 32,
                             "character_id": "guest", "zone": area}
                with patch.object(service, "open_admission", AsyncMock(return_value=admission)):
                    if reason is None:
                        self.assertEqual(await client.connect(), admission)
                        self.assertIn(area, client.allowed_maps)
                        self.assertEqual(client.expected_zone, area)
                        client.transport.disconnect.assert_not_awaited()
                    else:
                        with self.assertRaises(JoinRefused) as refused:
                            await client.connect()
                        self.assertEqual(refused.exception.reason, reason)
                        self.assertNotIn(area, client.allowed_maps)
                        client.transport.disconnect.assert_awaited_once()
                        client.control.event.assert_called_once_with("guest_map_preflight_refused", package=area, reason=reason)
                self.assertEqual(client.bridge.command.await_count, len(statuses))

        client = self.guest(AsyncMock())
        client.invite.update(guest_id="peer", credential="secret", game_build="build")
        client.transport.runtime_id = None
        client.transport.game_access = True
        client.transport.disconnect = AsyncMock()
        client.dynamic_maps = True
        with (patch.object(service, "open_admission", AsyncMock(return_value=admission)),
              patch.object(service.native_map_preflight, "wait_for_package", AsyncMock(return_value=None))):
            with self.assertRaises(JoinRefused) as refused:
                await client.connect()
        self.assertEqual(refused.exception.reason, "host_map_unconfirmed")
        self.assertNotIn(area, client.allowed_maps)
        client.transport.disconnect.assert_awaited_once()

    async def test_guest_reconnect_surfaces_mounted_map_refusals_without_retrying_admission(self):
        destination = "/CommunityPack/Maps/Shelter"
        for verdict, reason in ((False, "host_map_unavailable"), (None, "host_map_unconfirmed")):
            with self.subTest(verdict=verdict):
                client = self.guest(AsyncMock())
                client.invite.update(guest_id="peer", credential="secret", game_build="build")
                client.host_session, client.zone_epoch, client.expected_zone = "a" * 32, "b" * 32, OBSERVATORY
                client.game_visit = (client.host_session, client.zone_epoch, OBSERVATORY)
                client.transport.connected = False
                client.transport.runtime_id = None
                client.transport.game_access = True
                client.transport.disconnect = AsyncMock()
                client.dynamic_maps = True
                client.bridge.process.poll.return_value = None
                client.bridge.snapshot.return_value = {"state": "disconnected", "map": OBSERVATORY}
                client.service_requests = AsyncMock()
                client.guest_inventory_bootstrap.sync = AsyncMock(
                    side_effect=AssertionError("A refused map must end reconnect before gameplay resumes"))
                admission = {"accepted": True, "resumed": True, "session_id": client.host_session,
                             "zone_epoch": "c" * 32, "character_id": "guest", "zone": destination}
                with (patch.object(service, "open_admission", AsyncMock(return_value=admission)) as check,
                      patch.object(service.native_map_preflight, "wait_for_package", AsyncMock(return_value=verdict))):
                    with self.assertRaises(JoinRefused) as refused:
                        await client.run_session()
                self.assertEqual(refused.exception.reason, reason)
                check.assert_awaited_once()
                client.transport.disconnect.assert_awaited_once()
                self.assertEqual(client.expected_zone, OBSERVATORY)
                self.assertNotIn(destination, client.allowed_maps)

    async def test_guest_worker_failure_does_not_interrupt_session_or_leave_cleanup(self):
        client = self.guest(AsyncMock())
        client.bridge = runtime.Bridge(Path("unused"), None)
        client.bridge.local_bridge = SimpleNamespace(avatar_pose_available=False, local_prop_pose_available=True)
        worker_failed, stream_done, session_continued = (asyncio.Event() for _ in range(3))
        client.run_stock_interactions = AsyncMock()
        client.run_weapon_cues = AsyncMock()

        async def fail_world_loot():
            worker_failed.set()
            raise RuntimeError("world loot projection stopped")

        async def keep_streaming():
            try:
                await asyncio.Event().wait()
            finally:
                stream_done.set()

        async def finish_session(*, pause_exit):
            await worker_failed.wait()
            await asyncio.sleep(0)
            client.control.event.assert_called_once_with(
                "guest_worker_failed", worker="world-loot", retain_fault=True, error_type="RuntimeError", faults_truncated=False,
                faults=[{"type": "RuntimeError", "source": Path(__file__).name, "function": "fail_world_loot", "line": ANY}])
            session_continued.set()
            client.session_stop_reason = "guest_left"

        client.run_world_loot = fail_world_loot
        client.run_session = finish_session
        client.prop_carry.stream_local_poses = keep_streaming
        client.prop_carry.close = Mock(side_effect=lambda: self.assertTrue(stream_done.is_set()))
        client.guest_personal_actions.close = AsyncMock()
        client.guest_ui.close = AsyncMock()
        await asyncio.wait_for(client.run(), 1)

        self.assertTrue(session_continued.is_set())
        self.assertEqual(client.session_stop_reason, "guest_left")
        client.guest_personal_actions.close.assert_awaited_once()
        client.guest_ui.close.assert_awaited_once()
        client.prop_carry.close.assert_called_once()

    async def test_guest_release_still_cleans_up_later_views_if_a_close_fails(self):
        client = self.guest(AsyncMock())
        client.bridge = runtime.Bridge(Path("unused"), None)
        client.run_session = AsyncMock()
        client.guest_personal_actions.close = AsyncMock(side_effect=RuntimeError("pending stock report failed"))
        client.guest_inventory_bootstrap.close = AsyncMock()
        client.guest_ui.close = AsyncMock()
        client.prop_carry.close = Mock()
        with self.assertRaisesRegex(RuntimeError, "pending stock report failed"):
            await client.run()

        client.guest_inventory_bootstrap.close.assert_awaited_once()
        client.guest_ui.close.assert_awaited_once()
        client.prop_carry.close.assert_called_once()

    async def test_guest_departure_snapshot_waits_until_personal_outcomes_have_replied(self):
        session, epoch, nonce = "a" * 32, "b" * 32, "c" * 32
        pawn = "Player_FP_C guest"
        offered = {"ok": True, "gameplay": {"players": {}}, "zone": OBSERVATORY, "zone_epoch": epoch,
                   "native_departure_offer": nonce}
        settled = {key: value for key, value in offered.items() if key != "native_departure_offer"}
        client = self.guest(AsyncMock(side_effect=(offered, settled)))
        client.host_session, client.zone_epoch, client.expected_zone = session, epoch, OBSERVATORY
        client.transport.connected = client.transport.game_access = True
        client.last_game = {"state": "connected", "map": OBSERVATORY, "pawns": {"local": {"name": pawn}}}
        client.bridge.resident_personal_input_pending.return_value = False
        await client.refresh_gameplay(project=False)
        self.assertEqual(client.departure_offer, (epoch, nonce))
        client.guest_personal_actions.pending.append("reload waiting for receipt")
        client.acknowledge_departure_reports(True)
        self.assertIsNone(client.snapshot_request)
        client.guest_personal_actions.pending.clear()

        client.acknowledge_departure_reports(True)
        self.assertIsNotNone(client.snapshot_request)
        await client.refresh_gameplay(project=False)
        snapshot = client.transport.request.await_args.args[0]
        self.assertEqual((snapshot["zone_epoch"], snapshot["native_departure_ready"]), (epoch, nonce))
        self.assertIsNone(client.departure_offer)
        self.assertIsNone(client.departure_ready)

    async def test_cooked_meals_retry_in_order_without_holding_inventory_or_snapshot_work(self):
        action = service.native_guest_consumable.COOKED_MEAL
        session, epoch, pawn = "a" * 32, "b" * 32, "Player_FP_C guest"
        stock_inputs = [f"{action}\t{serial}\t{OBSERVATORY}\t{pawn}\t{food},0,0,0,0\n".encode()
                        for serial, food in ((2, 7), (1, 20), (1, 20))]
        attempts = asyncio.Queue()
        send_first, retry_first, send_second, old_snapshot_started = (asyncio.Event() for _ in range(4))
        inventory_started = asyncio.Event()
        snapshot_count = 0
        meal_count = 0

        async def request(payload, *, timeout):
            nonlocal meal_count, snapshot_count
            if payload["action"] == "snapshot":
                snapshot_count += 1
                if snapshot_count == 1:
                    old_snapshot_started.set()
                    await asyncio.Future()
                return {"ok": True, "gameplay": {"players": {}}, "zone": OBSERVATORY, "zone_epoch": epoch}
            self.assertEqual(payload["action"], action)
            meal_count += 1
            attempts.put_nowait(payload)
            if meal_count == 1:
                await send_first.wait()
                raise ConnectionError("meal reply lost")
            await (retry_first if meal_count == 2 else send_second).wait()
            return {"ok": True, "cooked_meal": {"food": 75}}

        async def inventory(*_args, **_kwargs):
            inventory_started.set()

        client = self.guest(AsyncMock(side_effect=request))
        client.host_session, client.zone_epoch, client.expected_zone = session, epoch, OBSERVATORY
        client.transport.connected = client.transport.game_access = True
        client.last_game = {"state": "connected", "map": OBSERVATORY, "pawns": {"local": {"name": pawn}}}
        client.bridge.input_namespace = uuid.NAMESPACE_OID
        client.bridge.native_cooked_meals.side_effect = [stock_inputs, *([[]] * 8)]
        client.bridge.native_inventory_view_requests.return_value = [(1, "open", OBSERVATORY, pawn)]
        client.service_inventory_view = AsyncMock(side_effect=inventory)
        meals = client.cooked_meals
        self.addAsyncCleanup(meals.close)

        self.assertTrue(await meals.sync(client, True))
        first = await asyncio.wait_for(attempts.get(), .5)
        self.assertEqual(first["target"], f"{epoch}@20,0,0,0,0")
        self.assertEqual(first["operation_id"], uuid.uuid5(uuid.NAMESPACE_OID, f"{session}:{epoch}:{action}:1").hex)
        await client.refresh_gameplay(project=False, wait=False)
        await asyncio.wait_for(old_snapshot_started.wait(), .5)
        obsolete = client.snapshot_request
        await client.poll_stock_inventory(True)
        await asyncio.wait_for(inventory_started.wait(), .5)
        await client.cancel_stock_inventory()
        self.assertFalse(meals.request.done())

        send_first.set()
        self.assertTrue((await asyncio.wait((meals.request,), timeout=.5))[0])
        self.assertTrue(await meals.sync(client, True))
        self.assertTrue(attempts.empty())
        meals.retry_after = 0.0
        self.assertTrue(await meals.sync(client, True))
        self.assertEqual(await asyncio.wait_for(attempts.get(), .5), first)
        retry_first.set()
        self.assertTrue((await asyncio.wait((meals.request,), timeout=.5))[0])
        self.assertTrue(await meals.sync(client, True))
        self.assertTrue(obsolete.cancelled())
        self.assertEqual((await asyncio.wait_for(attempts.get(), .5))["target"], f"{epoch}@7,0,0,0,0")

        send_second.set()
        self.assertTrue((await asyncio.wait((meals.request,), timeout=.5))[0])
        self.assertTrue(await meals.sync(client, True))
        self.assertEqual(client.next_snapshot, 0)
        await client.refresh_gameplay(project=False)
        self.assertFalse(await meals.sync(client, True))
        self.assertEqual((meal_count, snapshot_count), (3, 2))

    async def test_cooked_meal_disconnect_preserves_retry_and_a_new_visit_cancels_it(self):
        action = service.native_guest_consumable.COOKED_MEAL
        epoch, pawn = "a" * 32, "Player_FP_C guest"
        raw = f"{action}\t1\t{OBSERVATORY}\t{pawn}\t20,0,0,0,0\n".encode()
        attempts = asyncio.Queue()

        async def request(payload, *, timeout):
            attempts.put_nowait(payload)
            await asyncio.Future()

        client = self.guest(AsyncMock(side_effect=request))
        client.host_session, client.zone_epoch, client.expected_zone = "session", epoch, OBSERVATORY
        client.transport.connected = client.transport.game_access = True
        client.last_game = {"state": "connected", "map": OBSERVATORY, "pawns": {"local": {"name": pawn}}}
        client.bridge.input_namespace = uuid.NAMESPACE_OID
        client.bridge.native_cooked_meals.side_effect = [[raw], [raw], []]
        meals = client.cooked_meals
        self.addAsyncCleanup(meals.close)
        self.assertTrue(await meals.sync(client, True))
        first = await asyncio.wait_for(attempts.get(), .5)
        initial = meals.request
        client.transport.connected = False
        self.assertTrue(await meals.sync(client, False))
        self.assertTrue(initial.cancelled())
        client.transport.connected = True
        self.assertTrue(await meals.sync(client, True))
        self.assertEqual(await asyncio.wait_for(attempts.get(), .5), first)
        retry = meals.request
        client.zone_epoch = "b" * 32
        self.assertFalse(await meals.sync(client, True))
        self.assertTrue(retry.cancelled())
        self.assertTrue(attempts.empty())

    async def test_settled_cooked_meal_does_not_change_the_next_visits_snapshot_schedule(self):
        action = service.native_guest_consumable.COOKED_MEAL
        epoch, pawn = "a" * 32, "Player_FP_C guest"
        raw = f"{action}\t1\t{OBSERVATORY}\t{pawn}\t20,0,0,0,0\n".encode()
        client = self.guest(AsyncMock(return_value={"ok": True, "cooked_meal": {"food": 75}}))
        client.host_session, client.zone_epoch, client.expected_zone = "session", epoch, OBSERVATORY
        client.transport.connected = client.transport.game_access = True
        client.last_game = {"state": "connected", "map": OBSERVATORY, "pawns": {"local": {"name": pawn}}}
        client.bridge.input_namespace = uuid.NAMESPACE_OID
        client.bridge.native_cooked_meals.side_effect = [[raw], []]
        meals = client.cooked_meals
        self.addAsyncCleanup(meals.close)
        self.assertTrue(await meals.sync(client, True))
        await asyncio.wait_for(meals.request, .5)

        async def cancel_then_travel():
            await asyncio.sleep(0)
            client.zone_epoch = "b" * 32
            client.next_snapshot = 42.0

        with patch.object(client, "cancel_gameplay_snapshot", AsyncMock(side_effect=cancel_then_travel)):
            self.assertTrue(await meals.sync(client, True))
        self.assertEqual(client.next_snapshot, 42.0)
        self.assertFalse(await meals.sync(client, True))

    async def test_container_lockpick_feedback_uses_the_local_stock_result_once(self):
        for hinged, unlocked, error in ((False, True, None), (False, False, None),
                                        (False, True, ValueError("interaction_refused")),
                                        (False, False, TimeoutError()), (True, True, None)):
            with self.subTest(hinged=hinged, unlocked=unlocked, error=type(error).__name__):
                client = self.guest(AsyncMock())
                area = CROSSROADS if hinged else OBSERVATORY
                crate = full_name(area, "Door_Wood_04_BP_C_1719" if hinged else "LootLocker_Small_BP_C_0")
                epoch, pawn, guid = "a" * 32, "Player_FP_C guest", "B" * 32
                scope = ("c" * 32, epoch, area, pawn)
                client.stock_interaction_scope = Mock(return_value=scope)
                client.bridge.input_namespace = uuid.NAMESPACE_OID
                client.bridge.command = AsyncMock(return_value={"ack": {"message": "stock alert"}})
                report_started, release = asyncio.Event(), asyncio.Event()

                async def settle(*_args):
                    report_started.set()
                    await release.wait()
                    if error is not None:
                        raise error
                    return {native_loot.LOCKPICK_RESULT: {"map": area, "crate": crate, "guid": guid,
                                                          "locked": not unlocked, "remaining": 1}}

                client.gameplay_action = AsyncMock(side_effect=settle)
                fields = ("loot-lockpick", area, crate, pawn, "1", guid, str(int(unlocked)), "2", "1")
                client.last_game = {native_loot.LOCKPICK_INPUTS: [native_loot.parse_lockpick(fields)]}
                inputs = [("\t".join(fields) + "\n").encode("ascii")]
                command = "native-stock-door-lockpick-feedback" if hinged else "native-loot-lockpick-feedback"
                feedback = "picked" if unlocked else "broken"
                task = asyncio.create_task(client.service_lockpick_results(scope, inputs))
                try:
                    await asyncio.wait_for(report_started.wait(), .5)
                    if hinged:
                        client.bridge.command.assert_not_awaited()
                    else:
                        client.bridge.command.assert_awaited_once_with(
                            command, crate, feedback, timeout=1, update_status=False)
                    self.assertEqual(client.pending_lockpick_unlocks, {1: crate} if unlocked and not hinged else {})
                finally:
                    release.set()
                    await asyncio.wait_for(task, .5)

                await client.service_lockpick_results(scope, inputs)
                client.bridge.command.assert_awaited_once_with(command, crate, feedback, timeout=1, update_status=False)
                client.gameplay_action.assert_awaited_once_with(native_loot.LOCKPICK, ANY, "@".join(
                    (epoch, crate, guid, str(int(unlocked)), "2", "1")))
                expected = {crate: False} if unlocked and not hinged and error is None else None
                self.assertEqual(client.gameplay.get(native_loot.VEHICLE_LOCKS), expected)
                self.assertFalse(client.pending_lockpick_unlocks)

    async def test_lockpick_feedback_and_reports_hold_only_their_own_crates_and_cancel_on_travel(self):
        for travel in (False, True):
            with self.subTest(travel=travel):
                client = self.guest(AsyncMock())
                area, pawn, guid = OBSERVATORY, "Player_FP_C guest", "A" * 32
                first = full_name(area, "LootLocker_Small_BP_C_0")
                second = next(crate for crate in native_loot.CRATES if crate != first
                              and native_loot.lockable_container(crate, area))
                other = native_loot.default_crate(area)
                epoch = "b" * 32
                scope = ("c" * 32, epoch, area, pawn)
                client.host_session, client.zone_epoch = scope[:2]
                client.stock_interaction_scope = Mock(return_value=scope)
                client.last_game = {"state": "connected", "map": area, "pawns": {"local": {"name": pawn}}}
                client.invite["native_loot_input"] = True
                client.bridge.input_namespace = uuid.NAMESPACE_OID
                feedback_started, release_feedback, feedback_cancelled = (asyncio.Event() for _ in range(3))

                async def feedback(action, crate, outcome, **kwargs):
                    self.assertEqual((action, outcome), ("native-loot-lockpick-feedback", "picked"))
                    if crate == second:
                        feedback_started.set()
                        try:
                            await release_feedback.wait()
                        except asyncio.CancelledError:
                            feedback_cancelled.set()
                            raise
                    return {"ack": {"message": "stock alert"}}

                client.bridge.command = AsyncMock(side_effect=feedback)
                client.prop_carry.poll_local_edges = Mock()

                def input_row(*fields):
                    return ("\t".join(fields) + "\n").encode("ascii")

                crate_inputs = [input_row("loot-lockpick", area, first, pawn, "1", guid, "1", "2", "1")]
                pickup_inputs = []
                client.bridge.stock_interaction_ready.side_effect = lambda *, crates: bool(
                    crate_inputs if crates else pickup_inputs)

                def take(inputs):
                    result = inputs.copy()
                    inputs.clear()
                    return result

                client.bridge.native_crate_inputs.side_effect = lambda: take(crate_inputs)
                client.bridge.interactions.side_effect = lambda: take(pickup_inputs)
                reports, opened = asyncio.Queue(), asyncio.Queue()
                release = {crate: asyncio.Event() for crate in (first, second)}
                pickup_sent, crate_report_sent, cancelled = (asyncio.Event() for _ in range(3))
                pickup = f"loose:{area}.Observitory_P:PersistentLevel.Item_Test_C_1"

                async def handle(action, operation, target, **_kwargs):
                    if action == service.native_loose_pickup.CLAIM:
                        self.assertEqual((operation, target), ("pick-up", pickup))
                        pickup_sent.set()
                        return {}
                    if action == service.native_crate_outcome.REPORT:
                        outcome = service.native_crate_outcome.decode_report(target, area)
                        self.assertEqual((outcome["crate"], outcome["epoch"]), (other, epoch))
                        crate_report_sent.set()
                        return {"native_loot_roll": service.native_crate_outcome.observed_roll(
                            other, area, client.invite["character_id"], operation, outcome)}
                    self.assertEqual(action, native_loot.LOCKPICK)
                    crate = target.split("@")[1]
                    reports.put_nowait(crate)
                    try:
                        await release[crate].wait()
                    except asyncio.CancelledError:
                        cancelled.set()
                        raise
                    return {native_loot.LOCKPICK_RESULT: {"map": area, "crate": crate, "guid": guid, "locked": False}}

                open_stock_crate = client.open_stock_crate

                async def open_crate(visit, operation, crate, sequence, outcome):
                    result = await open_stock_crate(visit, operation, crate, sequence, outcome) if crate == other else {}
                    opened.put_nowait((visit, crate, sequence))
                    return result

                client.gameplay_action = AsyncMock(side_effect=handle)
                client.open_stock_crate = AsyncMock(side_effect=open_crate)
                workers = [asyncio.create_task(run()) for run in (client.run_stock_crates, client.run_stock_interactions)]
                try:
                    self.assertEqual(await asyncio.wait_for(reports.get(), .5), first)
                    inline_result = (f"native-loot-outcome-reply\t1\t5\tconnected\t{area}\t{other}\t5\taccepted\trolled\n"
                                     "loot-traits\t0\tnone\t0\n").encode("ascii")
                    crate_inputs.extend((input_row("loot-crate-open", area, first, pawn, "2"),
                                         input_row("loot-lockpick", area, second, pawn, "3", guid, "1", "1", "1"),
                                         input_row("loot-crate-open", area, second, pawn, "4"),
                                         input_row("loot-crate-open", area, other, pawn, "5") + inline_result))
                    pickup_inputs.append(("pick-up", pickup))
                    await asyncio.wait_for(feedback_started.wait(), .5)
                    self.assertEqual(await asyncio.wait_for(opened.get(), .5), (scope, other, 5))
                    self.assertTrue(crate_report_sent.is_set())
                    await asyncio.wait_for(pickup_sent.wait(), .5)
                    self.assertTrue(reports.empty())
                    self.assertTrue(opened.empty())
                    self.assertEqual(client.pending_lockpick_unlocks, {1: first, 3: second})
                    self.assertEqual(client.bridge.command.await_count, 2)

                    if travel:
                        next_scope = (scope[0], "d" * 32, area, pawn)
                        client.stock_interaction_scope.return_value = next_scope
                        client.zone_epoch = next_scope[1]
                        await asyncio.wait_for(cancelled.wait(), .5)
                        await asyncio.wait_for(feedback_cancelled.wait(), .5)
                        crate_inputs.append(input_row("loot-crate-open", area, first, pawn, "6"))
                        self.assertEqual(await asyncio.wait_for(opened.get(), .5), (next_scope, first, 6))
                        self.assertTrue(reports.empty())
                        self.assertTrue(opened.empty())
                        self.assertFalse(client.pending_lockpick_unlocks)
                    else:
                        release[first].set()
                        self.assertEqual(await asyncio.wait_for(opened.get(), .5), (scope, first, 2))
                        self.assertTrue(reports.empty())
                        self.assertTrue(opened.empty())
                        release_feedback.set()
                        self.assertEqual(await asyncio.wait_for(reports.get(), .5), second)
                        release[second].set()
                        self.assertEqual(await asyncio.wait_for(opened.get(), .5), (scope, second, 4))
                        self.assertFalse(client.pending_lockpick_unlocks)
                finally:
                    for worker in workers:
                        worker.cancel()
                    await asyncio.gather(*workers, return_exceptions=True)

    async def test_reload_input_is_collected_while_a_shot_waits(self):
        for visit_changed in (False, True):
            with self.subTest(visit_changed=visit_changed):
                client = self.guest(AsyncMock())
                pawn, guid = "Player_FP_C guest", "a" * 32
                visit = ("session", "visit", OBSERVATORY, pawn)
                frame = {"state": "connected", "map": OBSERVATORY,
                         "pawns": {"local": {"name": pawn}},
                         "native_guest_primary_scope": {"map": OBSERVATORY, "pawn": pawn, "guid": guid}}
                edge = {"map": OBSERVATORY, "pawn": pawn, "guid": guid, "sequence": 3, "captured_ms": 1000}
                client.stock_interaction_scope = lambda: visit
                client.bridge.snapshot.return_value = frame
                shooting, release, captured = asyncio.Event(), asyncio.Event(), asyncio.Event()
                dispatches = []

                def take_reload(area, local_pawn):
                    if shooting.is_set() and not release.is_set() and not captured.is_set():
                        self.assertEqual((area, local_pawn), (OBSERVATORY, pawn))
                        captured.set()
                        return edge
                    return None

                async def primary(active, game):
                    if shooting.is_set():
                        client.stopping = True
                    else:
                        shooting.set()
                        await release.wait()

                async def reload(active, game):
                    if intent := game.get("native_guest_reload_intent"):
                        self.assertTrue(active)
                        dispatches.append(intent)
                        client.last_reload_intent = intent["sequence"]

                client.bridge.take_guest_reload_input.side_effect = take_reload
                client.service_primary_input = primary
                client.service_reload_input = reload
                lane = asyncio.create_task(client.run_stock_combat_inputs())
                try:
                    await asyncio.wait_for(captured.wait(), .5)
                    self.assertEqual(dispatches, [])
                    if visit_changed:
                        visit = ("session", "next-visit", OBSERVATORY, pawn)
                    release.set()
                    await asyncio.wait_for(lane, .5)
                    self.assertEqual(dispatches, [] if visit_changed else [edge])
                finally:
                    if not lane.done():
                        lane.cancel()
                        await asyncio.gather(lane, return_exceptions=True)

    async def test_reload_wake_collects_the_next_edge_while_the_first_request_is_pending(self):
        client = self.guest(AsyncMock())
        pawn, guid = "Player_FP_C guest", "a" * 32
        visit = ("session", "visit", OBSERVATORY, pawn)
        client.last_game = {
            "state": "connected", "map": OBSERVATORY, "pawns": {"local": {"name": pawn}},
            service.NATIVE_RESIDENT_GUEST_STATUS: True,
            "native_guest_equipment_selection": {"map": OBSERVATORY, "pawn": pawn, "guid": guid},
        }
        client.stock_interaction_scope = lambda: visit
        client.bridge.snapshot.return_value = client.last_game
        client.bridge.resident_personal_input_pending.return_value = False
        client.guest_personal_actions.pending = []
        notified, polling = asyncio.Event(), asyncio.Event()
        captured = asyncio.Queue()
        dispatched = asyncio.Queue()
        completed = asyncio.Event()
        inbox = []

        def take_reload(area, local_pawn):
            if not inbox:
                return None
            self.assertEqual((area, local_pawn), (OBSERVATORY, pawn))
            intent = inbox.pop(0)
            captured.put_nowait(intent["sequence"])
            return intent

        async def wait_for_event(ready, timeout):
            if ready is notified:
                polling.set()
            # Exercise only the event path. A broken wake cannot pass by polling.
            await ready.wait()
            ready.clear()

        async def reload(active, game):
            if intent := game.get("native_guest_reload_intent"):
                self.assertTrue(active)
                sequence = intent["sequence"]
                client.last_reload_intent = sequence
                dispatched.put_nowait(sequence)
                if sequence == 1:
                    await completed.wait()

        client.bridge.take_guest_reload_input.side_effect = take_reload
        client.wait_stock_input = wait_for_event
        client.service_reload_input = reload
        lane = asyncio.create_task(client.run_stock_combat_inputs(notified))
        try:
            await asyncio.wait_for(polling.wait(), .5)
            for sequence in (1, 2):
                inbox.append({"map": OBSERVATORY, "pawn": pawn, "guid": guid, "sequence": sequence})
                notified.set()
                self.assertEqual(await asyncio.wait_for(captured.get(), .5), sequence)
                if sequence == 1:
                    self.assertEqual(await asyncio.wait_for(dispatched.get(), .5), 1)
            self.assertTrue(dispatched.empty())
            completed.set()
            self.assertEqual(await asyncio.wait_for(dispatched.get(), .5), 2)
        finally:
            lane.cancel()
            await asyncio.gather(lane, return_exceptions=True)

    async def test_native_reload_projects_only_on_the_visit_that_requested_it(self):
        session, epoch, character = "a" * 32, "b" * 32, uuid.UUID(hex="c" * 32)
        pawn, guid, stack = "Player_FP_C guest", "D" * 32, "E" * 32
        ammo = guest_weapon_profiles.NINE_MM_BALL.item_path
        alternate = guest_weapon_profiles.NINE_MM_AP.item_path
        old_guid, old_row = "F" * 32, "(Ammo=7)"
        for left_visit, switched in ((True, False), (False, False), (False, True)):
            with self.subTest(left_visit=left_visit, switched=switched):
                edge = {"map": OBSERVATORY, "pawn": pawn, "guid": guid, "sequence": 3, "barrel": "primary"}
                weapon = {"map": OBSERVATORY, "guid": guid, "status": "equipped", "before": 7, "after": 8,
                          "reserve_before": 9, "reserve_after": 8, "transfer": f"same@{ammo}@{stack},9,8"}
                target = f"{guid}@{epoch}@same-ammo"
                projection = (ammo, "primary", "1", "7", "8", "9", "8", f"{stack},9,8")
                if switched:
                    edge["ammo_class"] = alternate
                    weapon.update(before=0, reserve_after=1,
                                  transfer=f"switch@{alternate}@{stack},9,1@{ammo}@7@{old_guid}@{old_row}")
                    target = f"{guid}@{epoch}@primary@{alternate}"
                    projection = (alternate, "primary", "1", "0", "8", "9", "1", f"{stack},9,1",
                                  ammo, "7", old_guid, old_row)
                requested = asyncio.Event()
                reply_available = asyncio.Event()

                async def request(payload, **_options):
                    self.assertEqual((payload["action"], payload["target"]),
                                     (native_guest_weapon.RELOAD, target))
                    requested.set()
                    await reply_available.wait()
                    return {"ok": True, "native_guest_weapon": weapon.copy()}

                client = self.guest(AsyncMock(side_effect=request))
                client.invite["character_id"] = str(character)
                client.transport.connected = client.transport.game_access = True
                client.host_session, client.zone_epoch, client.expected_zone = session, epoch, OBSERVATORY
                client.last_game = {"state": "connected", "map": OBSERVATORY, "pawns": {"local": {"name": pawn}},
                                    "save_scope": character.hex,
                                    runtime.NATIVE_RESIDENT_GUEST_STATUS: True, "native_guest_reload_intent": edge,
                                    "native_guest_equipment_selection": dict(edge, sequence=1)}
                client.guest_inventory_bootstrap.hydrated = client.guest_inventory_bootstrap.visit(client)
                client.gameplay = {"native_equipped_weapon": {"guid": guid, "kind": "rusty-pistol"}}
                client.bridge.input_namespace = uuid.NAMESPACE_OID
                operation = uuid.uuid5(uuid.NAMESPACE_OID, f"{session}:{epoch}:{pawn}:reload:3").hex
                proof = {"operation": operation, "guid": guid, "revision": 1, "rounds": 8,
                         "reserve": weapon["reserve_after"], "clip": None}
                client.bridge.command = AsyncMock(return_value={native_guest_weapon.RELOAD_PROJECTION: proof})
                worker = asyncio.create_task(client.service_reload_input(True))
                try:
                    await asyncio.wait_for(requested.wait(), .5)
                    if left_visit:
                        client.zone_epoch = "f" * 32
                    reply_available.set()
                    await asyncio.wait_for(worker, .5)
                finally:
                    if not worker.done():
                        worker.cancel()
                        await asyncio.gather(worker, return_exceptions=True)
                if left_visit:
                    client.bridge.command.assert_not_awaited()
                else:
                    client.bridge.command.assert_awaited_once_with(
                        native_guest_weapon.RELOAD_PROJECT, OBSERVATORY, session, epoch, character.hex, pawn,
                        operation, guid, *projection, timeout=1.5, update_status=False)

    async def test_local_reload_receipt_loss_retries_without_requesting_more_ammo(self):
        session, epoch, character = "a" * 32, "b" * 32, uuid.UUID(hex="c" * 32)
        pawn, guid, stack = "Player_FP_C guest", "D" * 32, "E" * 32
        ammo = guest_weapon_profiles.NINE_MM_BALL.item_path
        operation = "f" * 32
        weapon = {"map": OBSERVATORY, "guid": guid, "status": "equipped", "before": 7, "after": 8,
                  "reserve_before": 9, "reserve_after": 8, "transfer": f"same@{ammo}@{stack},9,8"}
        for outcome in ("lost", "moved", "refused"):
            with self.subTest(outcome=outcome):
                request = AsyncMock(return_value={"ok": True, "native_guest_weapon": weapon})
                client = self.guest(request)
                client.invite["character_id"] = str(character)
                client.transport.connected = client.transport.game_access = True
                client.host_session, client.zone_epoch, client.expected_zone = session, epoch, OBSERVATORY
                client.last_game = {"state": "connected", "map": OBSERVATORY, "pawns": {"local": {"name": pawn}},
                                    "save_scope": character.hex, runtime.NATIVE_RESIDENT_GUEST_STATUS: True}
                client.guest_inventory_bootstrap.hydrated = client.guest_inventory_bootstrap.visit(client)
                proof = {"operation": operation, "guid": guid, "revision": 1, "rounds": 8, "reserve": 8, "clip": None}

                async def lose_reply(*args, **options):
                    if client.bridge.command.await_count == 1:
                        if outcome == "refused":
                            raise RuntimeError("guest_reload_projection_weapon_changed")
                        if outcome == "moved":
                            client.zone_epoch = "1" * 32
                        raise TimeoutError("the game applied the ammo change but its reply was lost")
                    return {native_guest_weapon.RELOAD_PROJECTION: proof}

                client.bridge.command = AsyncMock(side_effect=lose_reply)
                result = await client.gameplay_action(native_guest_weapon.RELOAD, operation, f"{guid}@{epoch}")
                request.assert_awaited_once()
                if outcome != "lost":
                    client.bridge.command.assert_awaited_once()
                    self.assertNotIn(native_guest_weapon.RELOAD_PROJECTION, result)
                else:
                    self.assertEqual(result[native_guest_weapon.RELOAD_PROJECTION], proof)
                    attempts = client.bridge.command.await_args_list
                    self.assertEqual(len(attempts), 2)
                    self.assertEqual(attempts[0].args, attempts[1].args)

    async def test_slow_snapshot_does_not_hold_guest_input_loop_or_start_duplicate(self):
        release = asyncio.Event()

        async def request(payload, *, timeout):
            await release.wait()
            return {"ok": True, "gameplay": {"players": {}}, "zone_epoch": "new", "zone": "CrossRoads"}

        transport_request = AsyncMock(side_effect=request)
        client = self.guest(transport_request)
        client.zone_epoch = "old"
        await asyncio.wait_for(client.refresh_gameplay(project=False, wait=False), .5)
        client.next_snapshot = 0
        await client.refresh_gameplay(project=False, wait=False)
        await asyncio.sleep(0)
        transport_request.assert_awaited_once_with(BASELINE_REQUEST, timeout=2)
        self.assertFalse(client.gameplay_snapshot_ready())
        self.assertEqual(client.zone_epoch, "old")
        release.set()
        await client.refresh_gameplay(project=False)
        self.assertTrue(client.needs_travel)
        self.assertEqual(client.zone_epoch, "new")
        self.assertIsNone(client.snapshot_request)

    async def test_switch_receipt_keeps_inflight_snapshot_and_merges_unrelated_updates(self):
        switch = service.native_stock_switch
        epoch, session = "a" * 32, "b" * 32
        area = OBSERVATORY
        actor = f"Radio_BP_C {area}.Observitory_P:PersistentLevel.Radio_BP_C_1"
        other = actor[:-1] + "2"
        off = {"powered": False, "angles": [0, 0, 0], "lights": {}, switch.OBSERVED: 7}
        on = dict(off, powered=True, observed_at=8)
        host_frame = {"map": area, "epoch": epoch, "sequence": 9,
                      "switches": {actor: off, other: dict(off, observed_at=9)}}
        view = {switch.KEY: host_frame, "host_world": {"clock": 19}}
        waiting, release = asyncio.Event(), asyncio.Event()

        async def request(payload, *, timeout):
            self.assertEqual(payload, BASELINE_REQUEST)
            waiting.set()
            await release.wait()
            return {"ok": True, "zone": area, "zone_epoch": epoch, "gameplay": view}

        client = self.guest(AsyncMock(side_effect=request))
        client.zone_epoch, client.host_session, client.expected_zone = epoch, session, area
        game = {"map": area, "state": "connected", switch.KEY: {actor: switch.state_payload(off)}}
        client.last_game = game
        client.bridge.command = AsyncMock(return_value={**game, switch.KEY: {actor: switch.state_payload(on)}})
        await client.refresh_gameplay(project=False, wait=False)
        await asyncio.wait_for(waiting.wait(), .5)
        pending = client.snapshot_request
        receipt = {"map": area, "epoch": epoch, "switches": {actor: on}}
        await switch.apply_interaction(client, receipt, actor, sequence="12")
        client.bridge.command.assert_awaited_once_with(switch.PROJECT, actor, area, "1", "0", "0", "0",
                                                       "v=8", "ack=12", timeout=2)
        self.assertIs(client.snapshot_request, pending)
        self.assertFalse(pending.done())
        release.set()
        await client.refresh_gameplay(project=False)
        self.assertEqual(client.gameplay["host_world"]["clock"], 19)
        self.assertEqual(client.gameplay[switch.KEY]["switches"], {**host_frame["switches"], actor: on})
        self.assertEqual(host_frame["switches"][actor], off)
        client.transport.request.assert_awaited_once()

    async def test_confirmed_loose_pickup_survives_an_older_snapshot_until_travel(self):
        loose = service.native_loose_pickup
        area, epoch = OBSERVATORY, "a" * 32
        actor = f"{area}.Observitory_P:PersistentLevel.Case_Test_C_1"
        zone = {"map": area, "epoch": epoch}
        before = {loose.STATE: [], loose.QUEST_FRAME: {**zone, "items": {actor: {"quest": "Collect"}}},
                  "host_world": {"clock": 37}}
        requested, deliver = asyncio.Event(), asyncio.Event()

        async def request(payload, *, timeout):
            if payload["action"] == "snapshot":
                requested.set()
                await deliver.wait()
                return {"ok": True, "zone": area, "zone_epoch": epoch, "gameplay": before,
                        gameplay_snapshot.REVISION: "e" * 32, gameplay_snapshot.ROW_UPDATES: True}
            self.assertEqual((payload["action"], payload["target"]), (loose.CLAIM, f"loose:{actor}@{epoch}"))
            return {"ok": True, loose.PROOF: {**zone, "actor": actor}}

        client = self.guest(AsyncMock(side_effect=request))
        client.transport.connected = True
        client.zone_epoch, client.expected_zone, client.host_session = epoch, area, "session"
        client.last_game = {"state": "connected", "map": area}
        await client.refresh_gameplay(project=False, wait=False)
        await asyncio.wait_for(requested.wait(), .5)
        pending = client.snapshot_request
        await client.gameplay_action(loose.CLAIM, "b" * 32, "loose:" + actor, defer_pickup_cue=True)
        self.assertEqual(client.gameplay[loose.STATE], [actor])
        self.assertIs(client.snapshot_request, pending)
        deliver.set()
        await client.refresh_gameplay(project=False)
        self.assertEqual(client.gameplay[loose.QUEST_FRAME]["items"], {})
        self.assertEqual(client.gameplay["host_world"]["clock"], 37)
        self.assertEqual(client.gameplay[loose.STATE], [actor])
        self.assertEqual(before[loose.STATE], [])
        self.assertIn(actor, before[loose.QUEST_FRAME]["items"])
        next_visit = {loose.STATE: []}
        client.loose_pickup_view.reconcile(next_visit, ("session", "c" * 32, area))
        self.assertEqual(next_visit[loose.STATE], [])

    async def test_pending_backpack_report_allows_world_updates_without_resending(self):
        drop, record = service.native_guest_drop, service.native_guest_drop_record
        started, release = asyncio.Event(), asyncio.Event()
        epoch, session, guid = "b" * 32, "c" * 32, "A" * 32
        pawn = f"Player_FP_C {OBSERVATORY}.Observitory_P:PersistentLevel.Player_FP_C_3"
        view = {"area": OBSERVATORY, "pawn": pawn, "epoch": epoch, "sequence": 5, "mode": "drop",
                "entry": "context_menu", "guid": guid, "count": 9, "expected": 0, "layout_preview": "dropped"}
        game = {"state": "connected", "map": OBSERVATORY, "sequence": 30, "pawns": {"local": {"name": pawn}},
                record.STOCK_ACTION_KEY: view}

        async def request(payload, *, timeout):
            if payload["action"] == "snapshot":
                return {"ok": True, "gameplay": {"host_world": {"clock": 10}}, "zone": OBSERVATORY, "zone_epoch": epoch}
            self.assertEqual(payload["action"], drop.DROP)
            self.assertEqual(payload["target"], f"{guid}|9")
            started.set()
            await release.wait()
            return {"ok": True, drop.RESULT: {"state": "dropped", "owner": "guest", "guid": guid, "quantity": 9,
                                               "class_path": record.ITEM, "map": OBSERVATORY, "location": [0, 0, 0],
                                               "drop_id": payload["operation_id"]}}

        client = self.guest(AsyncMock(side_effect=request))
        self.addAsyncCleanup(client.cancel_stock_inventory)
        client.transport.connected = client.transport.game_access = True
        client.zone_epoch, client.host_session, client.expected_zone = epoch, session, OBSERVATORY
        client.last_game = game
        client.bridge.input_namespace = uuid.NAMESPACE_DNS
        client.bridge.command = AsyncMock(return_value={**game, "ack": {"message": "stock backpack refreshed"}})

        self.assertTrue(await client.poll_stock_inventory(True, previews_only=True))
        pending = client.stock_inventory_job[2]
        await asyncio.wait_for(started.wait(), .5)
        await asyncio.wait_for(client.refresh_gameplay(project=False), .5)
        self.assertEqual(client.gameplay["host_world"]["clock"], 10)
        self.assertTrue(await client.poll_stock_inventory(True))
        self.assertIs(client.stock_inventory_job[2], pending)
        self.assertFalse(pending.done())
        self.assertEqual(client.transport.request.await_count, 2)
        client.bridge.command.assert_not_awaited()

        newer = client.last_game = {**game, "sequence": 31}
        release.set()
        await asyncio.wait_for(pending, .5)
        self.assertFalse(await client.poll_stock_inventory(True, previews_only=True))
        self.assertIs(client.last_game, newer)
        client.bridge.command.assert_awaited_once_with("native-inventory-stock-drop-finish", epoch, "5", "0", timeout=5)

    async def test_stock_backpack_reuses_operation_when_the_committed_receipt_times_out(self):
        drop, record = service.native_guest_drop, service.native_guest_drop_record
        consumable = service.native_guest_consumable
        epoch, session, guid = "b" * 32, "c" * 32, "A" * 32
        pawn = f"Player_FP_C {OBSERVATORY}.Observitory_P:PersistentLevel.Player_FP_C_3"
        scope = session, epoch, OBSERVATORY, pawn
        drop_receipt = {"state": "dropped", "owner": "guest", "guid": guid, "quantity": 1,
                        "class_path": record.ITEM, "map": OBSERVATORY, "location": [0, 0, 0]}
        package_receipt = {"state": "used", "map": OBSERVATORY, "guid": guid,
                           "class_path": "/Game/Classes/Items/Item_AmmoKit.Item_AmmoKit_C",
                           "quantity_before": 1, "quantity_after": 0,
                           "rewards": [{"guid": "B" * 32, "quantity_before": 0, "quantity_after": 9}]}
        for mode, entry, preview, action, key, receipt in (
            ("drop", "context_menu", "dropped", drop.DROP, drop.RESULT, drop_receipt),
            ("use", "use-stock-container", None, consumable.STOCK_CONTAINER,
             consumable.RESULT[consumable.STOCK_CONTAINER], package_receipt),
        ):
            with self.subTest(mode=mode):
                commits = {}

                async def request(payload, *, timeout):
                    self.assertEqual(payload["action"], action)
                    operation = payload["operation_id"]
                    if operation not in commits:
                        commits[operation] = {**receipt, **({"drop_id": operation} if mode == "drop" else {})}
                        raise service.link.ActionTimeout("application request timed out")
                    return {"ok": True, key: commits[operation]}

                client = self.guest(AsyncMock(side_effect=request))
                client.transport.connected = client.transport.game_access = True
                client.zone_epoch, client.host_session, client.expected_zone = epoch, session, OBSERVATORY
                client.last_game = {"state": "connected", "map": OBSERVATORY, "sequence": 30,
                                    "pawns": {"local": {"name": pawn}}}
                client.bridge.command = AsyncMock(return_value=client.last_game)
                client.guest_ui.refresh = AsyncMock()
                result = await drop.settle_stock_action(client, OBSERVATORY, epoch, "d" * 32, mode, entry, guid,
                                                        1, "5", "0", None, preview, visit=scope)

                self.assertEqual(result[key], commits["d" * 32])
                self.assertEqual(len(commits), 1)
                first, retry = client.transport.request.await_args_list
                self.assertEqual(first, retry)
                client.bridge.command.assert_awaited_once_with(
                    "native-inventory-stock-drop-finish", epoch, "5", "0", timeout=5)

    async def test_save_and_quit_relays_completed_reload_before_stock_unequip(self):
        combat, inventory, record = (service.native_resident_combat, service.native_inventory,
                                     service.native_guest_drop_record)
        epoch, session, guid, reserve = "b" * 32, "c" * 32, "A" * 32, "B" * 32
        pawn = f"Player_FP_C {OBSERVATORY}.Observitory_P:PersistentLevel.Player_FP_C_3"
        ammo = guest_weapon_profiles.NINE_MM_BALL.item_path
        scope = session, epoch, "guest-save", OBSERVATORY, pawn
        reload = combat.ReloadInput(scope, 2, f"{guid}|{ammo}|3|8|5|0|{reserve},5,0")
        started, deliver = asyncio.Event(), asyncio.Event()
        calls = []
        rounds = 3

        async def request(payload, *, timeout):
            nonlocal rounds
            action = payload["action"]
            calls.append(action)
            operation = payload["operation_id"]
            if action == combat.RELOAD:
                started.set()
                await deliver.wait()
                rounds = 8
                return {"ok": True, reload.result_key: {"character": "guest", "operation_id": operation,
                        "session": session, "visit": epoch, "map": OBSERVATORY, "sequence": 2,
                        "reload": reload.body, "status": "applied"}}
            if action == inventory.UNEQUIP:
                return {"ok": True, inventory.UNEQUIP_KEY: {"state": "unequipped", "owner": "guest",
                        "map": OBSERVATORY, "guid": guid, "slot": 1, "ammo": rounds}}
            receipt = {"session_id": session, "zone_epoch": epoch, "character_id": "guest",
                       "operation_id": operation, "revision": 17}
            return {"ok": True, "guest_leave": receipt}

        client = self.guest(AsyncMock(side_effect=request))
        self.addAsyncCleanup(client.guest_personal_actions.close)
        self.addAsyncCleanup(client.cancel_stock_inventory)
        client.transport.game_access = True
        client.zone_epoch, client.host_session, client.expected_zone = epoch, session, OBSERVATORY
        client.guest_inventory_bootstrap.ready = Mock(return_value=True)
        client.gameplay[inventory.UNEQUIP_CAPABILITY] = 1
        client.last_game = {"state": "connected", "map": OBSERVATORY, "sequence": 30, "save_scope": scope[2],
                            service.NATIVE_RESIDENT_GUEST_STATUS: True, "pawns": {"local": {"name": pawn}}}
        client.bridge.input_namespace = uuid.NAMESPACE_DNS
        client.bridge.resident_personal_inputs.side_effect = ([reload], [], [], [])
        client.bridge.resident_personal_input_pending.return_value = False
        client.bridge.command = AsyncMock(return_value=client.last_game)
        client.guest_ui.refresh = AsyncMock()

        await client.guest_personal_actions.poll(client, True)
        await asyncio.wait_for(started.wait(), .5)
        view = {"area": OBSERVATORY, "pawn": pawn, "epoch": epoch, "sequence": 5, "mode": "unequip",
                "entry": "unequip", "guid": guid, "count": 1, "expected": 2, "layout_preview": 8}
        client.last_game[record.STOCK_ACTION_KEY] = view
        self.assertTrue(await client.poll_stock_inventory(True, previews_only=True))
        self.assertIsNone(client.stock_inventory_job)
        self.assertEqual(calls, [combat.RELOAD])
        self.assertTrue(combat.pending_inventory_combat(client, {**view, "mode": "split", "guid": reserve}))
        self.assertFalse(combat.pending_inventory_combat(client, {**view, "guid": "D" * 32}))

        deliver.set()
        await client.leave_session("d" * 32)
        self.assertEqual(calls, [combat.RELOAD, inventory.UNEQUIP, service.link.GUEST_LEAVE,
                                 service.link.GUEST_LEAVE_CONFIRM])
        client.guest_ui.refresh.assert_not_awaited()
        client.bridge.command.assert_awaited_once_with("native-inventory-stock-drop-finish", epoch, "5",
                                                       "unequipped", "1", "8", timeout=5)

    async def test_stock_drop_waits_for_the_same_weapons_already_captured_melee_hit(self):
        combat, drop, record = (service.native_resident_combat, service.native_guest_drop,
                                service.native_guest_drop_record)
        epoch, session, guid = "b" * 32, "c" * 32, "A" * 32
        pawn = f"Player_FP_C {OBSERVATORY}.Observitory_P:PersistentLevel.Player_FP_C_3"
        scope = session, epoch, "guest-save", OBSERVATORY, pawn
        body = f"{guid}|player:42;Mesh;0;0;8;1;0;0;750;0;" + ";".join(["0"] * 10 + ["12", "-"])
        contact = combat.MeleeContactInput(scope, 1, body)
        started, settle = asyncio.Event(), asyncio.Event()
        calls = []
        carried = True

        async def request(payload, *, timeout):
            nonlocal carried
            action, operation = payload["action"], payload["operation_id"]
            calls.append(action)
            if action == combat.MELEE:
                started.set()
                await settle.wait()
                if not carried:
                    return {"ok": False, "error": "reported_contact_carried_item"}
                return {"ok": True, contact.result_key: {
                    "character": "guest", "operation_id": operation, "session": session, "visit": epoch,
                    "map": OBSERVATORY, "sequence": 1, "contact": body, "status": "applied", "effect": "hit",
                }}
            self.assertEqual(action, drop.DROP)
            carried = False
            return {"ok": True, drop.RESULT: {
                "state": "dropped", "drop_id": operation, "owner": "guest", "guid": guid,
                "quantity": 1, "map": OBSERVATORY, "location": [12, 34, 56],
                "class_path": "/Game/Classes/Weapons/MeleeWeapons/MeleeWep_HeavyPipe.MeleeWep_HeavyPipe_C",
            }}

        client = self.guest(AsyncMock(side_effect=request))
        self.addAsyncCleanup(client.guest_personal_actions.close)
        self.addAsyncCleanup(client.cancel_stock_inventory)
        client.transport.game_access = True
        client.zone_epoch, client.host_session, client.expected_zone = epoch, session, OBSERVATORY
        client.guest_inventory_bootstrap.ready = Mock(return_value=True)
        client.last_game = {"state": "connected", "map": OBSERVATORY, "sequence": 30, "save_scope": scope[2],
                            service.NATIVE_RESIDENT_GUEST_STATUS: True, "pawns": {"local": {"name": pawn}}}
        client.bridge.input_namespace = uuid.NAMESPACE_DNS
        client.bridge.resident_personal_inputs.side_effect = ([contact], [], [])
        client.bridge.resident_personal_input_pending.return_value = False
        client.bridge.command = AsyncMock(return_value=client.last_game)
        client.guest_ui.refresh = AsyncMock()

        await client.guest_personal_actions.poll(client, True)
        await asyncio.wait_for(started.wait(), .5)
        view = {"area": OBSERVATORY, "pawn": pawn, "epoch": epoch, "sequence": 5, "mode": "drop",
                "entry": "ctrl_click", "guid": guid, "count": 1, "expected": 0, "layout_preview": "dropped"}
        client.last_game[record.STOCK_ACTION_KEY] = view
        self.assertTrue(await client.poll_stock_inventory(True, previews_only=True))
        self.assertIsNone(client.stock_inventory_job)
        self.assertTrue(carried)
        self.assertTrue(combat.pending_inventory_combat(client, {**view, "mode": "quick-drop"}))
        self.assertFalse(combat.pending_inventory_combat(client, {**view, "guid": "D" * 32}))
        self.assertFalse(combat.pending_inventory_combat(client, {**view, "mode": "unequip"}))

        settle.set()
        self.assertFalse(await client.guest_personal_actions.task)
        self.assertFalse(await client.guest_personal_actions.poll(client, True))
        self.assertTrue(await client.poll_stock_inventory(True, previews_only=True))
        await client.stock_inventory_job[2]
        self.assertEqual(calls, [combat.MELEE, drop.DROP])
        self.assertFalse(carried)
        self.assertIn("native_stock_inventory_action", [event.args[0] for event in client.control.event.call_args_list])

    async def test_backpack_report_cannot_finish_in_another_visit(self):
        drop, record = service.native_guest_drop, service.native_guest_drop_record
        started = asyncio.Event()

        async def request(payload, *, timeout):
            self.assertEqual(payload["action"], drop.DROP)
            started.set()
            await asyncio.Future()

        client = self.guest(AsyncMock(side_effect=request))
        self.addAsyncCleanup(client.cancel_stock_inventory)
        client.transport.connected = client.transport.game_access = True
        client.zone_epoch, client.host_session, client.expected_zone = "b" * 32, "c" * 32, OBSERVATORY
        pawn = f"Player_FP_C {OBSERVATORY}.Observitory_P:PersistentLevel.Player_FP_C_3"
        client.last_game = {"state": "connected", "map": OBSERVATORY, "pawns": {"local": {"name": pawn}},
                            record.STOCK_ACTION_KEY: {"area": OBSERVATORY, "epoch": client.zone_epoch,
                                                      "pawn": pawn, "sequence": 5, "mode": "drop", "entry": "ctrl_click",
                                                      "guid": "A" * 32, "count": 4, "expected": 0, "layout_preview": "dropped"}}
        client.bridge.input_namespace = uuid.NAMESPACE_DNS
        client.bridge.command = AsyncMock()
        self.assertTrue(await client.poll_stock_inventory(True, previews_only=True))
        pending = client.stock_inventory_job[2]
        await asyncio.wait_for(started.wait(), .5)

        client.zone_epoch = "d" * 32
        self.assertFalse(await client.poll_stock_inventory(True, previews_only=True))
        self.assertTrue(pending.cancelled())
        self.assertIsNone(client.stock_inventory_job)
        self.assertLess(client.last_stock_inventory_action, 5)
        client.bridge.command.assert_not_awaited()

    async def test_mounted_map_lookup_runs_alongside_snapshots_and_retries_a_busy_command_lane(self):
        preflight = service.native_map_preflight
        epoch, session, nonce = "b" * 32, "c" * 32, "d" * 32
        package = "/ShelterPack/Maps/ServiceRoom"
        started, release = asyncio.Event(), asyncio.Event()
        snapshots = []

        async def request(payload, *, timeout):
            snapshots.append(payload)
            offer = {} if preflight.VOTE in payload else {preflight.CHALLENGE: [nonce, package]}
            # Scripted travel can hold its transition lock before the destination has been checked.
            return {"ok": True, "gameplay": {"clock": len(snapshots)}, "zone": OBSERVATORY, "zone_epoch": epoch,
                    "travel_in_progress": True, **offer}

        attempts = 0

        async def command(action, target, verb, *, timeout, skip_if_busy):
            nonlocal attempts
            self.assertEqual((action, target, verb, skip_if_busy), ("native-map-package", package, "register", True))
            attempts += 1
            if attempts == 1:
                raise service.LocalCommandDeferred("The local co-op command lane is busy")
            if attempts == 2:
                return {"ack": {"message": "map-package:unavailable"}}
            started.set()
            await release.wait()
            return {"ack": {"message": "map-package:world"}}

        client = self.guest(AsyncMock(side_effect=request))
        self.addCleanup(client.update_map_package_check, None)
        client.dynamic_maps = client.transport.connected = client.transport.game_access = True
        client.zone_epoch, client.host_session, client.expected_zone = epoch, session, OBSERVATORY
        client.last_game = {"state": "connected", "map": OBSERVATORY}
        client.bridge.command = AsyncMock(side_effect=command)
        await asyncio.wait_for(client.refresh_gameplay(project=False), .5)
        await asyncio.wait_for(started.wait(), .6)
        pending = client.map_package_check[-1]
        try:
            client.next_snapshot = 0.
            await asyncio.wait_for(client.refresh_gameplay(project=False), .5)
            self.assertEqual(client.gameplay["clock"], 2)
            self.assertIs(client.map_package_check[-1], pending)
            self.assertFalse(pending.done())
            self.assertTrue(all(preflight.VOTE not in payload for payload in snapshots))
        finally:
            release.set()
            await pending

        await client.refresh_gameplay(project=False)
        self.assertEqual(snapshots[-1][preflight.VOTE], [nonce, True])
        self.assertEqual(snapshots[-1]["zone_epoch"], epoch)
        self.assertIn(package, client.allowed_maps)
        self.assertIsNone(client.map_package_check)
        self.assertEqual(attempts, 3)

    async def test_busy_host_paces_travel_report_retries_without_delaying_new_offers(self):
        preflight = service.native_map_preflight
        session, epoch, nonce = "a" * 32, "b" * 32, "c" * 32
        package = "/ShelterPack/Maps/ServiceRoom"
        for field in (preflight.VOTE, "native_departure_ready"):
            with self.subTest(report=field):
                now = 100.
                sent = []
                response = {"ok": False, "error": "native_actions_busy"}

                async def request(payload, *, timeout):
                    sent.append((now, payload))
                    return response

                client = self.guest(AsyncMock(side_effect=request))
                client.host_session, client.zone_epoch, client.expected_zone = session, epoch, OBSERVATORY
                client.last_game = {"state": "connected", "map": OBSERVATORY}
                client.dynamic_maps = True
                client.next_snapshot = now + .5
                installed = asyncio.get_running_loop().create_future()
                installed.set_result(True)

                def offer(token):
                    if field == preflight.VOTE:
                        client.map_package_check = (session, epoch, OBSERVATORY), token, package, installed
                        return [token, True]
                    client.departure_offer = client.departure_ready = epoch, token
                    return token

                initial = offer(nonce)
                with patch.object(service, "time", SimpleNamespace(monotonic=lambda: now)):
                    for tick in range(200):
                        now = 100. + tick / 200
                        await client.refresh_gameplay(project=False)
                    self.assertEqual(len(sent), 4, "a busy reply must not trigger a request on every update")
                    self.assertEqual([stamp for stamp, _ in sent], [100., 100.25, 100.5, 100.75])
                    self.assertTrue(all(payload[field] == initial and payload["zone_epoch"] == epoch for _, payload in sent))

                    now = 100.78
                    client.last_game[native_player_avatar.LOCAL_AIM] = True
                    await client.refresh_gameplay(project=False)
                    self.assertEqual(len(sent), 5)
                    self.assertEqual((sent[-1][0], sent[-1][1]["avatar_aim"]), (now, True))
                    self.assertNotIn(field, sent[-1][1])

                    now = 100.8
                    next_report = offer("d" * 32)
                    response = {"ok": True, "gameplay": {}, "zone": OBSERVATORY, "zone_epoch": epoch}
                    await client.refresh_gameplay(project=False)
                    self.assertEqual((sent[-1][0], sent[-1][1][field]), (now, next_report))
                    self.assertEqual(len(sent), 6)
                    now = 100.9
                    await client.refresh_gameplay(project=False)
                    self.assertEqual(len(sent), 6)

                    now = 100.95
                    del client.last_game[native_player_avatar.LOCAL_AIM]
                    client.zone_epoch = "e" * 32
                    offer("f" * 32)
                    await client.refresh_gameplay(project=False)
                    self.assertEqual(len(sent), 6)

    async def test_guest_map_verdict_cannot_follow_a_replaced_visit(self):
        client = self.guest(AsyncMock())
        self.addCleanup(client.update_map_package_check, None)
        client.dynamic_maps = True
        client.host_session, client.zone_epoch, client.expected_zone = "a" * 32, "b" * 32, OBSERVATORY
        package = "/ShelterPack/Maps/ServiceRoom"
        client.bridge.command = AsyncMock(return_value={"ack": {"message": "map-package:world"}})
        client.update_map_package_check(("d" * 32, package))
        await client.map_package_check[-1]
        client.zone_epoch = "c" * 32
        self.assertIsNone(client.map_package_vote())
        self.assertNotIn(package, client.allowed_maps)

    async def test_snapshot_age_includes_time_waiting_for_the_gameplay_loop(self):
        client = self.guest(AsyncMock(return_value={
            "ok": True, "gameplay": {"players": {}}, "zone_epoch": "epoch", "zone": "CrossRoads",
        }))
        clock = Mock(return_value=100.0)
        with patch.object(service, "time", SimpleNamespace(monotonic=clock)):
            await client.refresh_gameplay(project=False, wait=False)
            await asyncio.sleep(0)
            self.assertTrue(client.gameplay_snapshot_ready())
            clock.return_value = 102.5
            await client.refresh_gameplay(project=False, wait=False)

        self.assertEqual(client.gameplay, {"players": {}})
        self.assertEqual(client.gameplay_seen, 100.0)

    async def test_snapshot_delta_preserves_host_state_across_cancelled_replies(self):
        gameplay = {"host_world": {"clock": 8}, "actors": {"door": False}, "players": {}, "cue": "old"}
        gameplay[native_stock_door.KEY] = {"map": OBSERVATORY, "epoch": "epoch", "sequence": 10, "doors": {
            f"{OBSERVATORY}.Observitory_P:PersistentLevel.Door_Wood_C_{index}": {"open": False, "yaw": index * 15}
            for index in range(128)
        }}
        host = SimpleNamespace(stopping=False, native_guest=False, transitioning=False, zone_epoch="epoch",
                               departure_reports=None, map_preflight=None, gameplay_snapshots=gameplay_snapshot.HostSnapshots(),
                               authenticated_guest=Mock(return_value=("guest", "character")))
        host.snapshot_for_guest = lambda *_: {
            "ok": True, "gameplay": dict(gameplay), "zone_epoch": host.zone_epoch, "zone": OBSERVATORY,
            "viewer_role": "guest", "travel_in_progress": False,
        }
        replies = []
        lose_next = False

        async def request(payload, *, timeout):
            nonlocal lose_next
            result = service.Host.guest_request(host, "peer", payload)
            replies.append(result)
            if lose_next:
                lose_next = False
                raise TimeoutError
            return result

        client = self.guest(AsyncMock(side_effect=request))

        async def refresh():
            client.next_snapshot = 0
            await client.refresh_gameplay(project=False)

        await refresh()
        self.assertIn("gameplay", replies[-1])
        self.assertRegex(replies[-1][gameplay_snapshot.REVISION], r"^[0-9a-f]{32}$")
        self.assertTrue(replies[-1][gameplay_snapshot.COMPACT_DELTAS])
        client.gameplay["actors"]["door"] = True  # Optimistic local projection.
        gameplay["host_world"]["clock"] = 9
        del gameplay["cue"]
        await refresh()
        self.assertEqual(replies[-1][gameplay_snapshot.DELTA],
                         {"changed": {"host_world": {"clock": 9}}, "removed": ["cue"]})
        self.assertEqual(client.gameplay, gameplay)
        self.assertFalse(client.gameplay["actors"]["door"])

        base = client.gameplay_snapshots.base
        for clock in (10, 11):
            gameplay["host_world"]["clock"] = clock
            lose_next = True
            await refresh()
            self.assertEqual(replies[-1][gameplay_snapshot.BASE], base)
            self.assertEqual(client.gameplay_snapshots.base, base)
            self.assertNotIn(gameplay_snapshot.ROW_UPDATES, replies[-1])

        await refresh()
        self.assertEqual(replies[-1][gameplay_snapshot.BASE], base)
        self.assertIn(gameplay_snapshot.DELTA, replies[-1])
        self.assertEqual(client.gameplay, gameplay)
        self.assertTrue(client.gameplay_snapshots.compact_deltas)
        recovered_size = len(service.link._encode_response(replies[-1], snapshot=True))

        # A refresh with the same world keeps the acknowledged baseline but
        # still replaces any local optimistic edits with the host's state.
        acknowledged = client.gameplay_snapshots.base
        client.gameplay["actors"]["door"] = True
        await refresh()
        self.assertEqual(replies[-1][gameplay_snapshot.BASE], acknowledged)
        self.assertEqual(replies[-1][gameplay_snapshot.REVISION], acknowledged)
        self.assertEqual(replies[-1][gameplay_snapshot.DELTA], {"changed": {}, "removed": []})
        self.assertEqual(client.gameplay, gameplay)
        self.assertFalse(client.gameplay["actors"]["door"])
        stats = service.link._TransportStatistics()
        wire = service.link._encode_response(replies[-1], snapshot=True, stats=stats)
        self.assertEqual(service.link._decode_response(wire)["result"], replies[-1])
        self.assertEqual((stats.snapshot_delta_responses, stats.snapshot_unchanged_responses), (1, 1))

        gameplay["host_world"]["clock"] = 12
        await refresh()
        self.assertEqual(replies[-1][gameplay_snapshot.BASE], acknowledged)
        self.assertNotEqual(client.gameplay_snapshots.base, acknowledged)
        self.assertEqual(client.gameplay, gameplay)

        client.gameplay_snapshots.base = "f" * 32
        await refresh()
        self.assertIn("gameplay", replies[-1])
        self.assertEqual(client.gameplay, gameplay)
        self.assertTrue(replies[-1][gameplay_snapshot.ROW_UPDATES])
        refresh_size = len(service.link._encode_response(replies[-1], snapshot=True))
        self.assertLess(recovered_size, refresh_size / 2)

        host.zone_epoch = "new"
        await refresh()
        self.assertIn("gameplay", replies[-1])
        self.assertTrue(client.needs_travel)
        self.assertTrue(replies[-1][gameplay_snapshot.COMPACT_DELTAS])

    async def test_snapshot_sends_only_changed_actor_rows_to_a_capable_client(self):
        area = OBSERVATORY
        doors = {f"{area}.Observitory_P:PersistentLevel.Door_Wood_C_{index}": {"open": False, "yaw": index * 15}
                 for index in range(18)}
        changed, removed, *_ = doors
        added = f"{area}.Observitory_P:PersistentLevel.Door_Wood_C_40"
        world = {
            "native_scene": {"game_seconds": 8},
            "native_rules": {"difficulty": 2},
            "native_reputation": {"WesternUnion": 10},
            "native_seed": {"seed": 745},
            "native_weather_ambience": {"active": True},
        }
        gameplay = {"host_world": world, "players": {}, native_stock_door.KEY: {
            "map": area, "epoch": "epoch", "sequence": 10, "doors": doors,
        }}
        host = SimpleNamespace(stopping=False, native_guest=False, transitioning=False, zone_epoch="epoch",
                               departure_reports=None, map_preflight=None, gameplay_snapshots=gameplay_snapshot.HostSnapshots(),
                               authenticated_guest=Mock(return_value=("guest", "character")))
        host.snapshot_for_guest = lambda *_: {
            "ok": True, "gameplay": dict(gameplay), "zone_epoch": host.zone_epoch, "zone": area,
            "viewer_role": "guest", "travel_in_progress": False,
        }
        requests, replies = [], []

        async def request(payload, *, timeout):
            requests.append(payload)
            reply = deepcopy(service.Host.guest_request(host, "peer", payload))
            replies.append(reply)
            return reply

        client = self.guest(AsyncMock(side_effect=request))

        async def refresh():
            client.next_snapshot = 0
            await client.refresh_gameplay(project=False)

        await refresh()
        self.assertEqual(requests[-1], BASELINE_REQUEST)
        legacy = service.Host.guest_request(host, "legacy", {"action": "snapshot", gameplay_snapshot.BASE: ""})
        actor_only = service.Host.guest_request(host, "actor-only", {"action": "snapshot", gameplay_snapshot.BASE: ""})
        client.gameplay[native_stock_door.KEY]["doors"][changed]["yaw"] = 123
        untouched = next(key for key in doors if key not in {changed, removed})
        client.gameplay[native_stock_door.KEY]["doors"][untouched]["yaw"] = -999
        doors[changed]["open"] = True
        doors.pop(removed)
        doors[added] = {"open": False, "yaw": 90}
        gameplay[native_stock_door.KEY]["sequence"] = 12
        world["native_scene"]["game_seconds"] = 9
        del world["native_weather_ambience"]
        await refresh()
        self.assertEqual(requests[-1][gameplay_snapshot.FIELD_UPDATES], gameplay_snapshot.DEVICE_STATE_LEVEL)
        self.assertNotIn(gameplay_snapshot.ROW_UPDATES, requests[-1])
        self.assertNotIn(gameplay_snapshot.WORLD_UPDATES, requests[-1])
        patch = replies[-1][gameplay_snapshot.DELTA]
        self.assertEqual(patch[gameplay_snapshot.ROW_CHANGES], {
            native_stock_door.KEY: {
                "changed": {changed: doors[changed], added: doors[added]}, "removed": [removed], "sequence": 12,
            },
            gameplay_snapshot.WORLD_SECTION: {
                "changed": {"native_scene": {"game_seconds": 9}}, "removed": ["native_weather_ambience"],
            },
        })
        self.assertEqual(client.gameplay, gameplay)
        self.assertNotIn(native_stock_door.KEY, patch["changed"])
        self.assertNotIn("host_world", patch["changed"])

        actor_only = service.Host.guest_request(host, "actor-only", {
            "action": "snapshot", gameplay_snapshot.BASE: actor_only[gameplay_snapshot.REVISION],
            gameplay_snapshot.ROW_UPDATES: True,
        })
        self.assertEqual(actor_only[gameplay_snapshot.DELTA]["changed"]["host_world"], world)
        self.assertNotIn("host_world", actor_only[gameplay_snapshot.DELTA][gameplay_snapshot.ROW_CHANGES])

        legacy = service.Host.guest_request(host, "legacy", {
            "action": "snapshot", gameplay_snapshot.BASE: legacy[gameplay_snapshot.REVISION],
        })
        self.assertNotIn(gameplay_snapshot.ROW_CHANGES, legacy[gameplay_snapshot.DELTA])
        self.assertEqual(legacy[gameplay_snapshot.DELTA]["changed"][native_stock_door.KEY]["doors"], doors)
        stats = service.link._TransportStatistics()
        compact_wire = service.link._encode_response(replies[-1], snapshot=True, stats=stats)
        actor_wire = service.link._encode_response(actor_only, snapshot=True, stats=stats)
        self.assertLess(len(compact_wire), len(actor_wire))
        self.assertLess(len(compact_wire), len(service.link._encode_response(legacy, snapshot=True)))
        self.assertEqual(stats.snapshot_world_delta_responses, 1)

    def test_device_state_delta_rebuilds_exact_retirements_and_fire_after_reply_loss(self):
        snapshot = gameplay_snapshot
        epoch = "c" * 32
        envelope = {"zone": OBSERVATORY, "zone_epoch": epoch, "viewer_role": "guest", "travel_in_progress": False}
        root = "/CommunityMaps/Foundry.Foundry:PersistentLevel."
        alarms = {f"AlarmLight_BP_C {root}AlarmLight_BP_C_{index}":
                  {"powered": True, "angles": [0., 0., 0.], "panel": "-", "lights": {}, "observed_at": 100}
                  for index in range(240)}
        alarm, neighbor, *_ = alarms
        props = {root + f"Prop_Standing_FuelTank_C_{index}": False for index in range(64)}
        tank = next(iter(props))
        power, fixed = service.native_stock_switch.KEY, service.native_anomaly_effects.FIXED_EXPLOSIVES
        scope = {"map": OBSERVATORY, "epoch": epoch}
        initial = {power: {**scope, "switches": alarms}, fixed: {**scope, "props": props}}
        state = {power: {**scope, "switches": {key: value for key, value in alarms.items() if key != alarm},
                         "retired": {alarm: 101}}, fixed: {**scope, "props": props, "burning": {tank: True}}}
        host, guest = snapshot.HostSnapshots(), snapshot.ClientSnapshots()

        def send(peer, base, gameplay, level):
            return host.encode(peer, "scout", base, {**envelope, "gameplay": gameplay}, field_updates=level)

        level = getattr(snapshot, "DEVICE_STATE_LEVEL", snapshot.CRATE_ITEM_LEVEL)
        device_changes = "device_changes"
        first = send("guest", "", initial, level)
        guest.read(first)
        prior = send("legacy", "", initial, snapshot.CRATE_ITEM_LEVEL)
        older = send("legacy", prior[snapshot.REVISION], state, snapshot.CRATE_ITEM_LEVEL)
        send("guest", guest.base, {**state, fixed: initial[fixed]}, level)  # A lost response.
        newer = send("guest", guest.base, state, level)
        rows = newer.get(snapshot.DELTA, {}).get(snapshot.ROW_CHANGES, {})
        self.assertEqual(rows.get(power), {"changed": {}, "removed": [alarm],
                                         device_changes: {"changed": {alarm: 101}, "removed": []}})
        self.assertEqual(rows[fixed], {"changed": {}, "removed": [],
                                      device_changes: {"changed": {tank: True}, "removed": []}})
        self.assertTrue(guest.device_state_updates)
        self.assertEqual(guest.read(newer), state)
        self.assertIn(neighbor, guest.read_only_section(power)["switches"])
        self.assertEqual(older["gameplay"], state)
        traffic = service.link._TransportStatistics()
        compact = service.link._encode_response(newer, snapshot=True, stats=traffic)
        self.assertEqual(traffic.snapshot_rows_changed, 3)
        self.assertLess(len(compact), len(service.link._encode_response(older, snapshot=True)))

        for section, actor, invalid in ((power, alarm, True), (fixed, tank, 1)):
            with self.subTest(section=section):
                reader = snapshot.ClientSnapshots()
                reader.read(first)
                corrupted = deepcopy(newer)
                corrupted[snapshot.DELTA][snapshot.ROW_CHANGES][section][device_changes]["changed"][actor] = invalid
                with self.assertRaisesRegex(RuntimeError, "matching baseline"):
                    reader.read(corrupted)

        restored = send("guest", guest.base, initial, level)
        self.assertEqual(guest.read(restored), initial)

    def test_fixed_prop_delta_only_sends_changed_wreck_rows(self):
        snapshot = gameplay_snapshot
        section = service.native_anomaly_effects.FIXED_EXPLOSIVES
        epoch = "c" * 32
        props = {f"{OBSERVATORY}.Observitory_P:PersistentLevel.Prop_Explosive_PowerBox_C_{index}": False
                 for index in range(64)}
        tank = f"{OBSERVATORY}.Observitory_P:PersistentLevel.Prop_Standing_FuelTank_C_1"
        props[tank] = False
        frame = {"map": OBSERVATORY, "epoch": epoch, "props": props}
        envelope = {"zone": OBSERVATORY, "zone_epoch": epoch, "viewer_role": "guest", "travel_in_progress": False}
        host, guest = snapshot.HostSnapshots(), snapshot.ClientSnapshots()

        def send(peer, base, state, *, rows=True):
            return host.encode(peer, "scout", base, {**envelope, "gameplay": {section: state}}, row_updates=rows)

        first = send("guest", "", frame)
        guest.read(first)
        legacy = send("legacy", "", frame, rows=False)
        actor = next(iter(props))
        change = {**frame, "props": {**props, actor: True}}
        compact = send("guest", guest.base, change)
        full = send("legacy", legacy[snapshot.REVISION], change, rows=False)
        self.assertEqual(compact[snapshot.DELTA].get(snapshot.ROW_CHANGES), {section: {
            "changed": {actor: True}, "removed": [],
        }})
        self.assertEqual(guest.read(compact), {section: change})
        self.assertLess(len(service.link._encode_response(compact, snapshot=True)),
                        len(service.link._encode_response(full, snapshot=True)))

        fire = {**change, "burning": {tank: True}}
        changed_shape = send("guest", guest.base, fire)
        self.assertEqual(guest.read(changed_shape), {section: fire})

    def test_repeated_snapshot_retains_the_revision_of_the_first_identical_reply(self):
        snapshot = gameplay_snapshot
        host, guest = snapshot.HostSnapshots(), snapshot.ClientSnapshots()
        epoch = "a" * 32
        gameplay = {"shared_wallet": 5, "static": {"actors": [uuid.uuid5(uuid.NAMESPACE_DNS, str(i)).hex
                                                            for i in range(128)]}}

        def encode(base, wallet, *, visit=epoch):
            reply = host.encode("guest", "scout", base, {
                "ok": True, "zone_epoch": visit, "zone": OBSERVATORY, "viewer_role": "guest",
                "travel_in_progress": False, "gameplay": {**gameplay, "shared_wallet": wallet},
            }, field_updates=snapshot.DEVICE_STATE_LEVEL)
            wire = service.link._encode_response(reply, snapshot=True)
            return service.link._decode_response(wire)["result"], len(wire)

        full, full_size = encode("", 5)
        duplicated_full, _ = encode("", 5)
        self.assertEqual(full[snapshot.REVISION], duplicated_full[snapshot.REVISION])
        self.assertEqual(guest.read(full), gameplay)

        first, _ = encode(guest.base, 6)
        retry, _ = encode(guest.base, 6)
        self.assertEqual(first[snapshot.REVISION], retry[snapshot.REVISION])
        self.assertEqual(first[snapshot.DELTA], retry[snapshot.DELTA])
        # The first reply can still be the one that reached the guest.
        self.assertEqual(guest.read(first), {**gameplay, "shared_wallet": 6})
        followup, followup_size = encode(guest.base, 7)
        self.assertIn(snapshot.DELTA, followup)
        self.assertLess(followup_size, full_size)
        self.assertEqual(guest.read(followup), {**gameplay, "shared_wallet": 7})

        other, _ = encode(guest.base, 7, visit="b" * 32)
        self.assertNotIn(snapshot.DELTA, other)
        self.assertNotEqual(other[snapshot.REVISION], followup[snapshot.REVISION])

    def test_crate_item_delta_preserves_exact_order_and_acknowledged_baseline(self):
        snapshot = gameplay_snapshot
        host = snapshot.HostSnapshots()
        guest, legacy = snapshot.ClientSnapshots(), snapshot.ClientSnapshots()
        crate = full_name(OBSERVATORY, "Loot_Fridge_BP_C_4", "Loot_Fridge_BP_C")
        item_class = "/Game/Classes/Items/Item_CannedBeans.Item_CannedBeans_C"
        items = [{"guid": uuid.uuid5(uuid.NAMESPACE_DNS, str(index)).hex.upper(),
                  "class_path": item_class, "quantity": 1, "transform": {"position": [12, index, 42]}}
                 for index in range(7)]
        roll = {"id": "1" * 32, "map": OBSERVATORY, "crate": crate, "items": items}
        state = {native_loot.STATE_KEY: {crate: roll}, "players": {}}

        def exchange(peer, base="", level=False):
            reply = host.encode(peer, peer, base, {
                "ok": True, "zone_epoch": "f" * 32, "zone": OBSERVATORY, "viewer_role": "guest",
                "travel_in_progress": False, "gameplay": state.copy(),
            }, field_updates=level)
            wire = service.link._encode_response(reply, snapshot=True)
            return service.link._decode_response(wire)["result"], len(wire)

        baseline, _ = exchange("guest")
        display = guest.read(deepcopy(baseline))
        display[native_loot.STATE_KEY][crate]["items"][0]["quantity"] = 999
        legacy_base, _ = exchange("legacy")
        del legacy_base[snapshot.CRATE_ITEM_UPDATES]
        legacy.read(legacy_base)
        items[0]["claimed_by"] = "c" * 32
        lost, _ = exchange("guest", guest.base, snapshot.CRATE_ITEM_LEVEL)
        items[3]["transform"]["position"][2] += 10
        latest, size = exchange("guest", guest.base, snapshot.CRATE_ITEM_LEVEL)
        old, old_size = exchange("legacy", legacy.base, snapshot.PLACED_PICKUP_LEVEL)
        self.assertEqual(latest[snapshot.BASE], baseline[snapshot.REVISION])
        self.assertNotEqual(latest[snapshot.REVISION], lost[snapshot.REVISION])
        patches = latest[snapshot.DELTA][snapshot.ROW_CHANGES][native_loot.STATE_KEY]
        expected = [[0, {"claimed_by": "c" * 32}, []], [3, {"transform": items[3]["transform"]}, []]]
        self.assertEqual(patches, {"changed": {}, "removed": [], snapshot.ITEM_CHANGES: {crate: expected}})
        self.assertLess(size, old_size)
        self.assertEqual(guest.read(latest), state)
        self.assertEqual(legacy.read(old), state)

        for invalid in ([], [[True, expected[0][1], []]], [expected[0], expected[0]],
                        [[0, {"guid": items[3]["guid"]}, []]], [[7, expected[0][1], []]]):
            with self.subTest(invalid=invalid):
                bad = deepcopy(latest)
                bad[snapshot.DELTA][snapshot.ROW_CHANGES][native_loot.STATE_KEY][snapshot.ITEM_CHANGES][crate] = invalid
                reader = snapshot.ClientSnapshots()
                reader.read(deepcopy(baseline))
                with self.assertRaisesRegex(RuntimeError, "no matching baseline"):
                    reader.read(bad)
                self.assertIsNone(reader.base)

        items[0], items[1] = items[1], items[0]
        reordered, _ = exchange("guest", guest.base, snapshot.CRATE_ITEM_LEVEL)
        self.assertEqual(reordered[snapshot.DELTA]["changed"][native_loot.STATE_KEY], state[native_loot.STATE_KEY])
        self.assertEqual(guest.read(reordered), state)

    async def test_quest_placement_updates_compact_only_negotiated_rows(self):
        loose = service.native_loose_pickup
        epoch = "a" * 32
        world = f"{OBSERVATORY}.Observitory_P"
        sources = [f"{world}:PersistentLevel.Case_Test_C_{index}" for index in range(loose.QUEST_LIMIT)]
        items = {
            source: {"quest": f"Mod.Collect-{index}", "class_path": "/ModContent/Items/Case_Test.Case_Test_C",
                     "transform": {"position": [index * 125.6, 15.0, 17.0],
                                   "rotation": [0, index, 0], "scale": [1, 1, 1]}}
            for index, source in enumerate(sources)
        }
        gameplay = {"players": {}, loose.QUEST_FRAME: {"map": OBSERVATORY, "epoch": epoch, "items": items}}
        host = SimpleNamespace(stopping=False, native_guest=False, transitioning=False, zone_epoch=epoch,
                               departure_reports=None, map_preflight=None, gameplay_snapshots=gameplay_snapshot.HostSnapshots(),
                               authenticated_guest=Mock(return_value=("guest", "character")))
        host.snapshot_for_guest = lambda *_: {
            "ok": True, "gameplay": gameplay.copy(), "zone_epoch": host.zone_epoch, "zone": OBSERVATORY,
            "viewer_role": "guest", "travel_in_progress": False,
        }
        requests, frames, replies = [], [], []

        async def request(payload, *, timeout):
            requests.append(payload)
            reply = service.Host.guest_request(host, "new", payload)
            frames.append(service.link._encode_response(reply, snapshot=True))
            replies.append(service.link._decode_response(frames[-1])["result"])
            return replies[-1]

        guest = self.guest(AsyncMock(side_effect=request))

        async def refresh():
            guest.next_snapshot = 0
            await guest.refresh_gameplay(project=False)

        await refresh()
        self.assertEqual(requests[-1], BASELINE_REQUEST)
        legacy_request = {"action": "snapshot", gameplay_snapshot.BASE: "", gameplay_snapshot.ROW_UPDATES: True,
                          gameplay_snapshot.WORLD_UPDATES: True}
        legacy_baseline = service.Host.guest_request(host, "old", legacy_request)
        removed, moved = sources[:2]
        del items[removed]
        items[moved]["transform"]["position"][2] += 85.5
        await refresh()
        self.assertNotIn(gameplay_snapshot.PLACEMENT_UPDATES, requests[-1])
        delta = replies[-1][gameplay_snapshot.DELTA]
        self.assertEqual(delta[gameplay_snapshot.ROW_CHANGES][loose.QUEST_FRAME],
                         {"changed": {moved: items[moved]}, "removed": [removed]})
        self.assertNotIn(loose.QUEST_FRAME, delta["changed"])
        self.assertEqual(guest.gameplay, gameplay)

        legacy_request[gameplay_snapshot.BASE] = legacy_baseline[gameplay_snapshot.REVISION]
        legacy_reply = service.Host.guest_request(host, "old", legacy_request)
        self.assertEqual(legacy_reply[gameplay_snapshot.DELTA]["changed"][loose.QUEST_FRAME]["items"], items)
        self.assertLess(len(frames[-1]), len(service.link._encode_response(legacy_reply, snapshot=True)) / 3)

        # No census is distinct from an empty census. A temporary omission
        # must neither leave a stale delta baseline nor retire every item.
        section = gameplay.pop(loose.QUEST_FRAME)
        await refresh()
        self.assertNotIn(loose.QUEST_FRAME, guest.gameplay)
        gameplay[loose.QUEST_FRAME] = section
        await refresh()
        self.assertEqual(guest.gameplay, gameplay)
        self.assertEqual(replies[-1][gameplay_snapshot.DELTA]["changed"][loose.QUEST_FRAME], section)

    async def test_resident_quest_projection_borrows_the_current_snapshot(self):
        snapshot, loose = gameplay_snapshot, service.native_loose_pickup
        section, epoch = loose.QUEST_FRAME, "a" * 32
        source = f"{OBSERVATORY}.Observitory_P:PersistentLevel.Case_Handoff_C_1"
        frame = {"map": OBSERVATORY, "epoch": epoch, "items": {source: {
            "quest": "Pack.HandOff", "class_path": "/Pack/Items/Case.Case_C",
            "transform": {"position": [12, 15, 17], "rotation": [0, 90, 0], "scale": [1, 1, 1]},
        }}}
        game = {section: frame, "players": {}}
        host = snapshot.HostSnapshots()

        async def request(payload, *, timeout):
            return host.encode("guest", "character", payload.get(snapshot.BASE, ""), {
                "ok": True, "zone_epoch": epoch, "zone": OBSERVATORY, "gameplay": deepcopy(game),
            }, row_updates=True, placement_updates=True)

        client = self.guest(AsyncMock(side_effect=request))
        client.last_game[service.NATIVE_RESIDENT_GUEST_STATUS] = True

        async def refresh():
            client.next_snapshot = 0
            await client.refresh_gameplay(project=False)

        await refresh()
        baseline = client.authored_quest_frame()
        self.assertEqual(baseline, frame)
        self.assertNotIn(section, client.gameplay)

        await refresh()
        self.assertIs(client.authored_quest_frame(), baseline)

        game[section]["items"][source]["transform"]["position"][2] += 20
        await refresh()
        self.assertEqual(client.authored_quest_frame(), frame)
        self.assertEqual(baseline["items"][source]["transform"]["position"][2], 17)

        del game[section]
        await refresh()
        self.assertIsNone(client.authored_quest_frame())

    def test_snapshot_projects_private_bags_and_resident_drop_rows_once(self):
        record = service.native_guest_drop_record
        host = service.Host(SimpleNamespace(status=lambda: {"world": {}}), Mock(generation="a" * 32),
                            "test", None, "127.0.0.1", 7777, False, None,
                            native_backend="cpp", native_events=False, native_guest=False, native_zones=True)
        host.roles = lambda: {"host": "host", "guest": "alice", "guest2": "bob"}
        host.last_game = {"state": "hosting", "map": OBSERVATORY, record.CAPABILITY: 1,
                          service.NATIVE_RESIDENT_HOST_STATUS: True}
        stash = {"position": {"map": OBSERVATORY, "location": [0, 0, 0]}, "count": 1, "claimed": False}
        host.party["native_backpacks"] = {
            "alice-bag": {"owner_id": "alice", **stash},
            "bob-bag": {"owner_id": "bob", **stash},
        }
        drop = "a" * 32
        host.party[record.STATE] = {drop: {
            "owner": "alice", "guid": "B" * 32, "quantity": 1, "class_path": record.ITEM,
            "map": OBSERVATORY, "location": [0, 0, 0], "claim_id": None,
        }}
        identity = native_world_loot.player_drop_identity(drop)
        host.resident_drops.origins[identity] = service.resident_drops.DropOrigin(
            drop, host.zone_epoch, "alice", "stock actor", 4)
        host.resident_drops.bodies[drop] = host.zone_epoch, 27
        host.resident_drops.motion[drop] = 9, service.resident_drops.Motion.SETTLED, {
            "position": [0, 0, 0], "rotation": [0, 0, 0], "scale": [1, 1, 1],
        }, 0.
        with (patch.object(service.native_guest_drop, "visible_drops",
                           wraps=service.native_guest_drop.visible_drops) as drops,
              patch.object(service.native_inventory_death, "visible_bags",
                           wraps=service.native_inventory_death.visible_bags) as bags):
            view = host.snapshot_for_guest("guest-id", "guest")["gameplay"]
            drops.assert_called_once_with(host.party, OBSERVATORY)
            bags.assert_called_once_with(host.party, "alice")
        self.assertEqual(set(view["native_backpacks"]), {"alice-bag"})
        self.assertEqual(view[record.STATE][drop]["local_actor"], "stock actor")
        self.assertEqual(view[record.STATE][drop]["pose_sequence"], 9)
        other = host.snapshot_for_guest("other-id", "guest2")["gameplay"]
        self.assertEqual(set(other["native_backpacks"]), {"bob-bag"})
        self.assertNotIn("local_actor", other[record.STATE][drop])
        self.assertEqual(other[record.STATE][drop]["stock_reference"], 27)
        self.assertEqual(other[record.STATE][drop]["stock_ammo"], 4)
        public = host.public_gameplay()
        self.assertEqual(set(public["native_backpacks"]), {"alice-bag", "bob-bag"})
        self.assertNotIn("pose_sequence", public[record.STATE][drop])

    async def test_resident_drop_updates_preserve_claims_and_fall_back_without_a_base(self):
        snapshot, record = gameplay_snapshot, service.native_guest_drop_record
        epoch = "a" * 32
        drops = {}
        for index in range(1, record.MAX_ACTIVE + record.MAX_ACTIVE_ENEMY_PER_MAP + 1):
            drop_id = f"{index:032x}"
            enemy = index > record.MAX_ACTIVE
            row = {
                "owner": "host" if enemy else "guest", "guid": f"{index:032X}", "quantity": 1, "class_path": record.ITEM,
                "map": OBSERVATORY, "location": [index * 100, 0, 0], "claim_id": None,
                "escrow": {"map": OBSERVATORY, "slot": f"SFCoop_{drop_id}"},
            }
            if enemy:
                row["enemy"] = True
            drops[drop_id] = row
        stock_drops = service.resident_drops.HostDrops()
        host = SimpleNamespace(stopping=False, native_guest=False, transitioning=False, zone_epoch=epoch,
                               departure_reports=None, map_preflight=None, gameplay_snapshots=snapshot.HostSnapshots(),
                               authenticated_guest=Mock(return_value=("guest", "guest")),
                               last_game={"state": "hosting", "map": OBSERVATORY},
                               party={record.STATE: drops})
        host.snapshot_for_guest = lambda *_: {
            "ok": True, "gameplay": {"players": {}, record.STATE: stock_drops.view(host, "guest")},
            "zone_epoch": host.zone_epoch, "zone": OBSERVATORY, "viewer_role": "guest", "travel_in_progress": False,
        }
        requests, replies = [], []

        async def request(payload, *, timeout):
            requests.append(payload)
            reply = service.Host.guest_request(host, "capable", payload)
            frame = service.link._encode_response(reply, snapshot=True)
            replies.append(service.link._decode_response(frame)["result"])
            return replies[-1]

        guest = self.guest(AsyncMock(side_effect=request))

        async def refresh():
            guest.next_snapshot = 0
            await guest.refresh_gameplay(project=False)

        await refresh()
        self.assertEqual(requests[-1], BASELINE_REQUEST)
        reader = snapshot.ClientSnapshots()
        older_host_reply = replies[-1].copy()
        older_host_reply.pop(snapshot.DROP_UPDATES)
        reader.read(older_host_reply)
        self.assertFalse(reader.compact_deltas)

        legacy_request = {"action": "snapshot", snapshot.BASE: "", snapshot.ROW_UPDATES: True}
        legacy = service.Host.guest_request(host, "legacy", legacy_request)
        moved, claimed = tuple(drops)[:2]
        identity = native_world_loot.player_drop_identity(moved)
        stock_drops.origins[identity] = service.resident_drops.DropOrigin(moved, epoch, "guest", "the-origin-actor", 4)
        pose = {"position": [514., 127., 215.], "rotation": [0., 30., 90.], "scale": [1., 1., 1.]}
        self.assertTrue(stock_drops.move(host, "guest", epoch, identity, 17, False, pose))
        drops[claimed].update(claim_id="b" * 32, claimed_by="host")
        del drops[claimed]["escrow"]
        await refresh()
        self.assertNotIn(snapshot.DROP_UPDATES, requests[-1])
        compact = replies[-1]
        expected = stock_drops.view(host, "guest")
        delta = compact[snapshot.DELTA]
        self.assertEqual(delta[snapshot.ROW_CHANGES][record.STATE], {"changed": {moved: expected[moved]},
                                                                   "removed": [claimed]})
        self.assertNotIn(record.STATE, delta["changed"])
        self.assertEqual(guest.gameplay[record.STATE], expected)
        with self.assertRaisesRegex(RuntimeError, "no matching baseline"):
            reader.read(compact)

        legacy_request[snapshot.BASE] = legacy[snapshot.REVISION]
        legacy = service.Host.guest_request(host, "legacy", legacy_request)
        self.assertEqual(legacy[snapshot.DELTA]["changed"][record.STATE], expected)
        encode = service.link._encode_response
        self.assertLess(len(encode(compact, snapshot=True)), len(encode(legacy, snapshot=True)) / 2)

        drops.clear()
        await refresh()
        self.assertEqual(replies[-1][snapshot.DELTA]["changed"][record.STATE], {})
        self.assertEqual(guest.gameplay[record.STATE], {})

        guest.gameplay_snapshots.clear()
        await refresh()
        self.assertEqual(requests[-1], BASELINE_REQUEST)
        self.assertEqual(replies[-1]["gameplay"][record.STATE], {})

    def test_snapshot_rejects_a_world_delta_without_the_host_advertising_it(self):
        client = gameplay_snapshot.ClientSnapshots()
        client.read({"gameplay": {"host_world": {"native_scene": {"game_seconds": 8}}},
                     gameplay_snapshot.REVISION: "a" * 32, gameplay_snapshot.ROW_UPDATES: True})
        with self.assertRaisesRegex(RuntimeError, "no matching baseline"):
            client.read({
                gameplay_snapshot.BASE: "a" * 32, gameplay_snapshot.REVISION: "b" * 32,
                gameplay_snapshot.ROW_UPDATES: True, gameplay_snapshot.WORLD_UPDATES: True,
                gameplay_snapshot.DELTA: {"changed": {}, "removed": [], gameplay_snapshot.ROW_CHANGES: {
                    "host_world": {"changed": {"native_scene": {"game_seconds": 9}}, "removed": []},
                }},
            })
        self.assertIsNone(client.base)
        self.assertFalse(client.row_updates)
        self.assertFalse(client.world_updates)

    async def test_idle_scalar_updates_preserve_vitals_weather_and_door_ordering(self):
        snapshot = gameplay_snapshot
        epoch = "a" * 32
        clock = {"map": OBSERVATORY, "mode": "sample", "epoch": epoch, "sequence": 35,
                 "game_seconds": 123.0, "sun_intensity": 290.12, "sky_r": 0.2961, "wind": 2.5, "rain": 0}
        health = {"map": OBSERVATORY, "epoch": epoch, "owner": "verified-guest-character-id", "health": 88.75,
                  "food": 124.756, "maximum": 250, "stim": 0, "rads": 0, "regen": 190.14}
        actor = f"{OBSERVATORY}.Observitory_P:PersistentLevel.Door_Wood_C_10"
        doors = {"map": OBSERVATORY, "epoch": epoch, "sequence": 28,
                 "doors": {actor: {"open": False, "locked": True, "broken": False, "yaw": 90.4}}}
        gameplay = {"players": {}, "host_world": {"native_world_view": clock, "native_seed": {"value": 42}},
                    "native_guest_health": health, native_stock_door.KEY: doors}
        host = SimpleNamespace(stopping=False, native_guest=False, transitioning=False, zone_epoch=epoch,
                               departure_reports=None, map_preflight=None, gameplay_snapshots=snapshot.HostSnapshots(),
                               authenticated_guest=Mock(return_value=("guest", "character")))
        host.snapshot_for_guest = lambda *_: {"ok": True, "gameplay": gameplay.copy(), "zone_epoch": epoch,
                                             "zone": OBSERVATORY, "viewer_role": "guest", "travel_in_progress": False}
        requests, replies = [], []

        async def request(payload, *, timeout):
            requests.append(payload)
            replies.append(service.Host.guest_request(host, "new", payload))
            return service.link._decode_response(service.link._encode_response(replies[-1], snapshot=True))["result"]

        client = self.guest(AsyncMock(side_effect=request))
        await client.refresh_gameplay(project=False)
        self.assertEqual(requests[-1], BASELINE_REQUEST)
        older = {"action": "snapshot", snapshot.BASE: "", snapshot.ROW_UPDATES: True, snapshot.WORLD_UPDATES: True}
        baseline = service.Host.guest_request(host, "old", older)
        health["food"] = 123.942
        health.pop("stim")
        clock.update(sequence=65, game_seconds=124.113)
        doors["sequence"] = 59
        client.gameplay["native_guest_health"]["health"] = 0
        client.next_snapshot = 0
        await client.refresh_gameplay(project=False)
        self.assertEqual(requests[-1][snapshot.FIELD_UPDATES], snapshot.DEVICE_STATE_LEVEL)
        result = replies[-1]
        delta = result[snapshot.DELTA]
        self.assertEqual(delta[snapshot.FIELD_CHANGES], {
            "native_guest_health": {"changed": {"food": 123.942}, "removed": ["stim"]},
            "native_world_view": {"changed": {"sequence": 65, "game_seconds": 124.113}, "removed": []},
        })
        self.assertEqual(delta[snapshot.ROW_CHANGES][native_stock_door.KEY], {"changed": {}, "removed": [], "sequence": 59})
        self.assertEqual(client.gameplay, gameplay)
        old_reply = service.Host.guest_request(host, "old", {**older, snapshot.BASE: baseline[snapshot.REVISION]})
        self.assertNotIn(snapshot.FIELD_CHANGES, old_reply[snapshot.DELTA])
        stats = service.link._TransportStatistics()
        reduced = service.link._encode_response(result, snapshot=True, stats=stats)
        self.assertLess(len(reduced), len(service.link._encode_response(old_reply, snapshot=True)))
        self.assertEqual(stats.snapshot_field_delta_responses, 1)

        # A sibling change must survive even when the nested clock itself is a field patch.
        gameplay["host_world"]["native_seed"] = {"value": 44}
        clock["wind"] = 0
        client.next_snapshot = 0
        await client.refresh_gameplay(project=False)
        self.assertEqual(client.gameplay, gameplay)

    def test_scene_field_delta_reuses_scoped_baseline_without_repeating_saved_scene(self):
        snapshot = gameplay_snapshot
        epoch = "a" * 32
        storm = "/Game/Classes/Weather/Storms/LightningStorm_BP.LightningStorm_BP_C"
        scene = {
            "active_map": OBSERVATORY, "saved_level": "Observitory_P", "entrance": "MainMenu",
            "rest_level": "Observitory_P", "bed": "", "instance_seed": 162252.0, "game_seconds": 111009.743,
            "weather_offset": -4909.0, "ongoing_storm": False, "artifact_area_count": 1.0,
            "temporary_activation_count": 0.0, "storm_activation_count": 0.0, "storm_seed": 1390786806.0,
            "storm_activated": False, "storm_class": storm, "status": "ok", "message": "",
        }
        world_view = {"map": OBSERVATORY, "mode": "sample", "epoch": epoch, "sequence": 20,
                      "game_seconds": 111009.743, "sun_intensity": 290, "rain": 0}
        world = {"native_scene": scene, "native_world_view": world_view, "native_seed": {"value": 42}}
        gameplay = {"players": {}, "host_world": world}
        host = snapshot.HostSnapshots()
        client = snapshot.ClientSnapshots()
        older_client = snapshot.ClientSnapshots()

        def refresh(peer, base, fields, *, visit=epoch):
            reply = host.encode(peer, "character", base, {
                "ok": True, "zone_epoch": visit, "zone": OBSERVATORY, "viewer_role": "guest",
                "travel_in_progress": False, "gameplay": deepcopy(gameplay),
            }, row_updates=True, world_updates=True, field_updates=fields)
            wire = service.link._encode_response(reply, snapshot=True)
            return service.link._decode_response(wire)["result"], wire

        first, _ = refresh("new", "", False)
        older_first, _ = refresh("old", "", False)
        del older_first[snapshot.SCENE_FIELD_UPDATES]
        self.assertEqual(client.read(first), gameplay)
        self.assertEqual(older_client.read(older_first), gameplay)
        self.assertTrue(client.scene_field_updates)
        self.assertFalse(older_client.scene_field_updates)
        self.assertTrue(older_client.field_updates)
        scene["game_seconds"] = 111010.25
        world_view.update(sequence=21, game_seconds=111010.25)
        del world["native_seed"]
        abandoned, _ = refresh("new", client.base, snapshot.SCENE_FIELD_LEVEL)
        self.assertNotIn(snapshot.SCENE_FIELD_UPDATES, abandoned)
        self.assertEqual(abandoned[snapshot.DELTA][snapshot.FIELD_CHANGES], {
            "native_scene": {"changed": {"game_seconds": 111010.25}, "removed": []},
            "native_world_view": {"changed": {"sequence": 21, "game_seconds": 111010.25}, "removed": []},
        })
        self.assertEqual(abandoned[snapshot.DELTA][snapshot.ROW_CHANGES], {
            "host_world": {"changed": {}, "removed": ["native_seed"]},
        })
        scene["game_seconds"] = 111010.753
        world_view.update(sequence=22, game_seconds=111010.753)
        latest, compact = refresh("new", client.base, snapshot.SCENE_FIELD_LEVEL)
        legacy, full_scene = refresh("old", older_client.base, True)
        self.assertNotIn("native_scene", legacy[snapshot.DELTA][snapshot.FIELD_CHANGES])
        self.assertIs(legacy[snapshot.FIELD_UPDATES], True)
        self.assertEqual(client.read(latest), gameplay)
        self.assertEqual(older_client.read(legacy), gameplay)
        self.assertTrue(client.scene_field_updates)
        self.assertLess(len(compact), len(full_scene))

        new_visit, _ = refresh("new", client.base, snapshot.SCENE_FIELD_LEVEL, visit="b" * 32)
        self.assertNotIn(snapshot.DELTA, new_visit)
        self.assertEqual(client.read(new_visit), gameplay)
        with self.assertRaisesRegex(RuntimeError, "no matching baseline"):
            client.read(latest)
        self.assertIsNone(client.base)
        self.assertFalse(client.scene_field_updates)

    def test_snapshot_rejects_a_field_update_that_overlaps_its_world_row(self):
        snapshot = gameplay_snapshot
        client = snapshot.ClientSnapshots()
        client.read({"gameplay": {"host_world": {"native_world_view": {"game_seconds": 8}}},
                     snapshot.REVISION: "a" * 32, snapshot.ROW_UPDATES: True, snapshot.WORLD_UPDATES: True,
                     snapshot.FIELD_UPDATES: True})
        with self.assertRaisesRegex(RuntimeError, "no matching baseline"):
            client.read({snapshot.BASE: "a" * 32, snapshot.REVISION: "b" * 32,
                         snapshot.DELTA: {"changed": {}, "removed": [],
                                          snapshot.ROW_CHANGES: {"host_world": {"changed": {}, "removed": ["native_world_view"]}},
                                          snapshot.FIELD_CHANGES: {"native_world_view": {"changed": {"game_seconds": 9}, "removed": []}}}})
        self.assertIsNone(client.base)

    def test_sparse_journal_patch_preserves_other_world_fields_and_older_peers(self):
        snapshot = gameplay_snapshot
        journal_key = native_stock_quest_journal.KEY
        field = "native_stock_quest_journal_rows"
        journal = {
            "rows": {f"Quest_{index}": [1, 3] for index in range(80)},
            "flags": {"Opened_Shed": 1}, "notes": ["#Survey;Survey;First entry"],
        }
        scene = {f"field{index}": index for index in range(20)}
        gameplay = {"players": {}, "host_world": {journal_key: journal, "native_scene": scene, "native_seed": {"value": 42}}}
        host = snapshot.HostSnapshots()

        def exchange(peer, base, level):
            reply = host.encode(peer, peer, base, {"ok": True, "zone_epoch": "a" * 32, "zone": OBSERVATORY,
                                                   "viewer_role": "guest", "gameplay": deepcopy(gameplay)},
                                field_updates=level)
            wire = service.link._encode_response(reply, snapshot=True)
            return service.link._decode_response(wire)["result"], len(wire)

        new, old = snapshot.ClientSnapshots(), snapshot.ClientSnapshots()
        first, _ = exchange("new", "", False)
        legacy, _ = exchange("old", "", False)
        del legacy[snapshot.JOURNAL_ROW_UPDATES]
        self.assertEqual(new.read(first), gameplay)
        self.assertEqual(old.read(legacy), gameplay)
        self.assertTrue(new.journal_row_updates)
        self.assertFalse(old.journal_row_updates)
        journal["rows"]["Quest_50"][0] = 2
        del journal["rows"]["Quest_21"], journal["flags"], gameplay["host_world"]["native_seed"]
        journal["notes"].append("#Follow-up;Follow-up;Second entry")
        scene["field12"] = 47
        reply, size = exchange("new", new.base, snapshot.JOURNAL_ROW_LEVEL)
        previous, old_size = exchange("old", old.base, snapshot.COMPACT_DELTA_LEVEL)
        delta = reply[snapshot.DELTA]
        self.assertNotIn(field, previous[snapshot.DELTA].get(snapshot.FIELD_CHANGES, {}))
        self.assertEqual(delta[snapshot.FIELD_CHANGES][field], {
            "changed": {"Quest_50": [2, 3]}, "removed": ["Quest_21"],
            "journal": {"changed": {"notes": journal["notes"]}, "removed": ["flags"]},
        })
        self.assertEqual(delta[snapshot.FIELD_CHANGES]["native_scene"], {"changed": {"field12": 47}, "removed": []})
        self.assertEqual(new.read(reply), gameplay)
        self.assertEqual(old.read(previous), gameplay)
        self.assertLess(size, old_size)

        journal["flags"] = {"Opened_North_Gate": 1}
        metadata_only, _ = exchange("new", new.base, snapshot.JOURNAL_ROW_LEVEL)
        self.assertEqual(metadata_only[snapshot.DELTA][snapshot.FIELD_CHANGES][field], {
            "changed": {}, "removed": [], "journal": {"changed": {"flags": journal["flags"]}, "removed": []},
        })
        self.assertEqual(new.read(metadata_only), gameplay)

        invalid = snapshot.ClientSnapshots()
        invalid.read(first)
        contaminated = deepcopy(reply)
        contaminated[snapshot.DELTA][snapshot.FIELD_CHANGES][field]["journal"]["changed"]["rows"] = {}
        with self.assertRaisesRegex(RuntimeError, "no matching baseline"):
            invalid.read(contaminated)

    def test_sparse_actor_rosters_recover_lost_updates_and_preserve_scoped_order(self):
        snapshot = gameplay_snapshot
        area = OBSERVATORY
        visit = "a" * 32
        canisters = sorted(f"/CoopPack/Maps/{room}.{room}:PersistentLevel.Prop_FuelDrum_C_{i:03d}:0"
                           for room in ("Depot-A", "Depot-B") for i in range(45))
        canisters.append("Prop_FuelDrum_C_007:1")
        sections = {
            "native_destructible_roster": [f"WoodBarricade_BP_C_{i:03d}" for i in range(120)],
            "native_resident_electrodes": [f"p{area}.Observitory_P:PersistentLevel.Electrode_BP_C_{i}:0"
                                           for i in sorted(range(90), key=str)],
            "native_mobile_canisters": canisters,
            "native_acid_pools": [f"AcidPool_BP_C_{i}:a" for i in sorted(range(48), key=str)],
        }
        gameplay = {"players": {}, **{name: {"map": area, "epoch": visit, "actors": rows}
                                      for name, rows in sections.items()}}
        host = snapshot.HostSnapshots()
        reader, old = snapshot.ClientSnapshots(), snapshot.ClientSnapshots()

        def exchange(peer, base, capability):
            reply = host.encode(peer, peer, base, {"ok": True, "zone_epoch": visit, "zone": area, "viewer_role": "guest",
                                                   "travel_in_progress": False, "gameplay": gameplay.copy()},
                                field_updates=capability)
            wire = service.link._encode_response(reply, snapshot=True)
            return service.link._decode_response(wire)["result"], len(wire)

        first, _ = exchange("guest", "", False)
        reader.read(first)
        older_full, _ = exchange("older", "", False)
        del older_full[snapshot.ROSTER_UPDATES]
        old.read(older_full)
        self.assertTrue(reader.roster_updates)
        self.assertFalse(old.roster_updates)
        sections["native_destructible_roster"].pop(3)
        lost, _ = exchange("guest", reader.base, snapshot.ROSTER_LEVEL)
        for name, rows in sections.items():
            if name != "native_destructible_roster":
                rows[7] = rows[7][:-1] + ("f" if name == "native_acid_pools" else "1")
        sections["native_destructible_roster"].append("WoodBarricade_BP_C_240")
        reply, size = exchange("guest", reader.base, snapshot.ROSTER_LEVEL)
        legacy, legacy_size = exchange("older", old.base, snapshot.JOURNAL_ROW_LEVEL)
        self.assertEqual(lost[snapshot.BASE], reply[snapshot.BASE])
        self.assertEqual(set(reply[snapshot.DELTA][snapshot.ROSTER_CHANGES]), sections.keys())
        self.assertEqual(reply[snapshot.DELTA][snapshot.ROSTER_CHANGES]["native_mobile_canisters"],
                         {"changed": [canisters[7]], "removed": []})
        self.assertNotIn(snapshot.ROSTER_CHANGES, legacy[snapshot.DELTA])
        displayed = reader.read(reply)
        self.assertEqual(displayed, gameplay)
        self.assertEqual(old.read(legacy), gameplay)
        self.assertLess(size, legacy_size)
        # A display-side edit leaves the baseline for the next reply intact.
        displayed["native_acid_pools"]["actors"].clear()
        after_edit, _ = exchange("guest", reader.base, snapshot.ROSTER_LEVEL)
        self.assertEqual(reader.read(after_edit), gameplay)

        bad = snapshot.ClientSnapshots()
        bad.read(first)
        corrupted = deepcopy(reply)
        section = "native_mobile_canisters"
        corrupted[snapshot.DELTA][snapshot.ROSTER_CHANGES][section]["removed"] = ["wrong_actor"]
        with self.assertRaisesRegex(RuntimeError, "no matching baseline"):
            bad.read(corrupted)
        self.assertIsNone(bad.base)
        visit = "b" * 32
        for name in sections:
            gameplay[name]["epoch"] = visit
        changed_visit, _ = exchange("guest", reader.base, snapshot.ROSTER_LEVEL)
        self.assertNotIn(snapshot.DELTA, changed_visit)
        self.assertEqual(reader.read(changed_visit), gameplay)

    async def test_health_sample_advances_without_retiring_the_last_acknowledged_gameplay(self):
        snapshot = gameplay_snapshot
        section = "native_guest_health"
        epoch = "a" * 32
        health = {"map": OBSERVATORY, "epoch": epoch, "owner": "character", "sequence": 5,
                  "health": 40, "maximum": 100, "regen": 80, "food": 90}
        world = {"opened": False}
        gameplay = {section: health, "host_world": world}
        host = snapshot.HostSnapshots()
        sent, received = [], []

        def encode(base, level, peer="peer"):
            reply = host.encode(peer, "character", base, {"ok": True, "zone_epoch": epoch, "zone": OBSERVATORY,
                                "viewer_role": "guest", "travel_in_progress": False, "gameplay": gameplay.copy()},
                                field_updates=level)
            return service.link._decode_response(service.link._encode_response(reply, snapshot=True))["result"]

        async def request(payload, *, timeout):
            sent.append(payload)
            received.append(encode(payload.get(snapshot.BASE, ""), payload.get(snapshot.FIELD_UPDATES)))
            return received[-1]

        client = self.guest(AsyncMock(side_effect=request))

        async def refresh():
            client.next_snapshot = 0
            await client.refresh_gameplay(project=False)

        await refresh()
        base = client.gameplay_snapshots.base
        client.guest_personal_actions.health_after = 10
        health["sequence"] = 10
        await refresh()
        self.assertEqual(sent[-1][snapshot.FIELD_UPDATES], snapshot.DEVICE_STATE_LEVEL)
        self.assertEqual(received[-1][snapshot.HEALTH_SEQUENCE], 10)
        self.assertEqual(received[-1][snapshot.DELTA], {"changed": {}, "removed": []})
        self.assertEqual(client.gameplay_snapshots.base, base)
        self.assertFalse(client.guest_personal_actions.can_project_health(client.gameplay[section]))

        health["sequence"] = 11
        world["opened"] = True
        abandoned = encode(base, snapshot.HEALTH_SEQUENCE_LEVEL)
        health["sequence"] = 12
        client.gameplay[section]["health"] = 0
        await refresh()
        self.assertEqual(received[-1][snapshot.REVISION], abandoned[snapshot.REVISION])
        self.assertEqual(received[-1][snapshot.BASE], base)
        self.assertEqual(received[-1][snapshot.HEALTH_SEQUENCE], 12)
        self.assertTrue(client.gameplay["host_world"]["opened"])
        self.assertEqual(client.gameplay[section], health)
        self.assertTrue(client.guest_personal_actions.can_project_health(client.gameplay[section]))

        # A guest that processed the first delayed reply must still be able
        # to acknowledge it without asking for another full scene.
        delayed = snapshot.ClientSnapshots()
        delayed.read(received[0])
        self.assertEqual(delayed.read(abandoned)[section]["sequence"], 11)
        followup = encode(delayed.base, snapshot.HEALTH_SEQUENCE_LEVEL)
        self.assertEqual(followup[snapshot.BASE], delayed.base)
        self.assertEqual(followup[snapshot.DELTA], {"changed": {}, "removed": []})
        self.assertEqual(delayed.read(followup)[section], health)

        health.update(sequence=13, health=52)
        await refresh()
        self.assertNotIn(snapshot.HEALTH_SEQUENCE, received[-1])
        self.assertEqual(client.gameplay[section], health)

        legacy = snapshot.ClientSnapshots()
        baseline = encode("", False, "older")
        del baseline[snapshot.HEALTH_SEQUENCE_UPDATES]
        legacy.read(baseline)
        health["sequence"] = 14
        reply = encode(legacy.base, snapshot.ROSTER_LEVEL, "older")
        self.assertNotIn(snapshot.HEALTH_SEQUENCE, reply)
        self.assertEqual(legacy.read(reply)[section], health)

        epoch = "b" * 32
        health.update(epoch=epoch, sequence=1)
        await refresh()
        self.assertNotIn(snapshot.DELTA, received[-1])
        self.assertEqual(client.gameplay[section], health)

    def test_placed_pickup_deltas_preserve_exact_occurrences_and_replenishment(self):
        snapshot = gameplay_snapshot
        section = native_resident_placed_pickup.FRAME
        host = snapshot.HostSnapshots()
        guest, legacy = snapshot.ClientSnapshots(), snapshot.ClientSnapshots()
        item_class = "/Game/Classes/Items/Bandage_BP.Bandage_BP_C"
        names = [f"{OBSERVATORY}.Observitory_P:PersistentLevel.Bandage_BP_C_{n}" for n in range(40)]
        pickups = {"session": "1" * 32, "map": OBSERVATORY, "epoch": "a" * 32,
                   "items": dict.fromkeys(names[:20], item_class),
                   "replenished": dict.fromkeys(names[20:39], item_class)}
        gameplay = {section: pickups, "players": {}}

        def exchange(reader, peer, level):
            reply = host.encode(peer, "character", reader.base or "", {
                "ok": True, "zone_epoch": pickups["epoch"], "zone": pickups["map"], "viewer_role": "guest",
                "travel_in_progress": False, "gameplay": gameplay.copy(),
            }, field_updates=level)
            wire = service.link._encode_response(reply, snapshot=True)
            return service.link._decode_response(wire)["result"], len(wire)

        baseline, _ = exchange(guest, "guest", False)
        self.assertEqual(guest.read(baseline), gameplay)
        legacy_baseline, _ = exchange(legacy, "legacy", False)
        del legacy_baseline[snapshot.PLACED_PICKUP_UPDATES]
        self.assertEqual(legacy.read(legacy_baseline), gameplay)
        self.assertTrue(legacy.health_sequence_updates)
        self.assertFalse(legacy.placed_pickup_updates)

        pickups["replenished"][names[0]] = pickups["items"].pop(names[0])
        abandoned, _ = exchange(guest, "guest", snapshot.PLACED_PICKUP_LEVEL)
        pickups["items"][names[20]] = pickups["replenished"].pop(names[20])
        new, new_size = exchange(guest, "guest", snapshot.PLACED_PICKUP_LEVEL)
        old, old_size = exchange(legacy, "legacy", snapshot.HEALTH_SEQUENCE_LEVEL)
        self.assertEqual(new[snapshot.BASE], baseline[snapshot.REVISION])
        self.assertNotEqual(new[snapshot.REVISION], abandoned[snapshot.REVISION])
        self.assertEqual(new[snapshot.DELTA][snapshot.FIELD_CHANGES], {
            "native_placed_pickup_items": {"changed": {names[20]: item_class}, "removed": [names[0]]},
            "native_placed_pickup_replenished": {"changed": {names[0]: item_class}, "removed": [names[20]]},
        })
        self.assertEqual(old[snapshot.DELTA]["changed"][section], pickups)
        self.assertLess(new_size, old_size)
        self.assertEqual(guest.read(new), gameplay)
        self.assertEqual(legacy.read(old), gameplay)

        del pickups["replenished"]
        pickups["items"][names[-1]] = item_class
        new, _ = exchange(guest, "guest", snapshot.PLACED_PICKUP_LEVEL)
        self.assertEqual(new[snapshot.DELTA][snapshot.ROW_CHANGES][section]["removed"], ["replenished"])
        self.assertEqual(guest.read(new), gameplay)
        pickups["replenished"] = {names[1]: pickups["items"].pop(names[1])}
        new, _ = exchange(guest, "guest", snapshot.PLACED_PICKUP_LEVEL)
        self.assertEqual(guest.read(new), gameplay)

        pickups["session"] = "2" * 32
        pickups["items"].pop(names[2])
        new, _ = exchange(guest, "guest", snapshot.PLACED_PICKUP_LEVEL)
        self.assertEqual(new[snapshot.DELTA]["changed"][section], pickups)
        self.assertEqual(guest.read(new), gameplay)
        pickups.update(epoch="b" * 32, map=CROSSROADS, items={})
        del pickups["replenished"]
        new, _ = exchange(guest, "guest", snapshot.PLACED_PICKUP_LEVEL)
        self.assertNotIn(snapshot.DELTA, new)
        self.assertEqual(guest.read(new), gameplay)

    def test_placed_pickup_delta_rejects_unnegotiated_fields_and_changed_visit_metadata(self):
        snapshot = gameplay_snapshot
        section = native_resident_placed_pickup.FRAME
        epoch = "a" * 32
        scope = {"zone_epoch": epoch, "zone": OBSERVATORY, "viewer_role": "guest", "travel_in_progress": False}
        host = snapshot.HostSnapshots()
        full = host.encode("guest", "character", "", {**scope, "gameplay": {section: {
            "session": "1" * 32, "epoch": epoch, "map": OBSERVATORY, "items": {"x": "item"},
        }}})
        cases = (
            (False, scope, {snapshot.FIELD_CHANGES: {
                "native_placed_pickup_items": {"changed": {}, "removed": ["x"]},
            }}),
            (True, {**scope, "zone_epoch": "b" * 32}, {snapshot.FIELD_CHANGES: {
                "native_placed_pickup_items": {"changed": {}, "removed": ["x"]},
            }}),
            (True, scope, {snapshot.ROW_CHANGES: {
                section: {"changed": {"session": "2" * 32}, "removed": []},
            }}),
            (True, scope, {snapshot.ROW_CHANGES: {
                section: {"changed": {}, "removed": ["items"]},
            }}),
        )
        for supported, reply_scope, patch in cases:
            with self.subTest(supported=supported, scope=reply_scope, patch=patch):
                reader = snapshot.ClientSnapshots()
                reader.read({**full, snapshot.PLACED_PICKUP_UPDATES: supported})
                with self.assertRaisesRegex(RuntimeError, "no matching baseline"):
                    reader.read({**reply_scope, snapshot.BASE: reader.base, snapshot.REVISION: "a" * 32,
                                 snapshot.DELTA: {"changed": {}, "removed": [], **patch}})
                self.assertIsNone(reader.base)

    def test_snapshot_rejects_conflicting_unnegotiated_and_malformed_health_samples(self):
        snapshot = gameplay_snapshot
        section = "native_guest_health"
        host = snapshot.HostSnapshots()
        health = {"sequence": 1, "health": 40}
        full = host.encode("guest", "character", "", {"gameplay": {section: health}})
        cases = (
            (True, True, {"changed": {}, "removed": []}),
            (False, 2, {"changed": {}, "removed": []}),
            (True, 2, {"changed": {section: {"sequence": 3}}, "removed": []}),
            (True, 2, {"changed": {}, "removed": [section]}),
            (True, 2, {"changed": {}, "removed": [], snapshot.FIELD_CHANGES: {
                section: {"changed": {"sequence": 3}, "removed": []},
            }}),
        )
        for capable, sequence, delta in cases:
            with self.subTest(negotiated=capable, sequence=sequence, delta=delta):
                reader = snapshot.ClientSnapshots()
                reader.read({**full, snapshot.HEALTH_SEQUENCE_UPDATES: capable})
                with self.assertRaisesRegex(RuntimeError, "no matching baseline"):
                    reader.read({snapshot.BASE: reader.base, snapshot.REVISION: reader.base,
                                 snapshot.HEALTH_SEQUENCE: sequence, snapshot.DELTA: delta})
                self.assertIsNone(reader.base)

    def test_snapshot_rejects_actor_row_changes_that_overlap_a_section_replacement(self):
        section = native_loot.STATE_KEY
        gameplay = {section: {"crate": {"items": []}}}
        client = gameplay_snapshot.ClientSnapshots()
        client.read({"gameplay": gameplay, gameplay_snapshot.REVISION: "a" * 32, gameplay_snapshot.ROW_UPDATES: True})
        with self.assertRaisesRegex(RuntimeError, "no matching baseline"):
            client.read({gameplay_snapshot.BASE: "a" * 32, gameplay_snapshot.REVISION: "b" * 32,
                         gameplay_snapshot.DELTA: {"changed": gameplay, "removed": [], gameplay_snapshot.ROW_CHANGES: {
                             section: {"changed": {}, "removed": ["crate"]},
                         }}})
        self.assertIsNone(client.base)
        self.assertFalse(client.row_updates)

    async def test_refused_projected_pickups_release_only_their_local_preview(self):
        client = self.guest(AsyncMock())
        epoch, item, operation = "a" * 32, "b" * 32, "c" * 32
        scope = ("session", epoch, OBSERVATORY, "guest pawn")
        client.stock_interaction_scope = Mock(return_value=scope)
        client.apply_stock_interaction = AsyncMock(side_effect=ValueError("item_already_claimed"))
        client.bridge.command = AsyncMock()
        for target in (f"world-loot:{epoch}:{item}:2", f"stack-drop:{epoch}:{item}"):
            with self.subTest(target=target):
                client.bridge.command.reset_mock()
                await client.dispatch_stock_interaction(scope, operation, target)
                client.bridge.command.assert_awaited_once_with("native-pickup-cancel-preview", target,
                                                               timeout=.75, update_status=False)

    async def test_pickup_dispatches_while_stock_door_is_waiting_for_its_final_pose(self):
        client = self.guest(AsyncMock())
        actor = f"Door_BP_C {OBSERVATORY}.Observitory_P:PersistentLevel.Door_BP_C_1"
        scope, started, settle = ("session", "epoch", OBSERVATORY, "pawn"), asyncio.Event(), asyncio.Event()
        client.stock_interaction_scope = Mock(return_value=scope)

        async def interaction(_scope, operation, _target):
            if operation == "door":
                started.set()
                await settle.wait()
            return {}

        client.apply_stock_interaction = AsyncMock(side_effect=interaction)
        await client.dispatch_stock_interaction(scope, "door", native_stock_door.TARGET_PREFIX + actor)
        await client.dispatch_stock_interaction(scope, "pick", None)
        await asyncio.wait_for(started.wait(), .5)
        self.assertFalse(client.stock_door_requests[actor].done())
        client.apply_stock_interaction.assert_any_await(scope, "pick", None)
        settle.set()
        await client.stock_door_requests[actor]

    async def test_resident_door_retries_the_same_press_after_link_loss(self):
        area = OBSERVATORY
        actor = f"Door_BP_C {area}.Observitory_P:PersistentLevel.Door_BP_C_1"
        session, epoch, save = "a" * 32, "b" * 32, "c" * 32
        pawn = f"Player_FP_C {area}.Observitory_P:PersistentLevel.Player_FP_C_42"
        scope = session, epoch, area, pawn
        operation = "d" * 32
        target = native_stock_door.TARGET_PREFIX + actor + "|open"
        reply_lost = asyncio.Event()
        for interruption in ("link", "pawn-read", "different-pawn", "different-visit"):
            recover = interruption in ("link", "pawn-read")
            with self.subTest(interruption=interruption):
                client = self.guest(AsyncMock())
                reply_lost.clear()
                client.host_session, client.zone_epoch, client.expected_zone = scope[:3]
                client.last_game = {service.NATIVE_RESIDENT_GUEST_STATUS: True, "state": "connected",
                                    "map": area, "save_scope": save, "pawns": {"local": {"name": pawn}},
                                    "server_connection": True}
                client.guest_inventory_bootstrap.ready = Mock(return_value=True)
                client.bridge.command = AsyncMock()
                client.project_resident_stock_doors = AsyncMock()
                closed = dict(locked=False, broken=False, open=False, pitch=0, yaw=0, roll=0, x=0, y=0, z=0)
                host = SimpleNamespace(
                    zone_epoch=epoch, stopping=False, transitioning=False, native_checkpoint_unsafe=False,
                    last_game={"state": "hosting", "map": area, "sequence": 10,
                               "pawns": {"local": {"name": "host pawn"}}, native_stock_door.KEY: {actor: closed}},
                    native_recipients=lambda: {"guest": {"connected": True, "pawn": pawn}},
                    party={"wipe": None, "players": {"guest": {"downed": False}}, "receipts": {}},
                )
                bridge = SimpleNamespace(command=AsyncMock(return_value={
                    **host.last_game, "sequence": 11, native_stock_door.LOCAL_SCOPE: "host pawn",
                    "ack": {"message": "stock hinged door interaction dispatched closed"},
                }))
                actions = native_stock_door.Interactions()
                attempts = 0

                async def report(request, *, timeout):
                    nonlocal attempts
                    attempts += 1
                    self.assertEqual(request, {"action": native_stock_door.ACTION, "operation_id": operation,
                                               "target": f"{epoch}@{actor}|open", "zone_epoch": epoch})
                    future = asyncio.get_running_loop().create_future()
                    result = await actions.dispatch(host, bridge, "guest", request["target"], operation, future,
                                                    resident=True)
                    if attempts == 1:
                        self.assertIsNone(result)
                        opened = dict(closed, open=True, yaw=90)
                        host.last_game.update(sequence=12, native_stock_doors={actor: opened})
                        actions.settle(host)
                        self.assertTrue(future.result()["ok"])
                        if interruption in ("pawn-read", "different-pawn"):
                            client.last_game["pawns"].clear()
                            client.last_game["native_guest_binding_pending"] = (
                                pawn if recover else pawn.removesuffix("42") + "43")
                        else:
                            client.transport.connected = False
                            client.last_game["state"] = "disconnected"
                        reply_lost.set()
                        raise service.link.LinkError("lost door reply")
                    self.assertEqual(result, host.party["receipts"]["guest"][0]["result"])
                    return {"ok": True, **result}

                client.transport.request.side_effect = report
                task = asyncio.create_task(client.finish_stock_interaction(scope, operation, target, 42))
                try:
                    await asyncio.wait_for(reply_lost.wait(), 1)
                    if interruption == "pawn-read":
                        await asyncio.sleep(.18)
                        self.assertEqual(attempts, 1)
                    if interruption != "different-pawn":
                        self.assertFalse(task.done())
                    client.bridge.command.assert_not_awaited()
                    if recover:
                        client.transport.connected = True
                        client.last_game["state"] = "connected"
                        client.last_game.pop("native_guest_binding_pending", None)
                        client.last_game["pawns"]["local"] = {"name": pawn}
                    elif interruption == "different-visit":
                        client.zone_epoch = "e" * 32
                    await asyncio.wait_for(task, 1)
                    self.assertEqual(attempts, 2 if recover else 1)
                    bridge.command.assert_awaited_once()
                    self.assertEqual(len(host.party["receipts"]["guest"]), 1)
                    client.bridge.command.assert_not_awaited()
                    if recover:
                        frame = host.party["receipts"]["guest"][0]["result"][native_stock_door.DELTA]
                        client.project_resident_stock_doors.assert_awaited_once_with(frame, scope, immediate=True)
                    else:
                        client.project_resident_stock_doors.assert_not_awaited()
                finally:
                    if not task.done():
                        task.cancel()
                        await asyncio.gather(task, return_exceptions=True)

    async def test_refused_resident_door_releases_the_exact_preview_sequence(self):
        client = self.guest(AsyncMock())
        area = OBSERVATORY
        actor = f"Door_BP_C {area}.Observitory_P:PersistentLevel.Door_BP_C_1"
        session, visit, save = "a" * 32, "b" * 32, "c" * 32
        pawn = "Player_FP_C " + area + ".Observitory_P:PersistentLevel.Player_FP_C_42"
        scope = session, visit, area, pawn
        client.last_game["save_scope"] = save
        client.stock_interaction_scope = Mock(return_value=scope)
        client.apply_stock_interaction = AsyncMock(side_effect=ValueError("stock_door_locked"))
        client.bridge.command = AsyncMock()
        await client.finish_stock_interaction(scope, "d" * 32, native_stock_door.TARGET_PREFIX + actor + "|open", 42)
        client.bridge.command.assert_awaited_once_with("native-stock-door-preview-cancel", area,
            "@".join((session, visit, save, pawn)), "42", actor, timeout=.75, update_status=False)

    async def test_ladder_reports_bypass_linked_switches_and_keep_mount_release_order(self):
        for travel in (False, True):
            with self.subTest(travel=travel):
                epoch, pawn = "a" * 32, "Player_FP_C guest"
                latch = f"Prop_Latch_C {OBSERVATORY}.Observitory_P:PersistentLevel.Prop_Latch_C_3"
                mount = "ladder:mount:100,200,300"
                release = "ladder:release:100,200,300"
                inputs = [("latch", service.native_stock_switch.TARGET + latch)]
                switch_sent, finish_mount, mount_cancelled = asyncio.Event(), asyncio.Event(), asyncio.Event()
                ladder_sent = asyncio.Queue()

                async def request(body, *, timeout):
                    operation = body["operation_id"]
                    if operation == "latch":
                        switch_sent.set()
                        await asyncio.Future()
                    self.assertEqual(body["action"], service.native_ladder.ACTION)
                    ladder_sent.put_nowait((operation, body["target"]))
                    if operation == "mount":
                        try:
                            await finish_mount.wait()
                        except asyncio.CancelledError:
                            mount_cancelled.set()
                            raise
                    return {"ok": True}

                client = self.guest(AsyncMock(side_effect=request))
                client.transport.connected = True
                client.host_session, client.zone_epoch, client.expected_zone = "session", epoch, OBSERVATORY
                client.last_game = {"state": "connected", "map": OBSERVATORY, "pawns": {"local": {"name": pawn}}}

                def read_inputs():
                    batch = inputs.copy()
                    inputs.clear()
                    return batch

                client.bridge.stock_interaction_ready.side_effect = lambda **_: bool(inputs)
                client.bridge.interactions.side_effect = read_inputs
                worker = asyncio.create_task(client.run_stock_interactions())
                try:
                    await asyncio.wait_for(switch_sent.wait(), .5)
                    inputs.extend((("mount", mount), ("release", release)))
                    self.assertEqual(await asyncio.wait_for(ladder_sent.get(), .5), ("mount", f"{epoch}@{mount}"))
                    self.assertTrue(ladder_sent.empty())
                    if travel:
                        client.zone_epoch = "b" * 32
                        await asyncio.wait_for(mount_cancelled.wait(), .5)
                        inputs.append(("next-mount", mount))
                        self.assertEqual(await asyncio.wait_for(ladder_sent.get(), .5),
                                         ("next-mount", f"{client.zone_epoch}@{mount}"))
                        self.assertTrue(ladder_sent.empty())
                    else:
                        finish_mount.set()
                        self.assertEqual(await asyncio.wait_for(ladder_sent.get(), .5), ("release", f"{epoch}@{release}"))
                finally:
                    worker.cancel()
                    with self.assertRaises(asyncio.CancelledError):
                        await worker

    async def test_resident_ladder_retries_mount_before_releasing_after_reconnect(self):
        ladder = service.native_ladder
        session, epoch, save = (letter * 32 for letter in "abc")
        area = OBSERVATORY
        pawn = f"Player_FP_C {area}.Observitory_P:PersistentLevel.Player_FP_C_3"
        mount, release = (f"ladder:{edge}:100,200,300" for edge in ("mount", "release"))
        captures = [ladder.INPUT + "\t".join((session, epoch, save, area, pawn, str(index), target)).encode("ascii")
                    for index, target in enumerate((mount, release), 1)]
        for travel in (False, True):
            with self.subTest(travel=travel):
                client = self.guest(AsyncMock())
                client.host_session, client.zone_epoch, client.expected_zone = session, epoch, area
                client.last_game = {service.NATIVE_RESIDENT_GUEST_STATUS: True, "state": "connected", "map": area,
                                    "save_scope": save, "pawns": {"local": {"name": pawn}}}
                client.guest_inventory_bootstrap.ready = Mock(return_value=True)
                client.prop_carry.poll_local_edges = Mock()
                client.publish_resident_drop_motion = Mock()
                client.bridge.stock_interaction_ready.return_value = False
                client.bridge.input_namespace = uuid.NAMESPACE_OID
                for method in ("stock_door_presses", "resident_power_presses", "resident_world_loot_presses",
                               "resident_placed_pickup_presses", "resident_broker_presses", "resident_broker_offers",
                               "resident_drop_inputs"):
                    getattr(client.bridge, method).return_value = []
                pending = captures.copy()

                def collect():
                    presses = pending.copy()
                    pending.clear()
                    return presses

                client.bridge.resident_ladder_records.side_effect = collect
                sent = asyncio.Queue()
                attempts = 0

                async def send(action, operation, target):
                    nonlocal attempts
                    attempts += 1
                    sent.put_nowait((action, operation, target))
                    if attempts == 1:
                        client.transport.connected = False
                        client.last_game["state"] = "disconnected"
                        raise service.link.ActionTimeout("lost mount reply")
                    return {"native_ladder": {"state": "mounted" if target.endswith(mount) else "released"}}

                client.gameplay_action = AsyncMock(side_effect=send)
                worker = asyncio.create_task(client.run_stock_interactions())
                try:
                    first = await asyncio.wait_for(sent.get(), .5)
                    self.assertEqual((first[0], first[2]), (ladder.ACTION, f"{epoch}@{mount}"))
                    await asyncio.sleep(.035)
                    self.assertTrue(sent.empty())
                    active_epoch = "d" * 32 if travel else epoch
                    client.zone_epoch = active_epoch
                    client.last_game["state"] = "connected"
                    client.transport.connected = True
                    if travel:
                        pending.append(ladder.INPUT + "\t".join(
                            (session, active_epoch, save, area, pawn, "3", mount)).encode("ascii"))
                    next_action = await asyncio.wait_for(sent.get(), .5)
                    if travel:
                        self.assertEqual((next_action[0], next_action[2]), (ladder.ACTION, f"{active_epoch}@{mount}"))
                        self.assertNotEqual(next_action[1], first[1])
                        self.assertTrue(sent.empty())
                    else:
                        self.assertEqual(next_action, first)
                        last = await asyncio.wait_for(sent.get(), .5)
                        self.assertEqual((last[0], last[2]), (ladder.ACTION, f"{epoch}@{release}"))
                        self.assertNotEqual(last[1], first[1])
                finally:
                    worker.cancel()
                    with self.assertRaises(asyncio.CancelledError):
                        await worker

    async def test_independent_power_reports_bypass_a_linked_control_and_keep_device_order(self):
        switch = service.native_stock_switch
        epoch = "a" * 32
        scope = ("session", epoch, OBSERVATORY, "guest pawn")
        radio = f"Radio_BP_C {OBSERVATORY}.Observitory_P:PersistentLevel.Radio_BP_C_1"
        lamp = f"Prop_Lantern_C {OBSERVATORY}.Observitory_P:PersistentLevel.Prop_Lantern_C_2"
        latch = f"Prop_Latch_C {OBSERVATORY}.Observitory_P:PersistentLevel.Prop_Latch_C_3"
        inputs = [
            ("latch", switch.TARGET + latch),
            ("radio-on", switch.OUTCOME_TARGET + "1:1:" + radio),
            ("radio-off", switch.PROP_TARGET + radio),
            ("lamp-ignite", switch.IGNITION_TARGET + lamp),
        ]
        sent = []
        lamps_sent, second_radio_sent, release_latch, release_radio = (asyncio.Event() for _ in range(4))

        async def request(body, *, timeout):
            operation = body["operation_id"]
            sent.append(operation)
            if operation == "latch":
                await release_latch.wait()
            elif operation == "radio-on":
                self.assertEqual(body["target"], f"{epoch}@{radio}@1")
                await release_radio.wait()
            elif operation == "radio-off":
                self.assertEqual(body["target"], f"{epoch}@{radio}")
                second_radio_sent.set()
            elif operation == "lamp-ignite":
                self.assertEqual((body["action"], body["target"]), (switch.IGNITE, f"{epoch}@{lamp}"))
                lamps_sent.set()
            return {"ok": True}

        client = self.guest(AsyncMock(side_effect=request))
        client.transport.connected = True
        client.host_session, client.zone_epoch, client.expected_zone = scope[:3]
        client.last_game = {"state": "connected", "map": OBSERVATORY, "pawns": {"local": {"name": scope[3]}}}

        def read_inputs():
            batch = inputs.copy()
            inputs.clear()
            return batch

        client.bridge.stock_interaction_ready.side_effect = lambda **_: bool(inputs)
        client.bridge.interactions.side_effect = read_inputs
        worker = asyncio.create_task(client.run_stock_interactions())
        try:
            await asyncio.wait_for(lamps_sent.wait(), .5)
            self.assertEqual(set(sent), {"latch", "radio-on", "lamp-ignite"})
            self.assertFalse(second_radio_sent.is_set())
            release_radio.set()
            await asyncio.wait_for(second_radio_sent.wait(), .5)
            self.assertFalse(release_latch.is_set())
            self.assertLess(sent.index("radio-on"), sent.index("radio-off"))
            # A queued radio press waiting for a radio response must not be
            # carried into the next visit when its predecessor finishes.
            release_radio.clear()
            inputs.extend((("radio-on", switch.OUTCOME_TARGET + "2:1:" + radio),
                           ("abandoned", switch.OUTCOME_TARGET + "3:0:" + radio)))
            async with asyncio.timeout(.5):
                while sent.count("radio-on") < 2:
                    await asyncio.sleep(.005)
            client.zone_epoch = "b" * 32
            release_radio.set()
            await asyncio.sleep(.035)
            self.assertNotIn("abandoned", sent)
        finally:
            release_latch.set()
            release_radio.set()
            worker.cancel()
            with self.assertRaises(asyncio.CancelledError):
                await worker

    async def test_resident_latch_settles_before_a_later_hinge_press(self):
        switch = service.native_stock_switch
        area = CROSSROADS
        level = f"{area}.CrossRoads_P:PersistentLevel."
        latch = f"Custom-Latch_C {level}Custom-Latch_C_1"
        hinge = f"Door_Wood_04_BP_C {level}Door_Wood_04_BP_C_2"
        television = f"Prop_TV_01_C {level}Prop_TV_01_C_3"
        pawn = f"Player_FP_C {level}Player_FP_C_4"
        session, visit, save = (bit * 32 for bit in "abc")
        scope = session, visit, area, pawn
        identity = session, visit, save, area, pawn
        doors = [(*identity, 21, native_stock_door.TARGET_PREFIX + hinge + "|open")]
        power = [(identity, 20, f"{switch.LINKED_OUTCOME_TARGET}20:0:{latch}"),
                 (identity, 22, f"{switch.OUTCOME_TARGET}22:1:{television}")]
        latch_operations = []
        latch_started, latch_settled, television_sent, door_sent = (asyncio.Event() for _ in range(4))

        def drain(pending):
            batch = pending.copy()
            pending.clear()
            return batch

        async def action(action, operation, target):
            if (action, target) == (switch.REPORT, latch + "@0"):
                latch_operations.append(operation)
                latch_started.set()
                if len(latch_operations) == 1:
                    raise ValueError(switch.LATCH_PENDING)
                await latch_settled.wait()
            elif (action, target) == (switch.REPORT, television + "@1"):
                television_sent.set()
            elif (action, target) == (native_stock_door.ACTION, hinge + "|open"):
                self.assertTrue(latch_settled.is_set())
                door_sent.set()
            else:
                self.fail(f"Unexpected control {action} {target}")
            return {}

        client = self.guest(AsyncMock())
        client.host_session, client.zone_epoch, client.expected_zone = scope[:3]
        client.last_game = {service.NATIVE_RESIDENT_GUEST_STATUS: True, "state": "connected", "map": area,
                            "save_scope": save, "pawns": {"local": {"name": pawn}}}
        client.guest_inventory_bootstrap.ready = Mock(return_value=True)
        client.bridge.input_namespace = uuid.UUID(int=1)
        client.bridge.stock_interaction_ready.return_value = False
        client.bridge.stock_door_presses.side_effect = lambda: drain(doors)
        client.bridge.resident_power_presses.side_effect = lambda: drain(power)
        for field in ("resident_world_loot_presses", "resident_placed_pickup_presses", "resident_ladder_records",
                      "resident_broker_presses", "resident_broker_offers", "resident_drop_inputs", "resident_drop_motion"):
            getattr(client.bridge, field).return_value = []
        client.gameplay_action = AsyncMock(side_effect=action)
        worker = asyncio.create_task(client.run_stock_interactions())
        try:
            async with asyncio.timeout(1):
                await latch_started.wait()
                await television_sent.wait()
                self.assertFalse(door_sent.is_set())
                latch_settled.set()
                await door_sent.wait()
                self.assertEqual(latch_operations, [latch_operations[0]] * 2)
        finally:
            latch_settled.set()
            worker.cancel()
            with self.assertRaises(asyncio.CancelledError):
                await worker

    async def test_authored_pickups_bypass_older_input_with_bounded_per_source_requests(self):
        pickup = service.native_authored_pickup
        area, epoch, pawn = CROSSROADS, "a" * 32, "Player_FP_C guest"
        picked = {
            "watch": pickup.POCKET_WATCH,
            "cash": "crossroads-small-stack-1",
            "pipe": pickup.OLD_PIPE,
        }
        sent = asyncio.Queue()
        release = {operation: asyncio.Event() for operation in picked}
        older_sent = asyncio.Event()
        stale_finished = asyncio.Event()
        finished = set()

        async def request(body, *, timeout):
            operation = body["operation_id"]
            if operation == "older":
                older_sent.set()
                await asyncio.Future()
            self.assertEqual(body["action"], pickup.ACTION)
            sent.put_nowait((operation, body["target"]))
            await release[operation].wait()
            source = picked[operation]
            return {"ok": True, "native_authored_pickup_claim": {
                "source": source, "map": area, "actor": pickup.SOURCES[source][1], "owner": "guest",
            }}

        def record(event, **fields):
            if event == "local_interaction":
                finished.add(fields["operation_id"])
                if {"watch", "pipe"}.issubset(finished):
                    stale_finished.set()

        client = self.guest(AsyncMock(side_effect=request))
        client.control.event.side_effect = record
        client.transport.connected = True
        client.host_session, client.zone_epoch, client.expected_zone = "session", epoch, area
        client.last_game = {"state": "connected", "map": area, "pawns": {"local": {"name": pawn}}}
        scope = client.stock_interaction_scope()
        client.bridge.command = AsyncMock()
        inputs = [("older", None)]

        def read_inputs():
            batch = inputs.copy()
            inputs.clear()
            return batch

        client.bridge.stock_interaction_ready.side_effect = lambda **_: bool(inputs)
        client.bridge.interactions.side_effect = read_inputs
        projected = AsyncMock()
        with patch.object(pickup, "project", projected):
            worker = asyncio.create_task(client.run_stock_interactions())
            try:
                await asyncio.wait_for(older_sent.wait(), .5)
                inputs.extend((("watch", picked["watch"]), ("duplicate", picked["watch"]),
                               ("cash", picked["cash"]), ("pipe", picked["pipe"])))
                self.assertEqual(await asyncio.wait_for(sent.get(), .5), ("watch", picked["watch"]))
                self.assertEqual(await asyncio.wait_for(sent.get(), .5), ("cash", f"{picked['cash']}@{epoch}"))
                self.assertTrue(sent.empty())

                release["cash"].set()
                self.assertEqual(await asyncio.wait_for(sent.get(), .5), ("pipe", picked["pipe"]))
                cash_claim = client.gameplay[pickup.STATE_KEY][picked["cash"]]
                projected.assert_awaited_once_with(client, client.bridge, {picked["cash"]: cash_claim}, scope=scope)
                self.assertFalse(release["watch"].is_set())

                client.zone_epoch = "b" * 32
                client.gameplay = {}
                release["watch"].set()
                release["pipe"].set()
                await asyncio.wait_for(stale_finished.wait(), .5)
                self.assertNotIn(pickup.STATE_KEY, client.gameplay)
                self.assertEqual(projected.await_count, 1)
                self.assertTrue(sent.empty())
            finally:
                worker.cancel()
                with self.assertRaises(asyncio.CancelledError):
                    await worker

    async def test_authored_pickup_projection_keeps_newer_game_status(self):
        pickup = service.native_authored_pickup
        source = pickup.POCKET_WATCH
        area, actor, item_class = pickup.SOURCES[source]
        scope = ("session", "visit", area, "Player_FP_C guest")
        source_row = {"source": source, "map": area, "actor": actor, "class_path": item_class, "state": "available"}
        game = {"state": "connected", "map": area, "sequence": 1, pickup.SOURCES_KEY: {source: source_row}}
        reply = {**game, "sequence": 2, pickup.SOURCES_KEY: {source: {**source_row, "state": "claimed"}}}
        for travel in (False, True):
            with self.subTest(travel=travel):
                client = self.guest(AsyncMock())
                client.last_game = game
                client.stock_interaction_scope = Mock(return_value=scope)
                newest = {**game, "sequence": 3}

                async def project(*_args, **_kwargs):
                    client.last_game = newest
                    if travel:
                        client.stock_interaction_scope.return_value = None
                    return reply

                client.bridge.command = AsyncMock(side_effect=project)
                await pickup.project(client, client.bridge, {source: {}}, scope=scope)
                client.bridge.command.assert_awaited_once_with("native-authored-pickup-project", "claimed", source,
                                                             timeout=5)
                self.assertIs(client.last_game, newest)

    async def test_loose_and_projected_pickups_send_independently_of_a_pending_crate_roll(self):
        client = self.guest(AsyncMock())
        epoch = "a" * 32
        scope = ("session", epoch, OBSERVATORY, "guest pawn")
        client.stock_interaction_scope = Mock(return_value=scope)
        client.prop_carry.poll_local_edges = Mock()
        client.last_game = {"state": "connected", "map": OBSERVATORY,
                            "pawns": {"local": {"name": scope[3]}}}
        projection = client.world_loot
        projection.epoch, projection.seat = epoch, ("connected", OBSERVATORY, scope[3])
        projection.retire_claim = AsyncMock(return_value=client.last_game)
        crate = native_loot.default_crate(OBSERVATORY)
        origin = "b" * 32
        adoption = asyncio.get_running_loop().create_future()
        client.provisional_crate_rolls[crate] = scope, {"id": origin}, adoption

        inputs = []
        for index in range(6):
            if index in (3, 5):
                target = f"loose:{OBSERVATORY}.Observitory_P:PersistentLevel.Item_Test_C_{index}"
                inputs.append((f"press-{index}", target))
                if index == 3:
                    inputs.append(("repeat-press-3", target))
                continue
            guid = str(index + 1) * 32
            item = native_world_loot.crate_identity(origin, guid) if index < 3 else guid
            action = native_world_loot.CRATE_CLAIM if index < 3 else native_world_loot.ENEMY_CLAIM
            target = f"{guid}@{crate}" if index < 3 else guid
            projection.items[item] = native_world_loot.Item(item, "stock item", {}, action, target, 1)
            inputs.append((f"press-{index}", f"world-loot:{epoch}:{item}:{index + 1}"))
        inputs.insert(1, ("repeat-press-0", inputs[0][1].rsplit(":", 1)[0] + ":9"))
        def read_inputs():
            batch = inputs.copy()
            inputs.clear()
            return batch

        client.bridge.stock_interaction_ready.side_effect = lambda **_: bool(inputs)
        client.bridge.interactions.side_effect = read_inputs

        second_sent, third_sent, release = asyncio.Event(), asyncio.Event(), asyncio.Event()
        both_outcomes = {f"press-{index}" for index in range(6)}
        finished = asyncio.Event()
        operations = []
        early = []

        async def send(action, operation, target, *, defer_pickup_cue):
            self.assertTrue(defer_pickup_cue)
            if action == native_loot.CLAIM:
                self.assertTrue(target.endswith(f"@{crate}@{origin}@{epoch}"))
                if not adoption.done():
                    early.append(operation)
                    raise ValueError(native_loot.CLAIM_ORIGIN_PENDING)
            if operation in ("press-3", "press-5"):
                self.assertEqual(action, service.native_loose_pickup.CLAIM)
            operations.append(operation)
            if operation == "press-4":
                second_sent.set()
            elif operation == "press-5":
                third_sent.set()
            if operation in {"press-3", "press-4"}:
                await release.wait()
            if set(operations) == both_outcomes:
                finished.set()
            return {}

        client.gameplay_action = AsyncMock(side_effect=send)
        task = asyncio.create_task(client.run_stock_interactions())
        try:
            await asyncio.wait_for(second_sent.wait(), 1)
            self.assertEqual(early, ["press-0", "press-1", "press-2"])
            self.assertEqual(operations, ["press-3", "press-4"])
            self.assertFalse(third_sent.is_set())
            release.set()
            await asyncio.wait_for(third_sent.wait(), 1)
            self.assertFalse(adoption.done())
            adoption.set_result(origin)
            await asyncio.wait_for(finished.wait(), 1)
            self.assertEqual(operations, ["press-3", "press-4", "press-5", "press-0", "press-1", "press-2"])
        finally:
            task.cancel()
            with self.assertRaises(asyncio.CancelledError):
                await task

    async def test_claim_can_finish_before_the_opening_reply_and_rejects_a_losing_roll(self):
        client = self.guest(AsyncMock())
        epoch, origin, guid = "a" * 32, "b" * 32, "C" * 32
        scope = ("session", epoch, OBSERVATORY, "guest pawn")
        client.stock_interaction_scope = Mock(return_value=scope)
        crate = native_loot.default_crate(OBSERVATORY)
        target = f"{guid}@{crate}"
        identity = native_world_loot.crate_identity(origin, guid)
        settlement = asyncio.get_running_loop().create_future()
        client.provisional_crate_rolls[crate] = (scope, {"id": origin}, settlement)
        client.gameplay_action = AsyncMock(return_value={"picked": guid})
        self.assertEqual(await client.claim_world_loot(scope, "claim", (epoch, identity), native_loot.CLAIM, target),
                         {"picked": guid})
        self.assertFalse(settlement.done())
        client.gameplay_action.assert_awaited_once_with(native_loot.CLAIM, "claim", f"{target}@{origin}@{epoch}",
                                                       defer_pickup_cue=True)

        client.gameplay_action.reset_mock()
        client.gameplay_action.side_effect = ValueError(native_loot.CLAIM_ORIGIN_PENDING)
        task = asyncio.create_task(client.claim_world_loot(scope, "losing claim", (epoch, identity),
                                                          native_loot.CLAIM, target))
        await asyncio.sleep(0)
        settlement.set_result(None)
        with self.assertRaisesRegex(ValueError, "accepted a different stock crate roll"):
            await task
        self.assertEqual(client.gameplay_action.await_count, 1)

    async def test_projected_pickup_handles_link_loss_on_either_side_of_roll_settlement(self):
        epoch, origin, guid = "a" * 32, "b" * 32, "C" * 32
        scope = ("session", epoch, OBSERVATORY, "guest pawn")
        crate = native_loot.default_crate(OBSERVATORY)
        claim = f"{guid}@{crate}"
        identity = native_world_loot.crate_identity(origin, guid)
        pending = ValueError(native_loot.CLAIM_ORIGIN_PENDING)
        missing = service.link.LinkError("lost pickup reply")
        busy = ValueError("native_actions_busy")
        result = {"picked": guid}
        attempt = call(native_loot.CLAIM, "claim", f"{claim}@{origin}@{epoch}", defer_pickup_cue=True)

        for sequence in ((missing, pending, result), (pending, missing, result),
                         (missing, pending, missing, busy, result), (pending, missing, pending)):
            with self.subTest(sequence=sequence):
                client = self.guest(AsyncMock())
                client.stock_interaction_scope = Mock(return_value=scope)
                client.host_session, client.zone_epoch, client.expected_zone = scope[:3]
                client.last_game = {service.NATIVE_RESIDENT_GUEST_STATUS: True, "state": "connected", "map": OBSERVATORY,
                                    "save_scope": "e" * 32, "pawns": {"local": {"name": scope[3]}}}
                client.stock_pickup_slots = asyncio.Semaphore(1)
                settlement = asyncio.get_running_loop().create_future()
                client.provisional_crate_rolls[crate] = (scope, {"id": origin}, settlement)
                pending_sent = asyncio.Event()
                outcomes = iter(sequence)

                async def reply(*args, **kwargs):
                    outcome = next(outcomes)
                    if outcome is pending:
                        pending_sent.set()
                    if isinstance(outcome, Exception):
                        raise outcome
                    return outcome

                client.gameplay_action = AsyncMock(side_effect=reply)
                task = asyncio.create_task(
                    client.claim_world_loot(scope, "claim", (epoch, identity), native_loot.CLAIM, claim))
                try:
                    await asyncio.wait_for(pending_sent.wait(), 1)
                    await asyncio.wait_for(client.stock_pickup_slots.acquire(), 1)
                    client.stock_pickup_slots.release()
                    settlement.set_result(origin)
                    if isinstance(sequence[-1], Exception):
                        with self.assertRaises(type(sequence[-1])):
                            await asyncio.wait_for(task, 1)
                    else:
                        self.assertEqual(await asyncio.wait_for(task, 1), result)
                    self.assertEqual(client.gameplay_action.await_args_list, [attempt] * len(sequence))
                finally:
                    if not task.done():
                        task.cancel()
                        with self.assertRaises(asyncio.CancelledError):
                            await task

    async def test_pickup_waiting_for_a_request_slot_drops_input_after_travel(self):
        client = self.guest(AsyncMock())
        epoch, item = "a" * 32, "b" * 32
        scope = ("session", epoch, OBSERVATORY, "guest pawn")
        client.stock_interaction_scope = Mock(return_value=scope)
        client.world_loot.claim_target = Mock(return_value=(native_world_loot.ENEMY_CLAIM, item))
        client.gameplay_action = AsyncMock()
        client.bridge.command = AsyncMock()
        slots = client.stock_pickup_slots = asyncio.Semaphore(0)
        task = asyncio.create_task(client.finish_stock_interaction(scope, "press", f"world-loot:{epoch}:{item}:2"))
        await asyncio.sleep(0)
        client.world_loot.claim_target.assert_called_once()
        client.stock_interaction_scope.return_value = None
        slots.release()
        await task
        client.gameplay_action.assert_not_awaited()
        client.bridge.command.assert_not_awaited()

    async def test_projected_guest_pickup_retires_item_and_plays_one_sound(self):
        epoch, projection_epoch, item, operation = (letter * 32 for letter in "abcd")
        class_path = "/Game/Classes/Items/Item_CannedBeans.Item_CannedBeans_C"
        cue = {"map": OBSERVATORY, "epoch": epoch, "cues": [[operation, class_path, [1, 2, 3]]]}
        transport = AsyncMock(return_value={"ok": True, "picked": item, native_pickup_audio.KEY: cue})
        client = self.guest(transport)
        client.transport.connected = True
        client.host_session, client.zone_epoch, client.expected_zone = "session", epoch, OBSERVATORY
        character = uuid.UUID(int=1)
        client.invite["character_id"] = str(character)
        client.last_game = {"state": "connected", "map": OBSERVATORY, native_world_loot.PRESENTATION: True,
                            "save_scope": character.hex,
                            "pawns": {"local": {"name": "guest pawn", "location": [1, 2, 3]}},
                            native_world_loot.KEY: {item: {}}}
        client.world_loot.epoch = projection_epoch
        client.world_loot.seat = "connected", OBSERVATORY, "guest pawn"
        client.world_loot.items[item] = native_world_loot.Item(
            item, class_path, {}, native_world_loot.ENEMY_CLAIM, item, 1)
        admitted, finish = asyncio.Event(), asyncio.Event()

        async def local(*args, **kwargs):
            admitted.set()
            await finish.wait()
            return {"ack": {"message": f"retired|{operation}"}}

        client.bridge.command = AsyncMock(side_effect=local)
        async with asyncio.TaskGroup() as tasks:
            claimed = tasks.create_task(client.apply_stock_interaction(
                client.stock_interaction_scope(), operation, f"world-loot:{projection_epoch}:{item}:2"))
            await asyncio.wait_for(admitted.wait(), 1)
            # The same sound can arrive again in a gameplay snapshot before the receipt.
            await client.pickup_playback.sync(client.bridge, client.control, client.last_game, cue, epoch, "session")
            self.assertEqual(client.bridge.command.await_count, 1)
            finish.set()
        self.assertEqual(claimed.result(), {"picked": item})
        self.assertNotIn(item, client.last_game[native_world_loot.KEY])
        self.assertEqual(client.guest_ui.pending_stock_refresh, client.stock_interaction_scope())
        client.bridge.command.assert_awaited_once_with(
            native_world_loot.PRESENT_CLAIM, projection_epoch, item, OBSERVATORY, epoch,
            f"{operation}|{class_path}|1|2|3", timeout=3)
        client.control.event.assert_any_call("native_pickup_sound_played", operation_id=operation, map=OBSERVATORY)

    async def test_projected_pickup_applies_exact_item_after_world_snapshot_retires_replica(self):
        epoch, projection_epoch, identity, operation = (letter * 32 for letter in "abcd")
        guid = "A" * 32
        character = uuid.UUID(int=1)
        class_path = "/Game/Classes/Items/Item_CannedBeans.Item_CannedBeans_C"
        roll = {"guid": guid, "class_path": class_path, "claimed_by": str(character)}
        inventory = {"guid": guid, "text": "(Item=1)", "map": OBSERVATORY, "epoch": epoch,
                     "owner": str(character), "revision": 1}
        request_sent, reply_ready = asyncio.Event(), asyncio.Event()

        async def request(payload, *, timeout):
            self.assertEqual(payload["target"], guid)
            request_sent.set()
            await reply_ready.wait()
            return {"ok": True, service.native_stock_enemy_drops.CLAIM_KEY: roll,
                    service.native_inventory_grant.PICKUP: inventory}

        client = self.guest(AsyncMock(side_effect=request))
        client.transport.connected = True
        client.host_session, client.zone_epoch, client.expected_zone = "session", epoch, OBSERVATORY
        client.invite["character_id"] = str(character)
        client.last_game = {"state": "connected", "map": OBSERVATORY, native_world_loot.PRESENTATION: True,
                            "save_scope": character.hex, "pawns": {"local": {"name": "guest pawn"}}}
        client.world_loot.epoch = projection_epoch
        client.world_loot.seat = "connected", OBSERVATORY, "guest pawn"
        client.world_loot.items[identity] = native_world_loot.Item(
            identity, class_path, {}, service.native_stock_enemy_drops.CLAIM, guid, 1)
        client.bridge.command = AsyncMock(return_value={"ack": {"message": "retired||added"}})

        async with asyncio.TaskGroup() as tasks:
            target = f"world-loot:{projection_epoch}:{identity}:2"
            claimed = tasks.create_task(client.apply_stock_interaction(client.stock_interaction_scope(), operation, target))
            await asyncio.wait_for(request_sent.wait(), .5)
            # The claim is visible to the snapshot stream before the interaction reply arrives.
            client.world_loot.items.clear()
            reply_ready.set()
        self.assertEqual(claimed.result(), {service.native_stock_enemy_drops.CLAIM_KEY: roll})
        client.bridge.command.assert_awaited_once_with(
            native_world_loot.PRESENT_CLAIM, projection_epoch, identity, OBSERVATORY, epoch,
            "-", guid, class_path, "(Item=1)", "-", timeout=3)
        self.assertIsNone(client.guest_ui.pending_stock_refresh)

    async def test_queued_stock_interactions_dispatch_before_delayed_flashlight_projection(self):
        session, epoch, operation = "a" * 32, "b" * 32, "c" * 32
        pawn = f"Player_FP_C {OBSERVATORY}.Observitory_P:PersistentLevel.Player_FP_C_0"
        door = f"Door_BP_C {OBSERVATORY}.Observitory_P:PersistentLevel.Door_BP_C_1"
        crate, = (name for name, area in native_loot.CRATES.items() if area == OBSERVATORY
                  and name.endswith(":PersistentLevel.LootCrate_Small_BP_C_1"))
        source = {"map": OBSERVATORY, "epoch": epoch, "player": 257, "instance": 2, "switch": 1,
                  "power": True, "pose": [1, 2, 3, 0, 35, 0, .5, .6, .7], "profile": native_flashlight.OFFHAND}
        state = {"state": "connected", "map": OBSERVATORY, "pawns": {"local": {"name": pawn}},
                 native_world_loot.CAPABILITY: native_world_loot.SHARED_PICKUPS_VERSION}
        request = AsyncMock(return_value={"ok": True})
        client = self.guest(request)
        client.transport.connected = client.transport.game_access = True
        client.transport.take_weapon_shots = client.transport.take_loot_motion = lambda: []
        client.invite["native_loot_input"] = True
        client.host_session, client.zone_epoch, client.expected_zone = session, epoch, OBSERVATORY
        client.next_snapshot = float("inf")
        ready = asyncio.get_running_loop().create_future()
        ready.set_result(({"ok": True, "gameplay": {native_flashlight.KEY: source},
                           "zone_epoch": epoch, "zone": OBSERVATORY}, service.time.monotonic()))
        client.snapshot_request = ready
        identity = uuid.UUID(int=1)
        client.bridge.input_namespace = identity
        client.bridge.local_bridge = None
        client.bridge.process.poll.return_value = None
        client.bridge.snapshot.return_value = state
        client.bridge.native_crate_inputs.return_value = [f"loot-crate-open\t{OBSERVATORY}\t{crate}\t{pawn}\t12".encode()]
        client.bridge.interactions.return_value = [(operation, native_stock_door.TARGET_PREFIX + door)]
        client.bridge.native_inventory_view_requests.return_value = []
        client.bridge.native_cooked_meals.return_value = []
        client.bridge.resident_tape_inputs.return_value = []
        client.control.requests.return_value = []
        client.control.gameplay_status_due.return_value = False
        client.world_loot.sync = AsyncMock(return_value=state)
        client.project_gameplay = AsyncMock()
        outcome = native_flashlight.parse_view(
            [native_flashlight.VIEW_TAG, epoch, "257", "2", "1", "1o", "1", "-", "0", "35", "0"], "connected")
        marked, allow_reply = asyncio.Event(), asyncio.Event()

        async def delayed_view(action, *_arguments, **_kwargs):
            self.assertEqual(action, native_flashlight.VIEW_TAG)
            marked.set()
            await allow_reply.wait()
            return {**state, native_flashlight.VIEW: outcome}

        async def stop(*_arguments, **_kwargs):
            client.stopping = True

        client.bridge.command = AsyncMock(side_effect=delayed_view)
        client.bridge.wait_for_interaction = AsyncMock(side_effect=stop)
        task = asyncio.create_task(client.run_session())
        try:
            await asyncio.wait_for(marked.wait(), 1)
            crate_operation = uuid.uuid5(identity, f"{session}:{epoch}:guest:crate:12:{crate}").hex
            self.assertEqual([entry.args[0] for entry in request.await_args_list], [
                {"action": "native-loot-open", "operation_id": crate_operation, "target": crate, "zone_epoch": epoch},
                {"action": native_stock_door.ACTION, "operation_id": operation, "target": f"{epoch}@{door}",
                 "zone_epoch": epoch},
            ])
            client.control.event.assert_any_call("native_stock_crate_interaction", sequence=12,
                                                 operation_id=crate_operation, crate=crate, input_source="memory_input")
            client.control.event.assert_any_call("local_interaction", operation_id=operation, elapsed_ms=ANY)
            self.assertIsNone(client.snapshot_request)
        finally:
            allow_reply.set()
            await asyncio.wait_for(task, 1)
        client.bridge.command.assert_awaited_once()

    async def test_crate_reply_merges_with_inflight_snapshot_and_expires_on_replenishment(self):
        crate, other, *_ = [name for name, area in native_loot.CRATES.items() if area == OBSERVATORY]
        client = self.guest(AsyncMock())
        client.transport.connected = True
        client.host_session, client.zone_epoch = "session", "visit"
        client.last_game = {"state": "connected", "map": OBSERVATORY}
        visit = OBSERVATORY, client.zone_epoch
        roll = {"id": "roll", "map": OBSERVATORY, "crate": crate, "items": [{"guid": "drop"}]}
        other_roll = dict(roll, id="other", crate=other, items=[])
        publication = native_loot.RollPublication()
        before = {other: other_roll}
        first = publication.observe(before, visit)
        accepted = publication.observe({**before, crate: roll}, visit)
        request_started, release = asyncio.Event(), asyncio.Event()

        async def request(payload, *, timeout):
            if payload["action"] == "snapshot":
                request_started.set()
                await release.wait()
                return {"ok": True, "zone": OBSERVATORY, "zone_epoch": client.zone_epoch,
                        "gameplay": server_view, gameplay_snapshot.REVISION: "a" * 32}
            return {"ok": True, "native_loot_roll": roll, native_loot.ROLL_REVISION: accepted}

        server_view = {native_loot.STATE_KEY: before, native_loot.ROLL_REVISION: first, "host_world": {"clock": 19}}
        client.transport.request.side_effect = request
        await client.refresh_gameplay(project=False, wait=False)
        await asyncio.wait_for(request_started.wait(), .5)
        pending = client.snapshot_request
        await client.gameplay_action("native-loot-open", "op", crate)
        self.assertIs(client.snapshot_request, pending)

        release.set()
        await client.refresh_gameplay(project=False)
        self.assertEqual(client.gameplay["host_world"]["clock"], 19)
        self.assertEqual(client.gameplay[native_loot.STATE_KEY], {**before, crate: roll})
        self.assertEqual(server_view[native_loot.STATE_KEY], {other: other_roll})

        depleted = dict(roll, items=[{"guid": "drop", "claimed_by": "host"}])
        claimed = {**before, crate: depleted}
        claimed_revision = publication.observe(claimed, visit)
        self.assertGreater(claimed_revision, accepted)
        self.assertEqual(publication.observe({**before, crate: dict(depleted, pose="new")}, visit), claimed_revision)
        server_view = {native_loot.STATE_KEY: claimed, native_loot.ROLL_REVISION: claimed_revision}
        client.next_snapshot = 0
        await client.refresh_gameplay(project=False)
        await client.gameplay_action("native-loot-open", "op", crate)
        self.assertEqual(client.gameplay[native_loot.STATE_KEY], claimed)

        server_view = {native_loot.STATE_KEY: before, native_loot.ROLL_REVISION: publication.observe(before, visit)}
        client.next_snapshot = 0
        await client.refresh_gameplay(project=False)
        await client.gameplay_action("native-loot-open", "op", crate)
        self.assertEqual(client.gameplay[native_loot.STATE_KEY], before)

    async def test_crate_reply_wakes_world_loot_and_drops_a_projection_from_the_previous_visit(self):
        crate = next(name for name, area in native_loot.CRATES.items() if area == OBSERVATORY)
        roll = {"id": "a" * 32, "map": OBSERVATORY, "crate": crate, "items": []}
        client = self.guest(AsyncMock(return_value={
            "ok": True, "native_loot_roll": roll, native_loot.ROLL_REVISION: 1,
        }))
        client.host_session, client.zone_epoch = "session", "old-visit"
        client.expected_zone = OBSERVATORY
        state = {"state": "connected", "map": OBSERVATORY, "sequence": 1, native_world_loot.CAPABILITY: 2}
        client.last_game = state
        client.gameplay_seen = service.time.monotonic()
        client.transport.connected = client.transport.game_access = True
        client.transport.take_loot_motion = lambda: []
        started, finish = asyncio.Event(), asyncio.Event()

        async def project(_bridge, _game, rolls, _generation, zone, **options):
            self.assertEqual((rolls[crate], zone, options["active"]), (roll, "old-visit", True))
            started.set()
            await finish.wait()
            client.stopping = True
            return {**state, "sequence": 3}

        client.world_loot.sync = AsyncMock(side_effect=project)
        task = asyncio.create_task(client.run_world_loot())
        try:
            await client.gameplay_action("native-loot-open", roll["id"], crate)
            await asyncio.wait_for(started.wait(), .5)
            client.zone_epoch = "new-visit"
            current = {**state, "sequence": 2}
            client.last_game = current
            finish.set()
            await asyncio.wait_for(task, .5)
            self.assertIs(client.last_game, current)
            client.world_loot.sync.assert_awaited_once()
        finally:
            if not task.done():
                task.cancel()
                await asyncio.gather(task, return_exceptions=True)

    async def test_resident_guest_projects_exact_host_and_guest_trunk_rolls(self):
        session, visit, scope = "a" * 32, "b" * 32, "c" * 32
        pawn = f"Player_FP_C {CROSSROADS}.CrossRoads_P:PersistentLevel.Player_FP_C_2147480900"
        crate, = (name for name, area in native_loot.CRATES.items()
                  if area == CROSSROADS and name.endswith(":PersistentLevel.StaticMeshActor_1937"))
        stock_crate = full_name(CROSSROADS, "LootCrate_Small_BP_C_3")
        ordinary = {"id": "d" * 32, "map": CROSSROADS, "crate": stock_crate, "opener": "guest", "items": []}
        host_roll = {"id": "e" * 32, "map": CROSSROADS, "crate": crate,
                     "opener": "host", "lid_roll": 87.25, "items": []}
        client = self.guest(AsyncMock())
        state = {"state": "connected", "map": CROSSROADS, "sequence": 1, "save_scope": scope,
                 service.NATIVE_RESIDENT_GUEST_STATUS: True, "pawns": {"local": {"name": pawn}}}
        client.last_game = state
        client.host_session, client.zone_epoch, client.expected_zone = session, visit, CROSSROADS
        client.guest_inventory_bootstrap.ready = Mock(return_value=True)
        client.invite["native_loot_input"] = True
        client.transport.connected = client.transport.game_access = True
        client.transport.take_loot_motion = lambda: []
        client.world_loot.sync = AsyncMock(return_value=state)

        for roll, accepted in (
                (host_roll, True), ({**host_roll, "opener": "guest"}, True),
                ({**host_roll, "lid_roll": 91.1}, False), ({**host_roll, "map": OBSERVATORY}, False),
                ({**host_roll, "crate": stock_crate}, False)):
            with self.subTest(roll=roll):
                client.gameplay_seen = service.time.monotonic()
                client.gameplay = {native_loot.STATE_KEY: {stock_crate: ordinary, crate: roll}}
                await client.project_world_loot()
                args = client.world_loot.sync.await_args
                self.assertEqual(args.args[2], {stock_crate: ordinary, **({crate: roll} if accepted else {})})
                self.assertEqual(args.kwargs["resident"], "@".join((session, visit, scope, pawn)))

    async def test_resident_crate_inputs_wait_for_the_current_visit(self):
        client = self.guest(AsyncMock())
        client.invite["native_loot_input"] = True
        session, epoch, selected = "a" * 32, "b" * 32, "c" * 32
        pawn = "Player_FP_C Observitory_P.TestPawn"
        crate = next(name for name, area in native_loot.CRATES.items() if area == OBSERVATORY)
        scope = (session, epoch, OBSERVATORY, pawn)
        client.host_session, client.zone_epoch = session, epoch
        client.last_game = {"native_resident_guest_status": True, "save_scope": selected}
        client.stock_interaction_scope = Mock(return_value=None)
        client.bridge.native_crate_inputs.return_value = []
        client.bridge.resident_crate_presses.return_value = [
            (session, "d" * 32, selected, OBSERVATORY, pawn, 1, crate, None),
            (session, epoch, selected, OBSERVATORY, pawn, 2, crate, None),
        ]
        schedule = Mock()
        await client.service_crate_interaction(None, schedule=schedule)
        await client.service_crate_interaction(scope, schedule=schedule)
        client.bridge.resident_crate_presses.assert_not_called()
        client.stock_interaction_scope.return_value = scope
        client.bridge.input_namespace = uuid.UUID(int=1)
        await client.service_crate_interaction(scope, schedule=schedule)
        client.bridge.resident_crate_presses.assert_called_once_with()
        schedule.assert_called_once_with(scope, ANY, crate, 2, "resident_stock_input", None)

    async def test_resident_crate_wake_uses_the_existing_demultiplexed_fifo(self):
        for signal in (True, False):
            with self.subTest(signal=signal):
                await self._prove_resident_crate_fifo_wake(signal)

    async def _prove_resident_crate_fifo_wake(self, signal):
        client = self.guest(AsyncMock())
        client.bridge = bridge = runtime.Bridge(Path("unused"), None)
        bridge.resident_guest_native_status = True
        client.invite["native_loot_input"] = True
        session, epoch, selected = "a" * 32, "b" * 32, "c" * 32
        pawn = f"Player_FP_C {OBSERVATORY}.Observitory_P:PersistentLevel.Player_FP_C_2147480900"
        crate = native_loot.default_crate(OBSERVATORY)
        scope = (session, epoch, OBSERVATORY, pawn)
        client.host_session, client.zone_epoch = session, epoch
        client.last_game = {"native_resident_guest_status": True, "save_scope": selected}
        client.stock_interaction_scope = Mock(return_value=scope)
        rows = []
        drained_elsewhere = False

        def take(_limit):
            records = rows.copy()
            rows.clear()
            return records

        class Ready(asyncio.Event):
            async def wait(event):
                nonlocal drained_elsewhere
                if not drained_elsewhere:
                    row = ("native-resident-crate-press", session, epoch, selected, OBSERVATORY, pawn, "2", crate)
                    rows.extend((b"interact\t8", "\t".join(row).encode()))
                    self.assertEqual(len(bridge.interactions()), 1)
                    self.assertFalse(rows)
                    drained_elsewhere = True
                    if signal:
                        event.set()
                return await super().wait()

        ready = Ready()
        released = asyncio.Event()

        @asynccontextmanager
        async def wake():
            try:
                yield ready
            finally:
                released.set()

        bridge.local_bridge = SimpleNamespace(input_ready=lambda: bool(rows), read_input=Mock(side_effect=take),
                                              resident_crate_input_wake=wake)

        async def finish(*_args):
            client.stopping = True

        client.finish_crate_interaction = AsyncMock(side_effect=finish)
        await asyncio.wait_for(client.run_stock_crates(), 1)
        self.assertTrue(released.is_set())
        bridge.local_bridge.read_input.assert_called_once()
        client.finish_crate_interaction.assert_awaited_once_with(scope, ANY, crate, 2, "resident_stock_input", None)

    async def test_departure_waits_for_queued_and_inflight_stock_pickups(self):
        client = self.guest(AsyncMock())
        client.bridge = bridge = runtime.Bridge(Path("unused"), None)
        session, epoch, selected = "a" * 32, "b" * 32, "c" * 32
        pawn = f"Player_FP_C {OBSERVATORY}.Observitory_P:PersistentLevel.Player_FP_C_1"
        scope = session, epoch, OBSERVATORY, pawn
        client.host_session, client.zone_epoch, client.expected_zone = scope[:3]
        client.last_game = {"native_resident_guest_status": True, "save_scope": selected}
        client.stock_interaction_scope = Mock(return_value=scope)
        client.transport.game_access = True
        client.departure_offer = epoch, "d" * 32
        client._schedule_gameplay_snapshot = Mock()
        gate = session, epoch, selected, OBSERVATORY, pawn
        source = f"{OBSERVATORY}.Observitory_P:PersistentLevel.Bandage_BP_C_2"
        item_class = "/Game/Classes/Items/Bandage_BP.Bandage_BP_C"
        records = [
            "\t".join(("native-resident-world-loot-press", *gate, "e" * 32, "f" * 32, "1")).encode(),
            "\t".join(("native-resident-placed-pickup-guest", *gate, source, item_class, "2")).encode(),
        ]
        bridge.local_bridge = SimpleNamespace(input_ready=Mock(side_effect=lambda: bool(records)),
                                              read_input=lambda _: [records.pop(), records.pop()])
        client.acknowledge_departure_reports(True)
        self.assertFalse(records)
        self.assertIsNone(client.departure_ready)
        started = asyncio.Queue()
        world, placed = asyncio.Event(), asyncio.Event()

        async def pickup(block, *_):
            started.put_nowait(asyncio.current_task())
            await block.wait()

        client.finish_stock_interaction = lambda *args: pickup(world, *args)
        client.finish_resident_placed_pickup = lambda *args: pickup(placed, *args)
        worker = asyncio.create_task(client.run_stock_interactions())
        try:
            tasks = [await asyncio.wait_for(started.get(), .5) for _ in range(2)]
            client.acknowledge_departure_reports(True)
            self.assertIsNone(client.departure_ready)
            world.set()
            done, waiting = await asyncio.wait(tasks, timeout=.5, return_when=asyncio.FIRST_COMPLETED)
            self.assertEqual((len(done), len(waiting)), (1, 1))
            client.acknowledge_departure_reports(True)
            self.assertIsNone(client.departure_ready)
            client._schedule_gameplay_snapshot.assert_not_called()
            placed.set()
            await asyncio.wait_for(asyncio.gather(*tasks), .5)
            client.acknowledge_departure_reports(True)
            self.assertEqual(client.departure_ready, client.departure_offer)
            client._schedule_gameplay_snapshot.assert_called_once_with(edges_only=True)
        finally:
            worker.cancel()
            await asyncio.gather(worker, return_exceptions=True)

    async def test_resident_drops_wait_only_for_the_same_original_stack(self):
        client = self.guest(AsyncMock())
        client.bridge = bridge = runtime.Bridge(Path("unused"), None)
        session, epoch, selected = "a" * 32, "b" * 32, "c" * 32
        pawn = f"Player_FP_C {OBSERVATORY}.Observitory_P:PersistentLevel.Player_FP_C_1"
        scope = (session, epoch, OBSERVATORY, pawn)
        client.host_session, client.zone_epoch, client.expected_zone = session, epoch, OBSERVATORY
        client.last_game = {"native_resident_guest_status": True, "save_scope": selected}
        client.stock_interaction_scope = Mock(return_value=scope)
        original, portion, independent = "A" * 32, "B" * 32, "C" * 32
        reports = (
            {"guid": portion, "split": {"source": original, "remaining": 6}},
            {"guid": original},
            {"guid": independent},
        )
        bridge.resident_drop_inputs = Mock(side_effect=[
            [(scope, selected, pawn, serial, json.dumps(report)) for serial, report in enumerate(reports, 1)],
        ] + [[]] * 8)
        entered = asyncio.Queue()
        release = asyncio.Event()

        async def report(visit, save_scope, operation, target):
            self.assertEqual(visit, scope)
            self.assertEqual(save_scope, selected)
            guid = json.loads(target)["guid"]
            entered.put_nowait(guid)
            if guid == portion:
                await release.wait()

        client.finish_resident_drop_report = AsyncMock(side_effect=report)
        worker = asyncio.create_task(client.run_stock_interactions())
        try:
            self.assertEqual(await asyncio.wait_for(entered.get(), .5), portion)
            self.assertEqual(await asyncio.wait_for(entered.get(), .5), independent)
            self.assertTrue(entered.empty())
            client.transport.game_access = True
            client.departure_offer = epoch, "d" * 32
            client._schedule_gameplay_snapshot = Mock()
            client.acknowledge_departure_reports(True)
            self.assertIsNone(client.departure_ready)
            client._schedule_gameplay_snapshot.assert_not_called()
            release.set()
            self.assertEqual(await asyncio.wait_for(entered.get(), .5), original)
            client.acknowledge_departure_reports(True)
            self.assertEqual(client.departure_ready, client.departure_offer)
            client._schedule_gameplay_snapshot.assert_called_once_with(edges_only=True)
        finally:
            worker.cancel()
            with contextlib.suppress(asyncio.CancelledError):
                await worker

    async def test_resident_drop_report_recovers_from_link_loss_only_for_the_same_save_and_pawn(self):
        drops = service.resident_drops
        session, epoch, save_scope = "a" * 32, "b" * 32, "c" * 32
        operation, target = "d" * 32, '{"actor":"stock-drop"}'
        pawn = f"Player_FP_C {OBSERVATORY}.Observitory_P:PersistentLevel.Player_FP_C_1"
        scope = session, epoch, OBSERVATORY, pawn
        for changed in (None, "pawn", "save"):
            with self.subTest(changed=changed):
                failed = asyncio.Event()
                committed = {}
                client = self.guest(AsyncMock())
                client.transport.connected = client.transport.game_access = True
                client.host_session, client.zone_epoch, client.expected_zone = scope[:3]
                client.last_game = {"state": "connected", "map": OBSERVATORY, "save_scope": save_scope,
                                    "pawns": {"local": {"name": pawn}}}

                async def request(payload, *, timeout):
                    self.assertEqual((payload["action"], payload["operation_id"], payload["target"]),
                                     (drops.REPORT, operation, target))
                    if operation not in committed:
                        committed[operation] = {"ok": True}
                        client.last_game["state"] = "disconnected"
                        client.transport.connected = client.transport.game_access = False
                        failed.set()
                        raise service.link.LinkError("link disconnected during application request")
                    return committed[operation]

                client.transport.request.side_effect = request
                task = asyncio.create_task(client.finish_resident_drop_report(scope, save_scope, operation, target))
                try:
                    await asyncio.wait_for(failed.wait(), .5)
                    await asyncio.sleep(.15)
                    self.assertFalse(task.done())
                    self.assertEqual(client.transport.request.await_count, 1)
                    client.transport.connected = client.transport.game_access = True
                    client.last_game["state"] = "connected"
                    if changed == "pawn":
                        client.last_game["pawns"]["local"]["name"] = pawn.removesuffix("1") + "2"
                    elif changed == "save":
                        client.last_game["save_scope"] = "e" * 32
                    await asyncio.wait_for(task, .6)
                finally:
                    task.cancel()
                    await asyncio.gather(task, return_exceptions=True)

                self.assertEqual(len(committed), 1)
                self.assertEqual(client.transport.request.await_count, 2 if changed is None else 1)
                self.assertEqual(client.world_loot_wake.is_set(), changed is None)
                client.bridge.command.assert_not_called()

    async def test_resident_placed_pickup_recovers_a_lost_reply_only_in_the_original_visit(self):
        pickup = native_resident_placed_pickup
        session, epoch, save, operation = (key * 32 for key in "abcd")
        level = f"{OBSERVATORY}.Observitory_P:PersistentLevel"
        pawn = f"Player_FP_C {level}.Player_FP_C_1"
        scope = session, epoch, OBSERVATORY, pawn
        source = f"{level}.Bandage_BP_C_2"
        item_class = "/Game/Classes/Items/Bandage_BP.Bandage_BP_C"
        target = pickup.target(epoch, source, item_class)
        claim = {"actor": source, "class_path": item_class, "map": OBSERVATORY,
                 "epoch": epoch, "owner": "guest", "guid": "e" * 32, "mode": 0}
        inventory = {"guid": claim["guid"]}
        reply = {"ok": True, service.native_loose_pickup.PROOF: claim,
                 service.native_inventory_grant.PICKUP: inventory}

        for changed in (None, "save", "pawn", "epoch"):
            with self.subTest(changed=changed):
                client = self.guest(AsyncMock())
                client.transport.game_access = True
                client.host_session, client.zone_epoch, client.expected_zone = scope[:3]
                client.last_game = {"state": "connected", "map": OBSERVATORY, "save_scope": save,
                                    "pawns": {"local": {"name": pawn}}}
                client.resident_placed_pickup_view = Mock(spec=pickup.GuestView, retire=AsyncMock(),
                                                         present_claim=AsyncMock(), restore=AsyncMock())
                client.guest_ui.present_pickup = AsyncMock(return_value=(None, True))
                receipts = {}
                lost = asyncio.Event()

                async def request(payload, *, timeout):
                    self.assertEqual((payload["action"], payload["operation_id"], payload["target"]),
                                     (pickup.ACTION, operation, target))
                    if client.transport.request.await_count == 3:
                        return {"ok": False, "error": "native_actions_busy"}
                    if operation in receipts:
                        return receipts[operation]
                    if client.transport.request.await_count == 1:
                        return {"ok": False, "error": pickup.PENDING}
                    receipts[operation] = reply
                    client.last_game["state"] = "disconnected"
                    client.transport.connected = client.transport.game_access = False
                    lost.set()
                    raise service.link.LinkError("connection interrupted after the host committed the pickup")

                client.transport.request.side_effect = request
                task = asyncio.create_task(client.finish_resident_placed_pickup(scope, save, operation, target))
                try:
                    await asyncio.wait_for(lost.wait(), 1)
                    await asyncio.sleep(1.05)
                    self.assertFalse(task.done())
                    self.assertEqual(client.transport.request.await_count, 2)
                    client.guest_ui.present_pickup.assert_not_awaited()
                    client.transport.connected = client.transport.game_access = True
                    client.last_game["state"] = "connected"
                    if changed == "pawn":
                        client.last_game["pawns"]["local"]["name"] = pawn + "0"
                    elif changed == "save":
                        client.last_game["save_scope"] = "f" * 32
                    elif changed == "epoch":
                        client.zone_epoch = "f" * 32
                    await asyncio.wait_for(task, 1.25)
                finally:
                    task.cancel()
                    await asyncio.gather(task, return_exceptions=True)

                self.assertEqual(receipts, {operation: reply})
                self.assertEqual(client.transport.request.await_count, 4 if changed is None else 2)
                client.resident_placed_pickup_view.restore.assert_not_awaited()
                if changed is None:
                    client.guest_ui.present_pickup.assert_awaited_once_with(client, scope, operation, claim, inventory, ANY)
                    client.resident_placed_pickup_view.retire.assert_awaited_once_with(client, scope, source, item_class)
                else:
                    client.guest_ui.present_pickup.assert_not_awaited()
                    client.resident_placed_pickup_view.retire.assert_not_awaited()

    async def test_resident_stock_wake_feeds_pickup_and_crate_through_one_fifo_drain(self):
        client = self.guest(AsyncMock())
        client.bridge = bridge = runtime.Bridge(Path("unused"), None)
        bridge.resident_guest_native_status = True
        client.invite["native_loot_input"] = True
        session, epoch, selected = "a" * 32, "b" * 32, "c" * 32
        pawn = f"Player_FP_C {OBSERVATORY}.Observitory_P:PersistentLevel.Player_FP_C_2147480900"
        scope = (session, epoch, OBSERVATORY, pawn)
        client.host_session, client.zone_epoch, client.expected_zone = session, epoch, OBSERVATORY
        client.last_game = {"native_resident_guest_status": True, "save_scope": selected}
        client.stock_interaction_scope = Mock(return_value=scope)
        crate = native_loot.default_crate(OBSERVATORY)
        source = f"{OBSERVATORY}.Observitory_P:PersistentLevel.Bandage_BP_C_2"
        class_path = "/Game/Classes/Items/Bandage_BP.Bandage_BP_C"
        records = []
        saw_crate, saw_pickup, crate_ready = (asyncio.Event() for _ in range(3))

        def drain(_limit):
            result = records.copy()
            records.clear()
            return result

        watched = []

        @asynccontextmanager
        async def wake(stock_ready, combat_ready, presentation_ready):
            watched.extend((stock_ready, combat_ready, presentation_ready))
            yield crate_ready

        bridge.local_bridge = SimpleNamespace(input_ready=lambda: bool(records), read_input=Mock(side_effect=drain),
                                              resident_crate_input_wake=wake)

        async def crate_finished(*_args):
            saw_crate.set()

        async def pickup_finished(*_args):
            saw_pickup.set()

        client.finish_crate_interaction = AsyncMock(side_effect=crate_finished)
        client.finish_resident_placed_pickup = AsyncMock(side_effect=pickup_finished)

        async def run_lanes(stock_ready, attached_crate_ready, combat_ready, presentation_ready):
            self.assertIs(stock_ready, watched[0])
            self.assertIs(combat_ready, watched[1])
            self.assertIs(presentation_ready, watched[2])
            self.assertIs(attached_crate_ready, crate_ready)
            lanes = (asyncio.create_task(client.run_stock_interactions(stock_ready)),
                     asyncio.create_task(client._run_stock_crates(crate_ready)))
            try:
                # Wait for both workers to reach their ordinary wait with an empty mailbox.
                await asyncio.sleep(0)
                gate = (session, epoch, selected, OBSERVATORY, pawn)
                records.extend(("\t".join(("native-resident-crate-press", *gate, "2", crate)).encode(),
                                "\t".join(("native-resident-placed-pickup-guest", *gate, source, class_path, "3")).encode()))
                stock_ready.set()
                crate_ready.set()
                async with asyncio.timeout(1):
                    await saw_crate.wait()
                    await saw_pickup.wait()
            finally:
                for lane in lanes:
                    lane.cancel()
                await asyncio.gather(*lanes, return_exceptions=True)

        with patch.object(client, "_run_gameplay", run_lanes):
            await client.run()
        self.assertEqual(len(watched), 3)
        bridge.local_bridge.read_input.assert_called_once()
        client.finish_crate_interaction.assert_awaited_once_with(scope, ANY, crate, 2, "resident_stock_input", None)
        client.finish_resident_placed_pickup.assert_awaited_once_with(
            scope, selected, ANY, service.native_resident_placed_pickup.target(epoch, source, class_path),
        )

    async def test_resident_pickup_wake_keeps_current_receipts_until_the_worker_observes_the_exact_visit(self):
        client = self.guest(AsyncMock())
        client.bridge = bridge = runtime.Bridge(Path("unused"), None)
        bridge.resident_guest_native_status = True
        session, retired, active, selected = (key * 32 for key in "abcd")
        pawn = f"Player_FP_C {OBSERVATORY}.Observitory_P:PersistentLevel.Player_FP_C_2147480900"
        current = session, active, OBSERVATORY, pawn
        client.host_session, client.zone_epoch, client.expected_zone = session, active, OBSERVATORY
        client.last_game = {"native_resident_guest_status": True, "save_scope": selected}
        client.stock_interaction_scope = Mock(return_value=None)
        client.finish_stock_interaction = AsyncMock()
        client.finish_resident_placed_pickup = AsyncMock()
        source = f"{OBSERVATORY}.Observitory_P:PersistentLevel.Bandage_BP_C_2"
        item_class = "/Game/Classes/Items/Bandage_BP.Bandage_BP_C"
        projection, item = "e" * 32, "f" * 32
        records = []
        clock = [10.]
        finished, advance = asyncio.Queue(), asyncio.Queue()

        def publish(visit, sequence):
            gate = session, visit, selected, OBSERVATORY, pawn
            records.extend(("\t".join(("native-resident-world-loot-press", *gate, projection, item, str(sequence))).encode(),
                            "\t".join(("native-resident-placed-pickup-guest", *gate, source, item_class, str(sequence))).encode()))

        def drain(_limit):
            result = records.copy()
            records.clear()
            return result

        async def wait_for_next_pass(_ready):
            finished.put_nowait(None)
            await advance.get()

        async def pass_once():
            advance.put_nowait(None)
            await asyncio.wait_for(finished.get(), 1)

        bridge.local_bridge = SimpleNamespace(input_ready=lambda: bool(records), read_input=Mock(side_effect=drain))
        client.wait_stock_input = wait_for_next_pass
        publish(retired, 1)
        publish(active, 2)
        with patch.object(service, "time", SimpleNamespace(monotonic=lambda: clock[0])):
            worker = asyncio.create_task(client.run_stock_interactions(asyncio.Event()))
            try:
                await asyncio.wait_for(finished.get(), 1)
                bridge.local_bridge.read_input.assert_called_once()
                client.finish_stock_interaction.assert_not_awaited()
                client.finish_resident_placed_pickup.assert_not_awaited()

                # Stale status still reports the old visit on the same map.
                client.stock_interaction_scope.return_value = (session, retired, OBSERVATORY, pawn)
                await pass_once()
                client.finish_stock_interaction.assert_not_awaited()
                client.finish_resident_placed_pickup.assert_not_awaited()

                # An observed visit with the wrong pawn or selected save must wait as well.
                client.stock_interaction_scope.return_value = (*current[:3], pawn + "_old")
                await pass_once()
                client.stock_interaction_scope.return_value = current
                client.last_game["save_scope"] = "0" * 32
                await pass_once()
                client.finish_stock_interaction.assert_not_awaited()
                client.finish_resident_placed_pickup.assert_not_awaited()
                self.assertFalse(client.stock_transfers_pending(current))

                client.last_game["save_scope"] = selected
                self.assertTrue(client.stock_transfers_pending(current))
                await pass_once()
                await asyncio.sleep(0)
                self.assertFalse(client.stock_transfers_pending(current))
                placed = service.native_resident_placed_pickup.target(active, source, item_class)
                client.finish_stock_interaction.assert_awaited_once_with(
                    current, uuid.uuid5(bridge.input_namespace, f"{session}:{active}:stock-loot:{projection}:{item}:2").hex,
                    f"world-loot:{projection}:{item}:2",
                )
                client.finish_resident_placed_pickup.assert_awaited_once_with(
                    current, selected, uuid.uuid5(bridge.input_namespace, f"{session}:{active}:{selected}:placed-pickup:2").hex, placed,
                )

                # Once the destination changes, an already buffered receipt cannot use the stale view.
                client.stock_interaction_scope.return_value = None
                del client.last_game["native_resident_guest_status"]
                publish(active, 3)
                await pass_once()
                self.assertEqual(bridge.local_bridge.read_input.call_count, 2)
                client.last_game["native_resident_guest_status"] = True
                next_epoch = "1" * 32
                client.zone_epoch = next_epoch
                client.stock_interaction_scope.return_value = current
                await pass_once()
                await asyncio.sleep(0)
                self.assertEqual(client.finish_stock_interaction.await_count, 1)
                self.assertEqual(client.finish_resident_placed_pickup.await_count, 1)

                # Fresh receipts for the next visit expire if the worker never observes it in time.
                client.stock_interaction_scope.return_value = None
                publish(next_epoch, 4)
                await pass_once()
                clock[0] += service._LOCAL_STOCK_SCOPE_GRACE + .01
                client.stock_interaction_scope.return_value = (session, next_epoch, OBSERVATORY, pawn)
                await pass_once()
                await asyncio.sleep(0)
                self.assertEqual(client.finish_stock_interaction.await_count, 1)
                self.assertEqual(client.finish_resident_placed_pickup.await_count, 1)
                self.assertEqual(bridge.local_bridge.read_input.call_count, 3)
            finally:
                worker.cancel()
                with self.assertRaises(asyncio.CancelledError):
                    await worker

    async def test_resident_guest_skips_the_legacy_player_projection_lane(self):
        client = self.guest(AsyncMock())
        client.transport.connected = True
        client.last_game = {"state": "connected", "map": "CrossRoads", "native_resident_guest_status": True}
        with (patch.object(service, "project_players", new_callable=AsyncMock) as legacy,
              patch.object(client, "project_resident_stock_doors", new_callable=AsyncMock) as doors):
            await client.project_gameplay()
        legacy.assert_not_awaited()
        doors.assert_awaited_once()

    async def test_legacy_lid_restoration_keeps_its_turn_during_other_projection_backoff(self):
        client = self.guest(AsyncMock())
        client.bridge.local_bridge = None
        client.invite["native_loot_input"] = True
        client.last_game = {"state": "connected", "map": "CrossRoads"}
        attempts = []

        async def other_projection(*_args, **_kwargs):
            attempts.append("other")
            raise RuntimeError("other projection unavailable")

        async def lids(_client):
            attempts.append("lids")

        with (patch.object(service, "project_players", side_effect=other_projection) as other,
              patch.object(client.crate_lids, "sync", side_effect=lids) as restore):
            await client.project_gameplay()
            await client.project_gameplay()

        self.assertEqual(attempts, ["other", "lids", "lids"])
        self.assertEqual(other.await_count, 1)
        self.assertEqual(restore.await_args_list, [call(client), call(client)])

    async def test_aim_edges_request_immediately_and_unchanged_aim_keeps_the_snapshot_cadence(self):
        zone = "CrossRoads"
        aim = native_player_avatar.LOCAL_AIM
        reply = {"ok": True, "gameplay": {}, "zone_epoch": "epoch", "zone": zone}
        request = AsyncMock(return_value=reply)
        client = self.guest(request)
        client.zone_epoch, client.expected_zone = "epoch", zone
        client.last_game = {"state": "connected", "map": zone, aim: False, "player_local_sprint": False}
        clock = Mock(return_value=100.0)

        with patch.object(service, "time", SimpleNamespace(monotonic=clock)):
            await client.refresh_gameplay(project=False)
            clock.return_value = 100.1
            client.last_game[aim] = True
            await client.refresh_gameplay(project=False)
            await client.refresh_gameplay(project=False)
            self.assertEqual(request.await_count, 2)
            clock.return_value = 100.2
            client.last_game[aim] = False
            await client.refresh_gameplay(project=False)
            clock.return_value = 100.69
            await client.refresh_gameplay(project=False)
            self.assertEqual(request.await_count, 3)
            clock.return_value = 100.71
            await client.refresh_gameplay(project=False)

        self.assertEqual(request.await_args_list, [
            call({**BASELINE_REQUEST, "avatar_aim": held, "sprinting": False, "zone_epoch": "epoch"}, timeout=2)
            for held in (False, True, False, False)
        ])

    async def test_live_motion_handles_sprint_edges_between_reliable_snapshots(self):
        aim = native_player_avatar.LOCAL_AIM
        request = AsyncMock(return_value={"ok": True, "gameplay": {}, "zone_epoch": "epoch", "zone": CROSSROADS})
        client = self.guest(request)
        client.zone_epoch, client.expected_zone = "epoch", CROSSROADS
        client.last_game = {"state": "connected", "map": CROSSROADS, "save_scope": "save",
                            aim: False, "player_local_sprint": False}
        visit = ("session", "epoch", CROSSROADS, "pawn")
        client.stock_interaction_scope = Mock(return_value=visit)
        motion = client.avatar_motion_coverage
        motion.binding = (visit, "save")
        motion.sent_at = motion.received_at = 100.0
        clock = Mock(return_value=100.0)

        with patch.object(service, "time", SimpleNamespace(monotonic=clock)):
            await client.refresh_gameplay(project=False)
            for now, sprinting in ((100.1, True), (100.2, False), (100.3, True)):
                clock.return_value = now
                client.last_game["player_local_sprint"] = sprinting
                await client.refresh_gameplay(project=False)
            self.assertEqual(request.await_count, 1)

            # An expired or partial feed releases a pending edge before the next poll.
            clock.return_value = 100.41
            motion.sent_at = 100.4
            await client.refresh_gameplay(project=False)
            self.assertEqual(request.await_count, 2)

            # Polling still supplies the reliable fallback while the pose feed works.
            clock.return_value = 100.92
            motion.sent_at = motion.received_at = 100.9
            await client.refresh_gameplay(project=False)

            # Motion from a previous pawn cannot suppress updates from the current seat.
            clock.return_value = 101.0
            client.stock_interaction_scope.return_value = (*visit[:3], "replacement")
            client.last_game["player_local_sprint"] = False
            await client.refresh_gameplay(project=False)

        self.assertEqual(request.await_args_list, [
            call({**BASELINE_REQUEST, "avatar_aim": aimed, "sprinting": sprinting, "zone_epoch": "epoch"}, timeout=2)
            for aimed, sprinting in ((False, False), (False, True), (False, True), (False, False))
        ])

    async def test_snapshot_handoff_coalesces_aim_and_sprint_edges_while_waiting(self):
        zone = "CrossRoads"
        aim = native_player_avatar.LOCAL_AIM
        started, release = asyncio.Event(), asyncio.Event()
        reply = {"ok": True, "gameplay": {}, "zone_epoch": "epoch", "zone": zone}

        async def request(payload, *, timeout):
            if not started.is_set():
                started.set()
                await release.wait()
            return reply

        transport_request = AsyncMock(side_effect=request)
        client = self.guest(transport_request)
        client.zone_epoch, client.expected_zone = "epoch", zone
        client.last_game = {"state": "connected", "map": zone, aim: True, "player_local_sprint": False}
        waiting = asyncio.create_task(client.refresh_gameplay(project=False))
        self.addAsyncCleanup(self.cancel_wait, waiting)
        await asyncio.wait_for(started.wait(), .5)
        first = client.snapshot_request
        client.last_game.update({aim: False, "player_local_sprint": False})
        await client.refresh_gameplay(project=False, wait=False)
        client.last_game.update({aim: False, "player_local_sprint": True})
        await client.refresh_gameplay(project=False, wait=False)
        self.assertIs(client.snapshot_request, first)
        self.assertEqual(transport_request.await_count, 1)
        release.set()
        await asyncio.wait_for(waiting, .5)
        self.assertIsNotNone(client.snapshot_request)
        self.assertIsNot(client.snapshot_request, first)
        await client.refresh_gameplay(project=False)
        self.assertEqual(transport_request.await_args_list, [
            call({**BASELINE_REQUEST, "avatar_aim": aimed, "sprinting": sprinting, "zone_epoch": "epoch"}, timeout=2)
            for aimed, sprinting in ((True, False), (False, True))
        ])
        self.assertIsNone(client.snapshot_request)

    async def test_aim_edge_waits_for_the_exact_joined_map_and_resends_in_the_new_epoch(self):
        source, destination = "Observatory", "CrossRoads"
        aim = native_player_avatar.LOCAL_AIM
        reply = {"ok": True, "gameplay": {}, "zone_epoch": "new", "zone": destination}
        request = AsyncMock(return_value=reply)
        client = self.guest(request)
        client.zone_epoch, client.expected_zone = "old", source
        client.last_game = {"state": "connected", "map": source, aim: True}
        clock = Mock(return_value=100.0)

        with patch.object(service, "time", SimpleNamespace(monotonic=clock)):
            await client.refresh_gameplay(project=False, wait=False)
            await asyncio.sleep(0)
            client.last_game[aim] = False
            await client.refresh_gameplay(project=False, wait=False)
            self.assertTrue(client.needs_travel)
            self.assertIsNone(client.snapshot_request)
            self.assertEqual(request.await_count, 1)

            client.needs_travel = False
            clock.return_value = 100.6
            await client.refresh_gameplay(project=False)
            client.last_game.update(map=destination)
            await client.refresh_gameplay(project=False)

        self.assertEqual(request.await_args_list, [
            call({**BASELINE_REQUEST, "avatar_aim": True, "zone_epoch": "old"}, timeout=2),
            call(BASELINE_REQUEST, timeout=2),
            call({**BASELINE_REQUEST, "avatar_aim": False, "zone_epoch": "new"}, timeout=2),
        ])

    async def test_cancellation_discards_a_completed_snapshot_from_old_session(self):
        request = AsyncMock(return_value={"ok": True, "gameplay": {"old": True}, "zone_epoch": "retired"})
        client = self.guest(request)
        await client.refresh_gameplay(project=False, wait=False)
        await asyncio.sleep(0)
        self.assertTrue(client.gameplay_snapshot_ready())
        await client.cancel_gameplay_snapshot()
        await client.refresh_gameplay(project=False, wait=False)
        self.assertEqual(client.gameplay, {})
        self.assertIsNone(client.snapshot_request)

    async def test_incomplete_snapshot_keeps_current_visit_and_requests_a_fresh_baseline(self):
        source, destination = OBSERVATORY, CROSSROADS
        epoch, later = "a" * 32, "b" * 32
        full = {"ok": True, "gameplay": {"players": {}}, "zone_epoch": epoch, "zone": source,
                gameplay_snapshot.REVISION: "c" * 32}
        refreshed = {**full, "gameplay": {"players": {"host": {"health": 80}}},
                     gameplay_snapshot.REVISION: "d" * 32}
        valid = {**full, "zone_epoch": later, "zone": destination, gameplay_snapshot.REVISION: "e" * 32}
        incomplete = {key: value for key, value in valid.items() if key != "zone"}
        for bad in (incomplete, {**valid, "zone_epoch": []}, {**valid, "zone_epoch": epoch},
                    {**valid, "travel_in_progress": "False"}):
            with self.subTest(bad=bad):
                request = AsyncMock(side_effect=(full, bad, refreshed, valid))
                client = self.guest(request)
                client.last_game = {"state": "connected", "map": source}
                await client.refresh_gameplay(project=False)
                old_state = client.gameplay
                old_seen = client.gameplay_seen
                self.assertEqual(client.gameplay_snapshots.base, full[gameplay_snapshot.REVISION])

                client.next_snapshot = 0
                await client.refresh_gameplay(project=False)
                self.assertIs(client.gameplay, old_state)
                self.assertEqual(client.gameplay_seen, old_seen)
                self.assertEqual((client.zone_epoch, client.expected_zone), (epoch, source))
                self.assertFalse(client.needs_travel)
                self.assertIsNone(client.gameplay_snapshots.base)
                client.control.event.assert_any_call("gameplay_snapshot_unavailable", error_type="LinkError",
                                                     reason="invalid_gameplay_snapshot_visit")

                client.next_snapshot = 0
                await client.refresh_gameplay(project=False)
                self.assertEqual(request.await_args.args[0], BASELINE_REQUEST)
                self.assertEqual(client.gameplay, refreshed["gameplay"])
                self.assertEqual((client.zone_epoch, client.expected_zone), (epoch, source))
                self.assertFalse(client.needs_travel)

                client.next_snapshot = 0
                await client.refresh_gameplay(project=False)
                self.assertEqual(request.await_args.args[0][gameplay_snapshot.BASE], refreshed[gameplay_snapshot.REVISION])
                self.assertEqual((client.zone_epoch, client.expected_zone), (later, destination))
                self.assertTrue(client.needs_travel)

    async def test_zone_loading_hint_is_idempotent_until_abort_or_departure(self):
        source, destination = sorted(PLAYTEST_MAPS)
        reply = {"ok": True, "gameplay": {}, "zone_epoch": "current", "zone": source,
                 "travel_in_progress": True, "loading_zone": destination}
        request = AsyncMock(side_effect=[
            {**reply, "loading_zone": []}, reply, reply,
            {**reply, "loading_zone": None, "travel_in_progress": False}, reply,
            {**reply, "loading_zone": None, "zone_epoch": "next", "zone": destination},
        ])
        client = self.guest(request)
        client.host_session, client.zone_epoch, client.expected_zone = "session", "current", source
        client.last_game = {"state": "connected", "map": source, "native_zone_loading_support": True}
        client.bridge.command = AsyncMock(return_value={
            "map": source,
            "native_zone_loading_cover": destination,
            "native_zone_loading_cue": {"destination": destination, "seat": "guest", "dispatched": True},
        })
        for _ in range(6):
            client.next_snapshot = 0
            await client.refresh_gameplay(project=False)
        self.assertEqual(client.bridge.command.await_args_list, [
            call("native-zone-loading-start", destination, source, timeout=2),
            call("native-zone-loading-clear", destination, timeout=2),
            call("native-zone-loading-start", destination, source, timeout=2),
        ])
        self.assertEqual(client.loading_zone, destination)
        self.assertTrue(client.needs_travel)
        presentations = [event for event in client.control.event.call_args_list
                         if event.args[0] == "zone_transition_presentation"]
        self.assertEqual(presentations, [call("zone_transition_presentation", destination=destination,
                                              seat="guest", cue=True, covered=True)] * 2)

    async def test_native_guest_travel_cover_is_scoped_and_cancelled_on_aborted_hint(self):
        client = self.guest(AsyncMock())
        source, destination = sorted(PLAYTEST_MAPS)
        session, visit = "a" * 32, "b" * 32
        client.invite["character_id"] = "12345678-1234-1234-1234-1234567890ab"
        scope = client.invite["character_id"].replace("-", "")
        client.host_session, client.zone_epoch, client.expected_zone = session, visit, source
        client.last_game = {"state": "connected", "map": source, "native_zone_loading_support": True}
        client.bridge.resident_guest_native_status = True
        client.bridge.command = AsyncMock()
        client.server_transitioning = True
        await client.sync_zone_loading(destination)
        await client.sync_zone_loading(destination)
        self.assertEqual(client.source_fade[:2], ((session, visit, source), destination))
        client.server_transitioning = False
        await client.sync_zone_loading(None)
        self.assertEqual(client.bridge.command.await_args_list, [
            call("native-resident-guest-fade", scope, session, visit, destination, timeout=2),
            call("native-resident-guest-fade", scope, session, visit, "-", timeout=2),
        ])
        self.assertIsNone(client.source_fade)
        self.assertIsNone(client.loading_zone)

    async def test_changed_visit_holds_only_the_remaining_guest_source_fade(self):
        source, destination = sorted(PLAYTEST_MAPS)
        session, prior, next_visit = "a" * 32, "b" * 32, "c" * 32
        source_visit = session, prior, source
        source_frame = {"state": "disconnected", "mode": "client", "map": source, "native_zone_loading_support": True}
        for scenario, started, expected_seconds in (
            ("late", None, 1.0), ("early", 9.25, .25), ("elapsed", 8.0, None),
            ("refused", None, None), ("unknown route", None, None), ("wrong world", None, None),
            ("initial", None, None), ("same visit", None, None), ("new host", None, None),
            ("cancelled", None, 1.0),
        ):
            with self.subTest(scenario=scenario):
                reply = {"ok": True, "gameplay": {}, "zone_epoch": next_visit, "zone": destination,
                         "zone_fade_from": source}
                if scenario == "unknown route":
                    del reply["zone_fade_from"]
                if scenario == "same visit":
                    reply.update(zone_epoch=prior, zone=source)
                client = self.guest(AsyncMock(return_value=reply))
                client.transport.game_access = True
                client.host_session = "d" * 32 if scenario == "new host" else session
                client.zone_epoch, client.expected_zone = prior, source
                client.game_visit = None if scenario == "initial" else source_visit
                state = dict(source_frame, map=runtime.MENU) if scenario == "wrong world" else source_frame
                client.bridge.snapshot.return_value = state
                client.last_game = state
                response = {"map": source, "native_zone_loading_cover": destination}
                client.bridge.command = AsyncMock(return_value=response,
                                                   side_effect=RuntimeError if scenario == "refused" else None)
                if started is not None:
                    client.source_fade = source_visit, destination, started
                    client.loading_zone = destination
                client.leave_for_rejoin, client.open_game_link = AsyncMock(), AsyncMock()
                await client.refresh_gameplay(project=False)

                async def wait_for_fade(_seconds):
                    client.leave_for_rejoin.assert_not_awaited()
                    if scenario == "cancelled":
                        client.stopping = True

                with (patch.object(service, "time", SimpleNamespace(monotonic=lambda: 10.0)),
                      patch.object(asyncio, "sleep", new_callable=AsyncMock, side_effect=wait_for_fade) as delay):
                    await client.reconcile_game()
                if scenario in ("late", "refused", "cancelled"):
                    client.bridge.command.assert_awaited_once_with("native-zone-loading-start", destination, source, timeout=2)
                else:
                    client.bridge.command.assert_not_awaited()
                if expected_seconds is None:
                    delay.assert_not_awaited()
                else:
                    delay.assert_awaited_once_with(expected_seconds)
                if scenario == "cancelled":
                    client.leave_for_rejoin.assert_not_awaited()
                    client.open_game_link.assert_not_awaited()
                else:
                    expected_leave = (state,) if scenario in ("initial", "same visit", "new host") else (state, destination)
                    client.leave_for_rejoin.assert_awaited_once_with(*expected_leave)
                    client.open_game_link.assert_awaited_once()

    async def test_zone_loading_retries_an_unconfirmed_cover_in_the_disconnecting_source(self):
        source, destination = sorted(PLAYTEST_MAPS)
        client = self.guest(AsyncMock())
        client.host_session, client.zone_epoch, client.expected_zone = "session", "current", source
        client.server_transitioning = True
        client.last_game = {"state": "connected", "mode": "client", "map": source,
                            "native_zone_loading_support": True}
        client.bridge.command = AsyncMock(side_effect=[{"map": source}, {
            "map": source,
            "native_zone_loading_cover": destination,
            "native_zone_loading_cue": {"destination": destination, "seat": "guest", "dispatched": True},
        }])
        await client.sync_zone_loading(destination)
        self.assertIsNone(client.source_fade)
        self.assertEqual(client.loading_zone, destination)
        client.last_game["state"] = "disconnected"
        await client.sync_zone_loading(destination)
        await client.sync_zone_loading(destination)
        self.assertEqual(client.source_fade[:2], (("session", "current", source), destination))
        self.assertEqual(client.bridge.command.await_args_list, [
            call("native-zone-loading-start", destination, source, timeout=2),
            call("native-zone-loading-start", destination, source, timeout=2),
        ])

    async def test_stock_door_receipt_projects_before_the_next_world_snapshot(self):
        door = native_stock_door
        area = "/Game/Classes/Maps/Observatory_P"
        actor = f"Door_BP_C {area}.Observatory_P:PersistentLevel.Door_BP_C_1"
        epoch = "c" * 32
        closed = dict(locked=False, broken=False, open=False, pitch=0, yaw=0, roll=0, x=0, y=0, z=0)
        opened = dict(closed, open=True, yaw=90)
        delta = {"map": area, "epoch": epoch, "sequence": 10, "doors": {actor: opened}}
        request = AsyncMock(return_value={"ok": True, door.DELTA: delta})
        client = self.guest(request)
        client.transport.connected = True
        client.zone_epoch = epoch
        client.last_game = {"state": "connected", "map": area, door.KEY: {actor: closed}}
        client.bridge.command = AsyncMock(return_value={**client.last_game, door.KEY: {actor: opened}})
        await client.gameplay_action(door.ACTION, "a" * 32, actor)
        client.bridge.command.assert_awaited_once_with(door.TAG + "-project", area, f"{actor}|0|0|1|0|90|0|0|0|0", timeout=4)
        self.assertEqual(client.last_game[door.KEY][actor], opened)
        await client.gameplay_action(door.ACTION, "a" * 32, actor)
        self.assertEqual(client.bridge.command.await_count, 1)

    async def test_older_world_snapshot_cannot_reverse_a_confirmed_door_pose(self):
        door = native_stock_door
        area, epoch = OBSERVATORY, "c" * 32
        actor = f"Door_BP_C {area}.Observitory_P:PersistentLevel.Door_BP_C_1"
        closed = dict(locked=False, broken=False, open=False, pitch=0, yaw=0, roll=0, x=0, y=0, z=0)
        opened = dict(closed, open=True, yaw=90)
        older = {"map": area, "epoch": epoch, "sequence": 9, "doors": {actor: closed}}
        confirmed = {**older, "sequence": 10, "doors": {actor: opened}}
        request = AsyncMock(return_value={"ok": True, door.DELTA: confirmed})
        client = self.guest(request)
        client.transport.connected = True
        client.zone_epoch = epoch
        client.last_game = {"state": "connected", "map": area, door.KEY: {actor: closed}}
        client.bridge.command = AsyncMock(return_value={**client.last_game, door.KEY: {actor: opened}})
        await client.gameplay_action(door.ACTION, "a" * 32, actor)
        request.return_value = {"ok": True, "zone": area, "zone_epoch": epoch, gameplay_snapshot.REVISION: "d" * 32,
                                "gameplay": {door.KEY: older, "host_world": {"clock": 9}}}
        await client.refresh_gameplay(project=False)
        self.assertEqual(client.gameplay[door.KEY], confirmed)
        self.assertEqual(client.gameplay["host_world"], {"clock": 9})
        request.return_value = {**request.return_value, gameplay_snapshot.BASE: "d" * 32, gameplay_snapshot.REVISION: "e" * 32,
                                gameplay_snapshot.DELTA: {"changed": {door.KEY: {**older, "sequence": 11}}, "removed": []}}
        del request.return_value["gameplay"]
        client.next_snapshot = 0
        await client.refresh_gameplay(project=False)
        self.assertEqual(client.gameplay[door.KEY], {**older, "sequence": 11})

    async def test_door_receipt_keeps_an_inflight_snapshot_with_other_world_changes(self):
        door = native_stock_door
        area, epoch = OBSERVATORY, "c" * 32
        actor = f"Door_BP_C {area}.Observitory_P:PersistentLevel.Door_BP_C_1"
        closed = dict(locked=False, broken=False, open=False, pitch=0, yaw=0, roll=0, x=0, y=0, z=0)
        opened = dict(closed, open=True, yaw=90)
        delta = {"map": area, "epoch": epoch, "sequence": 10, "doors": {actor: opened}}
        started, finish = asyncio.Event(), asyncio.Event()

        async def request(payload, *, timeout):
            if payload["action"] == door.ACTION:
                return {"ok": True, door.DELTA: delta}
            started.set()
            await finish.wait()
            return {"ok": True, "zone": area, "zone_epoch": epoch, "gameplay": {"host_world": {"clock": 9}}}

        client = self.guest(AsyncMock(side_effect=request))
        client.transport.connected = True
        client.zone_epoch = epoch
        client.last_game = {"state": "connected", "map": area, door.KEY: {actor: closed}}
        client.bridge.command = AsyncMock(return_value={**client.last_game, door.KEY: {actor: opened}})
        await client.refresh_gameplay(project=False, wait=False)
        await asyncio.wait_for(started.wait(), 1)
        pending = client.snapshot_request

        await client.gameplay_action(door.ACTION, "a" * 32, actor)
        self.assertEqual(client.gameplay[door.KEY], delta)
        self.assertIs(client.snapshot_request, pending)
        self.assertFalse(pending.done())

        finish.set()
        await client.refresh_gameplay(project=False)
        self.assertEqual(client.gameplay, {door.KEY: delta, "host_world": {"clock": 9}})
        self.assertEqual(client.transport.request.await_count, 2)

    async def test_native_host_subscribes_its_request_wait_to_the_stock_mailbox(self):
        host = service.Host.__new__(service.Host)
        host.last_game = {service.NATIVE_RESIDENT_HOST_STATUS: True}
        host.native_loot_input = True
        host.native_request_ready = asyncio.Event()
        host.mindcore_carry = None
        host.stock_doors = Mock()
        host.resident_audio = SimpleNamespace(close=AsyncMock())
        transport = object()
        entered = []

        @contextlib.asynccontextmanager
        async def watch(subscriber, *, presentation_ready):
            self.assertIs(subscriber, host.native_request_ready)
            self.assertIsNone(presentation_ready)
            entered.append(True)
            try:
                subscriber.set()
                yield asyncio.Event()
            finally:
                entered.pop()

        async def run(bridge, active_transport, *, pause_exit, native_input_wake):
            self.assertIs(bridge.local_bridge.resident_crate_input_wake, watch)
            self.assertIs(active_transport, transport)
            self.assertIsNone(pause_exit)
            self.assertTrue(native_input_wake)
            self.assertTrue(entered and host.native_request_ready.is_set())

        host.run_resident_host = AsyncMock(side_effect=run)
        bridge = SimpleNamespace(local_bridge=SimpleNamespace(resident_crate_input_wake=watch))
        await host.run(bridge, transport)
        host.run_resident_host.assert_awaited_once()
        host.resident_audio.close.assert_awaited_once()
        self.assertFalse(entered)
        self.assertIsNone(host.prop_carry_bridge)

    async def test_failed_host_update_worker_does_not_change_the_pause_exit(self):
        host = service.Host.__new__(service.Host)
        host.last_game = {service.NATIVE_RESIDENT_HOST_STATUS: True}
        host.control = Mock()
        host.native_loot_input = False
        host.mindcore_carry = None
        host.stock_doors = Mock()
        host.resident_audio = SimpleNamespace(close=AsyncMock())
        bridge = SimpleNamespace(local_bridge=None)
        transport = Mock(spec=service.link.HostLink)
        pause = Mock()
        failed, cues_finished = asyncio.Event(), asyncio.Event()

        async def fail_updates(_transport):
            failed.set()
            raise RuntimeError("background update rejected")

        async def relay_cues(*_args, **_kwargs):
            try:
                await asyncio.Future()
            finally:
                cues_finished.set()

        async def play_and_quit(*_args, **_kwargs):
            await failed.wait()
            await asyncio.sleep(0)
            host.control.event.assert_called_once_with(
                "host_worker_failed", worker="world-updates", retain_fault=True, error_type="RuntimeError", faults_truncated=False,
                faults=[{"type": "RuntimeError", "source": Path(__file__).name, "function": "fail_updates", "line": ANY}])
            host.session_stop_reason = "host_session_ended"

        host.relay_gameplay_changes = fail_updates
        host.run_resident_host = play_and_quit
        with (patch.object(service.native_footsteps, "enabled", return_value=False),
              patch.object(service.resident_avatar_motion, "enabled", return_value=False),
              patch.object(service.native_weapon_fire_view, "relay_resident_host", relay_cues)):
            await asyncio.wait_for(host.run(bridge, transport, pause_exit=pause), 1)

        self.assertTrue(cues_finished.is_set())
        host.resident_audio.close.assert_awaited_once()
        self.assertEqual(host.session_stop_reason, "host_session_ended")
        transport.set_drop_pose_handler.assert_called_with(None)
        pause.close.assert_called_once_with()

    async def test_resident_world_update_retries_the_notice_without_interrupting_drop_motion(self):
        host = service.Host.__new__(service.Host)
        host.stopping = host.transitioning = host.native_checkpoint_unsafe = False
        host.gameplay_change_scope = host.gameplay_change_state = None
        host.gameplay_change_avatar_rows = {}
        host.game_link_connected = Mock(return_value=True)
        host.zone_epoch = "a" * 32
        host.stock_doors = native_stock_door.Interactions()
        host.world_loot = native_world_loot.Projection()
        host.control = Mock()
        host.authenticated_guest = {"admitted": ("guest", "character")}.get
        host.guest_wallet_receipts = {}
        host.guest_pickup_revisions = {}
        host.resident_quest_rewards = SimpleNamespace(earned={})
        host.resident_drops = SimpleNamespace(take_motion=Mock(return_value=[
            service.resident_drops.DropPose("host", (0, 0, 0), b"pose"),
        ]))
        host.last_seen = 0
        host.destructible_roster = Mock()
        host.destructible_roster.observe.return_value = None
        host.fixed_explosive_roster = service.native_anomaly_effects.FixedExplosiveHostView()
        host.stock_quest_journal = Mock()
        host.stock_quest_journal.frame.return_value = None
        host.voice_audio = Mock(revision=0)
        host.avatar_looks = Mock()
        host.avatar_looks.source_rows.return_value = {}
        host.party = {}
        host.last_game = {"state": "hosting", "map": OBSERVATORY, service.NATIVE_RESIDENT_HOST_STATUS: True}
        fixed = service.native_anomaly_effects.FIXED_EXPLOSIVES
        prop = f"{OBSERVATORY}.{OBSERVATORY.rsplit('/', 1)[-1]}:PersistentLevel.Prop_Standing_FuelTank_C_1"
        host.last_game[fixed] = {prop: {"destroyed": False, "damaged_mesh": False, "burning": False, "health": 20}}
        transport = Mock(spec=service.link.HostLink)
        transport.send_gameplay_change.side_effect = [OSError("relay busy"), OSError("relay busy"), None]

        async def ticks():
            yield
            host.last_game[fixed] = {prop: {**host.last_game[fixed][prop], "burning": True}}
            yield
            self.assertEqual(transport.send_drop_poses.call_count, 2)
            yield
            host.last_game[fixed] = {prop: {"destroyed": True, "damaged_mesh": True, "burning": False, "health": 0}}
            yield
            host.last_game[fixed] = {prop: {**host.last_game[fixed][prop], "health": -1}}
            yield

        with patch.object(service.link, "network_ticks", ticks):
            await host.relay_gameplay_changes(transport)

        self.assertEqual(transport.send_gameplay_change.call_args_list, [call(host.zone_epoch)] * 3)
        self.assertEqual(transport.send_drop_poses.call_count, 5)
        frames_for, allowed = transport.send_drop_poses.call_args.args
        self.assertTrue(allowed("admitted"))
        self.assertFalse(allowed("unauthenticated"))
        self.assertEqual(frames_for("admitted"), (b"pose",))
        host.control.event.assert_called_once()
        self.assertEqual(host.control.event.call_args.args, ("host_world_update_retry",))
        self.assertEqual(host.control.event.call_args.kwargs["lane"], "gameplay-change")
        self.assertFalse(host.native_checkpoint_unsafe)

    def test_stock_drop_pose_targets_nearby_observers_and_keeps_the_final_pose(self):
        host = service.Host.__new__(service.Host)
        host.zone_epoch = "a" * 32
        host.last_seen = service.time.monotonic()
        seats = {"owner": [(0, 0, 0), "owned pawn"], "near": [(2900, 0, 0), "near pawn"],
                 "far": [(3100, 0, 0), "far pawn"], "rebound": [(9000, 0, 0), "stale pawn"]}
        host.authenticated_guest = lambda guest: (guest, guest) if guest in seats else None
        host.native_recipients = lambda: {
            seat: {"alias": seat, "pawn": seat + " pawn", "connected": True} for seat in seats
        }
        host.last_game = {"pawns": {seat: {"location": list(point), "name": name}
                                    for seat, (point, name) in seats.items()}}
        host.resident_drops = SimpleNamespace(take_motion=Mock(return_value=(
            service.resident_drops.DropPose("owner", (0, 0, 0), b"moving"),
            service.resident_drops.DropPose("owner", None, b"settled"),
        )))
        transport = Mock(spec=service.link.HostLink)
        with patch.object(service.time, "monotonic", return_value=host.last_seen):
            host.relay_stock_drop_motion(transport)
        frames_for, allowed = transport.send_drop_poses.call_args.args
        self.assertEqual(frames_for("near"), (b"moving", b"settled"))
        self.assertEqual(frames_for("far"), (b"settled",))
        self.assertEqual(frames_for("owner"), ())
        self.assertEqual(frames_for("rebound"), (b"moving", b"settled"))
        self.assertEqual(frames_for("unknown"), ())
        self.assertFalse(allowed("unknown"))

        host.last_game["pawns"]["far"]["location"][0] = 2900
        host.relay_stock_drop_motion(transport)
        frames_for, _ = transport.send_drop_poses.call_args.args
        self.assertEqual(frames_for("far"), (b"moving", b"settled"))

        host.last_game["pawns"]["far"]["location"][0] = 3100
        host.last_seen -= 1
        host.relay_stock_drop_motion(transport)
        frames_for, _ = transport.send_drop_poses.call_args.args
        self.assertEqual(frames_for("far"), (b"moving", b"settled"))

    async def test_resident_guest_world_projection_retries_from_the_new_visit(self):
        client = self.guest(AsyncMock())
        client.bridge.resident_guest_native_status = True
        client.zone_epoch = "a" * 32
        visits = []

        async def project():
            visits.append(client.zone_epoch)
            if len(visits) == 1:
                client.zone_epoch = "b" * 32
                raise RuntimeError("projection delayed at travel")
            client.stopping = True

        client.project_world_loot = project
        client.world_loot_wake.set()
        await asyncio.wait_for(client.run_world_loot(), 1)

        self.assertEqual(visits, ["a" * 32, "b" * 32])
        client.control.event.assert_called_once()
        self.assertEqual(client.control.event.call_args.args, ("guest_world_update_retry",))
        self.assertEqual(client.control.event.call_args.kwargs["lane"], "loot-projection")

    async def test_bridge_idle_wait_wakes_for_a_host_request_without_local_input(self):
        with TemporaryDirectory() as temporary:
            bridge = runtime.Bridge(Path(temporary), Mock())
            host = self.host_native_queue()
            wait = asyncio.create_task(bridge.wait_for_interaction(5, wake_event=host.native_request_ready))
            self.addAsyncCleanup(self.cancel_wait, wait)
            await asyncio.sleep(0)
            first = asyncio.create_task(host.enqueue_native_request("guest", {"action": "first"}))
            second = asyncio.create_task(host.enqueue_native_request("guest", {"action": "second"}))
            for task in first, second:
                self.addAsyncCleanup(self.cancel_wait, task)
            await asyncio.wait_for(wait, .5)
            self.assertEqual(host.native_requests.qsize(), 2)
            # A disconnected guest cancels its request before the game can dispatch it.
            await self.cancel_wait(first)
            await self.cancel_wait(second)
            await host.service_guest_native_requests(bridge)
            self.assertFalse(host.native_request_ready.is_set())
            self.assertTrue(host.native_requests.empty())

    def host_native_queue(self):
        host = service.Host.__new__(service.Host)
        host.native_requests = service.NativeRequestQueue(host.native_request_peers)
        host.native_request_ready = asyncio.Event()
        host.stopping = host.native_checkpoint_unsafe = host.transitioning = False
        host.party = {"wipe": None}
        host.zone_epoch = "visit"
        host.last_game = {"map": OBSERVATORY, "state": "hosting"}
        host.authenticated_guest = lambda guest: ("guest", f"character-{guest}")
        host.guest_lease_ids = Mock(return_value={f"character-{guest}": f"lease-{guest}" for guest in (
            "guest", "private-guest", "other", "new", "departed", "first", "second", "0", "1", "2", "3",
        )})
        host.guest_leave_pending = Mock(return_value=False)
        host.pickup_audio = Mock()
        host.pickup_audio.frame.return_value = None
        host.control = Mock()
        return host

    def stage_native_request(self, host, guest, request, response):
        identity = host.authenticated_guest(guest)
        entry = service.NativeGuestRequest(guest, request, response, identity,
                                           host.guest_lease_ids()[identity[1]], host.native_request_visit(), None)
        host.native_requests.put_nowait(entry)

    async def test_optional_shop_catalog_failures_preserve_committed_trade(self):
        shop = service.native_finite_shop
        actor = shop.MERCHANTS[OBSERVATORY]
        operation = "a" * 32
        request = {"action": "native-finite-shop-sell", "target": f"{'A' * 32}@100",
                   "merchant": actor, "operation_id": operation}
        trade = {"native_finite_sale": {"map": OBSERVATORY, "actor": actor, "pawn": "guest pawn"}}
        catalog = {"map": OBSERVATORY, "actor": actor, "wallet_after": 500,
                   "count": 0, "offers": [], "stock_revision": 10}
        for condition in ("available", "busy", "oversize", "travel"):
            with self.subTest(condition=condition):
                host = self.host_native_queue()
                host.native_shop_view = True
                host.last_game[service.NATIVE_RESIDENT_HOST_STATUS] = True
                response = asyncio.get_running_loop().create_future()
                self.stage_native_request(host, "guest", request, response)

                async def read(*args):
                    if condition == "busy":
                        raise service.LocalCommandDeferred("bridge busy")
                    if condition == "oversize":
                        return dict(catalog, offers=["x" * 32768], count=1)
                    if condition == "travel":
                        host.zone_epoch = "next visit"
                    return catalog

                with (patch.object(shop, "perform", AsyncMock(return_value=trade)) as perform,
                      patch.object(shop, "read_trade_catalog", AsyncMock(side_effect=read)) as fetch):
                    await host.service_guest_native_requests(Mock())
                    perform.assert_awaited_once()
                    fetch.assert_awaited_once()
                expected = {"ok": True, **trade}
                if condition == "available":
                    expected["native_finite_shop"] = catalog
                self.assertEqual(response.result(), expected)
                self.assertNotIn("native_finite_shop", trade)
                self.assertFalse(host.native_checkpoint_unsafe)
                self.assertFalse(host.stopping)

    async def test_host_checks_source_visit_before_admitting_the_action(self):
        host = self.host_native_queue()
        host.zone_epoch = "a" * 32
        host.enqueue_native_request = AsyncMock(return_value={"ok": True})
        request = {"action": service.native_loose_pickup.CLAIM, "target": "item", "operation_id": "a" * 32}
        refused = {"ok": False, "error": "game_snapshot_unavailable"}
        self.assertEqual(host.guest_request("guest", request), refused)
        self.assertEqual(host.guest_request("guest", {**request, "zone_epoch": "b" * 32}), refused)
        host.enqueue_native_request.assert_not_called()
        current = {**request, "zone_epoch": host.zone_epoch}
        self.assertEqual(await host.guest_request("guest", current), {"ok": True})
        host.enqueue_native_request.assert_awaited_once_with("guest", request)
        self.assertIn("zone_epoch", current)

    async def test_guest_never_stamps_a_source_pawn_with_the_destination_visit(self):
        request = AsyncMock(return_value={"ok": True})
        client = self.guest(request)
        client.zone_epoch, client.expected_zone, client.host_session = "b" * 32, OBSERVATORY, "session"
        client.last_game = {"state": "connected", "map": OBSERVATORY}
        client.game_visit = ("session", "a" * 32, OBSERVATORY)
        client.transport.connected = True
        with self.assertRaisesRegex(RuntimeError, "game_connection_unavailable"):
            await client.gameplay_action("native-loot-open", "c" * 32, "source-crate")
        request.assert_not_called()

    async def test_connected_guest_waits_for_private_pawn_without_returning_to_title(self):
        request = AsyncMock()
        client = self.guest(request)
        client.invite["character_id"] = "c" * 32
        client.host_session, client.zone_epoch, client.expected_zone = "a" * 32, "b" * 32, OBSERVATORY
        visit = client.host_session, client.zone_epoch, OBSERVATORY
        client.game_visit = visit
        client.pending_game_join = visit, 10, None
        client.needs_travel = False
        client.bridge.resident_guest_native_status = True
        client.bridge.process.poll.return_value = None
        client.guest_inventory_bootstrap.ready = Mock(return_value=True)
        client.leave_for_rejoin = AsyncMock()
        client.check_host_end = Mock(return_value=False)
        scope = client.invite["character_id"]
        pawn = "Player_FP_C /Game/Test.Test:PersistentLevel.Player_FP_C_0"
        parser = runtime.Bridge(Path("unused"), None)
        header = (f"schema\t1\nseq\t11\nsession\tclient\tconnected\t{OBSERVATORY}\t0\t1\n"
                  f"native-save-scope\t{scope}\nnative-resident-guest-status\t1\n")
        pending = parser._parse_status(header + f"native-guest-binding-pending\t{pawn}\n")
        self.assertIsNotNone(pending)
        client.bridge.snapshot.return_value = pending
        await client.reconcile_game()
        self.assertEqual(client.native_bound_visit_scope(),
                         (client.control.generation, client.host_session, client.zone_epoch, pawn))
        self.assertIsNone(client.stock_interaction_scope())
        self.assertFalse(client._pending_game_connection(visit, pending))
        with self.assertRaisesRegex(RuntimeError, "game_connection_unavailable"):
            await client.gameplay_action("native-loose-pickup", "d" * 32, "item")
        request.assert_not_awaited()
        client.leave_for_rejoin.assert_not_awaited()

        client.bridge.snapshot.return_value = parser._parse_status(
            header + f"pawn\tlocal\t{pawn}\t100\t0\t0\t0\tController\t250\n")
        await client.reconcile_game()
        self.assertEqual(client.stock_interaction_scope(), (*visit, pawn))
        self.assertTrue(client._pending_game_connection(visit, client.last_game))
        client.leave_for_rejoin.assert_not_awaited()

    async def test_host_skips_stale_queued_work_before_the_next_valid_action(self):
        action = service.native_loose_pickup.CLAIM
        for change, reason in (
            ("visit", "game_snapshot_unavailable"), ("world", "game_snapshot_unavailable"),
            ("host_pawn", "game_snapshot_unavailable"), ("lease", "guest_not_active"),
            ("link", "guest_not_active"),
        ):
            with self.subTest(change=change):
                host = self.host_native_queue()
                host.last_game["pawns"] = {"local": {"name": "host-first"}}
                old = {"action": action, "target": "item", "operation_id": "old"}
                new = {**old, "operation_id": "new"}
                transport_current = Mock(return_value=True)
                token = service.link.host_action_current.set(transport_current)
                try:
                    pending = asyncio.create_task(host.enqueue_native_request("guest", old))
                    self.addAsyncCleanup(self.cancel_wait, pending)
                finally:
                    service.link.host_action_current.reset(token)
                await host.native_request_ready.wait()
                if change == "visit":
                    host.zone_epoch = "another visit"
                elif change == "world":
                    host.last_game["map"] = "/Game/AnotherMap"
                elif change == "host_pawn":
                    host.last_game["pawns"]["local"]["name"] = "host-second"
                elif change == "lease":
                    host.guest_lease_ids.return_value = {"character-guest": "new-lease"}
                else:
                    transport_current.return_value = False
                current = asyncio.create_task(host.enqueue_native_request("guest", new))
                self.addAsyncCleanup(self.cancel_wait, current)
                await asyncio.sleep(0)
                bridge = Mock()
                claim = AsyncMock(return_value={"claimed_by": "character-guest"})
                with patch.object(service.native_loose_pickup, "claim", claim):
                    await host.service_guest_native_requests(bridge)
                self.assertEqual(await pending, {"ok": False, "error": reason})
                self.assertEqual(await current, {"ok": True, "claimed_by": "character-guest"})
                claim.assert_awaited_once_with(host, bridge, "character-guest", "item", "new")
                self.assertTrue(host.native_requests.empty())
                self.assertFalse(host.native_request_ready.is_set() or host.native_checkpoint_unsafe)

    async def test_native_lane_refuses_a_replaced_guest_before_submission_and_finishes_an_issued_action(self):
        host = self.host_native_queue()
        bridge = LocalBridge(Mock())
        bridge._submit.return_value = 23
        bridge._wait.return_value = 1
        bridge._copy.return_value = 1
        first_current, second_current = Mock(return_value=True), Mock(return_value=True)
        entered = asyncio.Event()
        request = {"action": service.native_loose_pickup.CLAIM, "target": "item"}

        async def queue(operation, current):
            token = service.link.host_action_current.set(current)
            try:
                task = asyncio.create_task(host.enqueue_native_request("guest", {**request, "operation_id": operation}))
                self.addAsyncCleanup(self.cancel_wait, task)
                await host.native_request_ready.wait()
                return task
            finally:
                service.link.host_action_current.reset(token)

        async def claim(_host, local, _character, _target, operation):
            if operation == "retired":
                entered.set()
                await local.command(b"retired apply", 1)
            else:
                # A stock quest can fence travel before it sends the game command.
                host.transitioning = True
                try:
                    await local.command(b"current apply", 1)
                    second_current.return_value = False
                    await local.command(b"current receipt", 1)
                finally:
                    host.transitioning = False
            return {"result": operation}

        with patch.object(service.native_loose_pickup, "claim", side_effect=claim):
            async with bridge._lock:
                retired = await queue("retired", first_current)
                dispatch = asyncio.create_task(host.service_guest_native_requests(bridge))
                self.addAsyncCleanup(self.cancel_wait, dispatch)
                await asyncio.wait_for(entered.wait(), .5)
                first_current.return_value = False
            await dispatch
            self.assertEqual(await retired, {"ok": False, "error": "guest_not_active"})
            bridge._submit.assert_not_called()

            following = await queue("current", second_current)
            await host.service_guest_native_requests(bridge)
            self.assertEqual(await following, {"ok": True, "result": "current"})
            self.assertEqual([entry.args[0] for entry in bridge._submit.call_args_list],
                             [b"current apply", b"current receipt"])
        self.assertFalse(host.stopping or host.native_checkpoint_unsafe)

    async def test_retained_critter_pickup_owns_its_save_guard_without_blocking_other_guards(self):
        critter = service.native_critters
        pawn, epoch, operation = "guest pawn", "a" * 32, "b" * 32
        request = {"action": critter.ACTION, "target": f"{epoch}@42", "operation_id": operation}
        proof = {"map": OBSERVATORY, "number": "42", "pawn": pawn,
                 "class_path": "/Game/Classes/Items/Item_Frog.Item_Frog_C"}
        for interruption in (None, "retired", "external_guard"):
            with self.subTest(interruption=interruption):
                host = self.host_native_queue()
                character = "character-guest"
                host.zone_epoch = epoch
                host.party.update(players={character: {"downed": False}}, pending_spawns={}, receipts={})
                host.native_recipients = lambda: {character: {"connected": True, "pawn": pawn}}
                host.last_game["native_guest_save_retention"] = True
                host.pending_guest_saves = {character: (pawn,)}
                bridge = LocalBridge(Mock())
                bridge._submit.return_value = 23
                bridge._wait.return_value = 1
                bridge._copy.return_value = 1
                entered = asyncio.Event()

                async def command(action, *arguments, timeout):
                    self.assertEqual((action, arguments), (critter.ACTION, ("42", pawn)))
                    self.assertTrue(host.native_checkpoint_unsafe)
                    entered.set()
                    try:
                        await bridge.command(b"stock critter pickup", timeout)
                    except runtime.LocalCommandNotSubmitted:
                        # Some handlers release their provisional guard on a preflight refusal.
                        if interruption == "external_guard":
                            host.native_checkpoint_unsafe = False
                        raise
                    return {**host.last_game, critter.PROOF: proof}

                game = SimpleNamespace(command=command)
                connection = Mock(return_value=True)
                token = service.link.host_action_current.set(connection)
                try:
                    pending = asyncio.create_task(host.enqueue_native_request("guest", request))
                    self.addAsyncCleanup(self.cancel_wait, pending)
                finally:
                    service.link.host_action_current.reset(token)
                await host.native_request_ready.wait()

                async with bridge._lock:
                    dispatch = asyncio.create_task(host.service_guest_native_requests(game))
                    self.addAsyncCleanup(self.cancel_wait, dispatch)
                    await asyncio.wait_for(entered.wait(), .5)
                    if interruption == "retired":
                        connection.return_value = False
                    elif interruption == "external_guard":
                        host.native_checkpoint_unsafe = True
                await dispatch
                answer = await pending
                if interruption == "external_guard":
                    self.assertEqual(answer, {"ok": False, "error": "game_snapshot_unavailable"})
                    self.assertTrue(host.native_checkpoint_unsafe)
                    bridge._submit.assert_not_called()
                    continue
                if interruption == "retired":
                    self.assertEqual(answer, {"ok": False, "error": "guest_not_active"})
                    self.assertFalse(host.stopping or host.native_checkpoint_unsafe)
                    bridge._submit.assert_not_called()
                    retry = asyncio.create_task(host.enqueue_native_request("guest", request))
                    self.addAsyncCleanup(self.cancel_wait, retry)
                    await host.native_request_ready.wait()
                    await host.service_guest_native_requests(game)
                    answer = await retry
                self.assertEqual(answer, {"ok": True, critter.PROOF: proof})
                bridge._submit.assert_called_once()
                self.assertEqual([receipt["id"] for receipt in host.party["receipts"][character]], [operation])
                self.assertFalse(host.stopping or host.native_checkpoint_unsafe)

    async def test_report_separates_guest_pickup_reply_host_queue_and_settlement(self):
        loose = service.native_loose_pickup
        host = self.host_native_queue()
        clock_ms = 0
        queued = asyncio.Event()
        target = f"loose:{OBSERVATORY}.Observitory_P:PersistentLevel.Case_Test_C_1"

        async def request(payload, *, timeout):
            nonlocal clock_ms
            clock_ms = 10
            queued.set()
            reply = await host.enqueue_native_request("private-guest", payload)
            clock_ms = 120
            return reply

        async def claim(*args):
            nonlocal clock_ms
            clock_ms = 80
            return {"specimen": "private-item"}

        client = self.guest(request)
        client.transport.connected = True
        client.zone_epoch, client.expected_zone, client.host_session = "a" * 32, OBSERVATORY, "session"
        client.last_game = {"state": "connected", "map": OBSERVATORY}
        with (interaction_timing.capture() as timing,
              patch.object(interaction_timing, "perf_counter_ns", side_effect=lambda: clock_ms * 1_000_000),
              patch.object(interaction_timing, "time_ns", return_value=1_234_000_000),
              patch.object(loose, "claim", side_effect=claim)):
            action = asyncio.create_task(client.gameplay_action(loose.CLAIM, "b" * 32, target))
            self.addAsyncCleanup(self.cancel_wait, action)
            await asyncio.wait_for(queued.wait(), .5)
            clock_ms = 35
            await host.service_guest_native_requests(Mock())
            self.assertEqual(await action, {"specimen": "private-item"})
        self.assertIsNone(interaction_timing.active.get())
        measured = timing.result()
        for stage, elapsed, bucket in (("guest_round_trip", 120_000, 5), ("host_queue_wait", 25_000, 1),
                                       ("host_settlement", 45_000, 2)):
            row = measured[stage]["pickup"]
            self.assertEqual((row["accepted"], row["refused"], row["incomplete"]), (1, 0, 0))
            self.assertEqual((row["mean_us"], row["max_us"], row["max_ended_unix_ms"]), (elapsed, elapsed, 1234))
            self.assertEqual(sum(row["buckets"]), 1)
            self.assertEqual(row["buckets"][bucket], 1)
        self.assertNotIn("private", str(measured))
        self.assertNotIn(target, str(measured))

    async def test_timing_reports_busy_cancelled_and_refused_requests_separately(self):
        host = self.host_native_queue()
        host.native_requests = asyncio.Queue(maxsize=1)
        action = service.native_loose_pickup.CLAIM
        request = {"action": action, "target": "item", "operation_id": "claim"}
        with interaction_timing.capture() as timing:
            waiting = asyncio.create_task(host.enqueue_native_request("guest", request))
            self.addAsyncCleanup(self.cancel_wait, waiting)
            await host.native_request_ready.wait()
            self.assertEqual(await host.enqueue_native_request("other", request),
                             {"ok": False, "error": "native_actions_busy"})
            await self.cancel_wait(waiting)
            await host.service_guest_native_requests(Mock())
            refusal = asyncio.create_task(host.enqueue_native_request("guest", request))
            self.addAsyncCleanup(self.cancel_wait, refusal)
            await host.native_request_ready.wait()
            with patch.object(service.native_loose_pickup, "claim", side_effect=service.party.RuleError("already_claimed")):
                await host.service_guest_native_requests(Mock())
            self.assertEqual(await refusal, {"ok": False, "error": "already_claimed"})
        measured = timing.result()
        self.assertEqual(measured["host_queue_busy"], {"pickup": 1})
        self.assertEqual(measured["host_queue_wait"]["pickup"]["incomplete"], 1)
        self.assertEqual(measured["host_queue_wait"]["pickup"]["accepted"], 1)
        self.assertEqual(measured["host_settlement"]["pickup"]["refused"], 1)
        self.assertEqual(measured["host_settlement"]["pickup"]["accepted"], 0)
        self.assertFalse(timing.pending)

    async def test_host_reserves_two_requests_for_each_ready_guest(self):
        host = MultiHost.__new__(MultiHost)
        guests = [
            SimpleNamespace(guest_id=f"guest{number}", character_id=f"character-{number}", lease_id=f"lease-{number}",
                            role=f"guest{number}", ready=True, disconnected_at=None)
            for number in range(1, 5)
        ]
        host.last_game = {"map": OBSERVATORY, "state": "hosting"}
        host.zone_epoch = "visit"
        by_id = {guest.guest_id: guest for guest in guests}
        host.members = SimpleNamespace(members=guests, get=by_id.get)
        host.stopping = False
        host.native_requests = service.NativeRequestQueue(host.native_request_peers)
        host.native_request_ready = asyncio.Event()

        def start(guest, count):
            tasks = [asyncio.create_task(host.enqueue_native_request(guest, {
                "action": "native-pickup", "operation_id": f"{guest}-{index}",
            })) for index in range(count)]
            for task in tasks:
                self.addAsyncCleanup(self.cancel_wait, task)
            return tasks

        burst = start("guest1", 8)
        await asyncio.sleep(0)
        self.assertEqual(host.native_requests.qsize(), 2)
        self.assertEqual(await asyncio.gather(*burst[2:]), [
            {"ok": False, "error": "native_actions_busy"},
        ] * 6)
        for guest in guests[1:]:
            start(guest.guest_id, 2)
        await asyncio.sleep(0)
        self.assertEqual(host.native_requests.qsize(), 8)

        received = []
        while not host.native_requests.empty():
            entry = host.native_requests.get_nowait()
            received.append(entry.request["operation_id"])
            entry.response.set_result({"ok": True})
        self.assertEqual(received, [f"{guest.guest_id}-{index}" for guest in guests for index in range(2)])

        for guest in guests[1:]:
            guest.disconnected_at = 100.0
        guests[2].disconnected_at = None
        guests[2].ready = False
        start("guest1", 8)
        await asyncio.sleep(0)
        self.assertEqual(host.native_requests.qsize(), 8)

    async def test_cancelled_host_requests_free_slots_and_do_not_use_a_dispatch(self):
        host = self.host_native_queue()
        bridge = Mock()
        queued = [asyncio.get_running_loop().create_future() for _ in range(8)]
        request = {"action": service.native_loose_pickup.CLAIM, "target": "item", "operation_id": "claim"}
        for response in queued:
            self.stage_native_request(host, "departed", request, response)
        for response in queued:
            response.cancel()

        claim = AsyncMock(return_value={"claimed_by": "character-new"})
        response = asyncio.create_task(host.enqueue_native_request("new", request))
        self.addAsyncCleanup(self.cancel_wait, response)
        await asyncio.sleep(0)
        self.assertEqual(host.native_requests.qsize(), 1)
        with patch.object(service.native_loose_pickup, "claim", claim):
            await host.service_guest_native_requests(bridge)
        self.assertEqual(await response, {"ok": True, "claimed_by": "character-new"})
        self.assertFalse(host.native_request_ready.is_set())

        pending = asyncio.create_task(host.enqueue_native_request("departed", request))
        self.addAsyncCleanup(self.cancel_wait, pending)
        await asyncio.sleep(0)
        await self.cancel_wait(pending)
        self.assertTrue(host.native_request_ready.is_set())
        await host.service_guest_native_batch(bridge)
        self.assertFalse(host.native_request_ready.is_set())
        self.assertTrue(host.native_requests.empty())

    async def test_host_batches_ready_guests_in_fifo_without_overlapping_claims(self):
        host = self.host_native_queue()
        bridge = Mock()
        order = []

        async def claim(owner, game, character, target, operation):
            self.assertIs(owner, host)
            self.assertIs(game, bridge)
            self.assertEqual(target, "same-world-item")
            self.assertEqual(operation, character.removeprefix("character-"))
            order.append(f"begin-{operation}")
            await asyncio.sleep(0)
            order.append(f"finish-{operation}")
            if len(order) != 2:
                raise service.party.RuleError("already_claimed")
            return {"claimed_by": character}

        def enqueue(guest):
            return asyncio.create_task(host.enqueue_native_request(guest, {
                "action": service.native_loose_pickup.CLAIM, "target": "same-world-item", "operation_id": guest,
            }))

        with patch.object(service.native_loose_pickup, "claim", side_effect=claim), patch.object(
                service, "time", SimpleNamespace(monotonic=lambda: 100.0)), patch.object(service, "_TIMED_INTERACTIONS", frozenset()):
            tasks = [enqueue(str(index)) for index in range(4)]
            for task in tasks:
                self.addAsyncCleanup(self.cancel_wait, task)
            await asyncio.sleep(0)
            await host.service_guest_native_batch(bridge)
            self.assertEqual(order, ["begin-0", "finish-0", "begin-1", "finish-1", "begin-2", "finish-2"])
            self.assertTrue(host.native_request_ready.is_set())
            self.assertEqual(host.native_requests.qsize(), 1)
            await host.service_guest_native_batch(bridge)
            self.assertFalse(host.native_request_ready.is_set())
            self.assertEqual(order[-2:], ["begin-3", "finish-3"])
            self.assertEqual(await asyncio.gather(*tasks), [
                {"ok": True, "claimed_by": "character-0"}, *([{"ok": False, "error": "already_claimed"}] * 3),
            ])

    async def test_host_contains_pre_dispatch_fault_and_services_the_next_guest(self):
        host = self.host_native_queue()
        bridge = Mock()
        operation = "a" * 32
        request = {"action": service.native_loose_pickup.CLAIM, "target": "item", "operation_id": operation}
        failed = asyncio.get_running_loop().create_future()
        following = asyncio.get_running_loop().create_future()
        self.stage_native_request(host, "first", request, failed)
        self.stage_native_request(host, "second", request, following)
        claim = AsyncMock(side_effect=[AttributeError("private handler state"), {"claimed_by": "character-second"}])
        with patch.object(service.native_loose_pickup, "claim", claim), patch.object(
                service, "time", SimpleNamespace(monotonic=lambda: 100.0)):
            await host.service_guest_native_batch(bridge)
        self.assertEqual(failed.result(), {"ok": False, "error": "native_request_failed"})
        self.assertEqual(following.result(), {"ok": True, "claimed_by": "character-second"})
        self.assertFalse(host.stopping or host.native_checkpoint_unsafe)
        self.assertIsNone(guest_request_scope.active.get())
        host.control.event.assert_any_call(
            "host_guest_request_fault", action=request["action"], operation_id=operation, stage="dispatch",
            effect=None, contained=True, error_type="AttributeError", source=ANY, function=ANY, line=ANY,
        )

    async def test_host_fences_unexpected_fault_after_publishing_game_command(self):
        host = self.host_native_queue()
        operation = "a" * 32
        request = {"action": service.native_loose_pickup.CLAIM, "target": "item", "operation_id": operation}
        failed = asyncio.get_running_loop().create_future()
        following = asyncio.get_running_loop().create_future()
        self.stage_native_request(host, "first", request, failed)
        self.stage_native_request(host, "second", request, following)
        with TemporaryDirectory() as directory:
            command = Path(directory) / "command.tsv"
            bridge = runtime.Bridge(Path(directory), Mock())
            bridge.wait_for = AsyncMock(side_effect=AttributeError("failed readback"))

            async def claim(_host, game, *_args):
                return await game.command("stock-claim-test")

            with patch.object(service.native_loose_pickup, "claim", side_effect=claim):
                with self.assertRaisesRegex(AttributeError, "failed readback"):
                    await host.service_guest_native_batch(bridge)
            self.assertIn("stock-claim-test", command.read_text(encoding="utf-8"))
        self.assertEqual(failed.result(), {"ok": False, "error": "native_checkpoint_unsafe"})
        self.assertTrue(host.native_checkpoint_unsafe)
        self.assertFalse(following.done())
        self.assertEqual(host.native_requests.qsize(), 1)
        self.assertIsNone(guest_request_scope.active.get())
        host.control.event.assert_any_call(
            "host_guest_request_fault", action=request["action"], operation_id=operation, stage="dispatch",
            effect="file_publication", contained=False, error_type="AttributeError", source=ANY, function=ANY, line=ANY,
        )

    async def test_host_keeps_committed_receipt_after_optional_pickup_cue_fault(self):
        host = self.host_native_queue()
        host.pickup_audio.frame.side_effect = KeyError("missing optional cue")
        operation = "a" * 32
        request = {"action": service.native_loose_pickup.CLAIM, "target": "item", "operation_id": operation}
        future = asyncio.get_running_loop().create_future()
        self.stage_native_request(host, "guest", request, future)
        receipt = {"claimed_by": "character-guest"}
        with patch.object(service.native_loose_pickup, "claim", AsyncMock(return_value=receipt)):
            await host.service_guest_native_requests(Mock())
        self.assertEqual(future.result(), {"ok": True, **receipt})
        self.assertFalse(host.stopping or host.native_checkpoint_unsafe)
        host.control.event.assert_any_call(
            "host_guest_request_fault", action=request["action"], operation_id=operation, stage="reply_metadata",
            effect=None, contained=True, error_type="KeyError", source=ANY, function=ANY, line=ANY,
        )

    async def test_host_batch_yields_after_slow_action_or_scope_change(self):
        for boundary in ("time", "visit", "unsafe", "wipe"):
            with self.subTest(boundary=boundary):
                clock = Mock(return_value=100)
                host = service.Host.__new__(service.Host)
                host.native_requests = Mock()
                host.native_requests.empty.return_value = False
                host.last_game = {"map": OBSERVATORY, "state": "hosting"}
                host.zone_epoch = "visit"
                host.party = {"wipe": None}
                host.stopping = host.native_checkpoint_unsafe = host.transitioning = False

                async def dispatch(_bridge):
                    if boundary == "time":
                        clock.return_value = 100.030
                    elif boundary == "visit":
                        host.zone_epoch = "new-visit"
                    elif boundary == "unsafe":
                        host.native_checkpoint_unsafe = True
                    else:
                        host.party["wipe"] = {"id": "active-wipe"}

                bridge = Mock()
                host.service_guest_native_requests = AsyncMock(side_effect=dispatch)
                with patch.object(service, "time", SimpleNamespace(monotonic=clock)):
                    await host.service_guest_native_batch(bridge)
                host.service_guest_native_requests.assert_awaited_once_with(bridge)

    async def test_guest_idle_wait_wakes_for_supported_gameplay_events(self):
        streams = (
            ("native-guest-primary-events", "primary_input_offset"),
            ("native-guest-held-fire-events", "held_fire_offset"),
            ("native-inventory-view-events", "inventory_view_offset"),
            ("native-shop-view-events", "shop_view_offset"),
            ("native-wire-board-events", "wire_board_offset"),
            ("native-dialogue-events", "dialogue_offset"),
            ("native-mosby-station-events", "mosby_station_offset"),
        )
        for filename, offset in streams:
            with self.subTest(filename=filename), TemporaryDirectory() as temporary:
                bridge = runtime.Bridge(Path(temporary), Mock())
                path = bridge.directory / filename
                path.write_bytes(b"consumed\n")
                setattr(bridge, offset, path.stat().st_size)
                waiting = asyncio.create_task(bridge.wait_for_interaction(5, guest=True))
                self.addAsyncCleanup(self.cancel_wait, waiting)
                await asyncio.sleep(.05)
                self.assertFalse(waiting.done())
                with path.open("ab") as stream:
                    stream.write(b"new press\n")
                await asyncio.wait_for(waiting, .20)

    async def test_bridge_does_not_spin_when_a_record_has_not_been_consumed(self):
        with TemporaryDirectory() as temporary:
            bridge = runtime.Bridge(Path(temporary), Mock())
            path = bridge.directory / "input.tsv"
            path.write_bytes(b"interact\t12")
            await asyncio.wait_for(bridge.wait_for_interaction(5), .2)
            self.assertEqual(bridge.interactions(), [])
            wait = asyncio.create_task(bridge.wait_for_interaction(5))
            self.addAsyncCleanup(self.cancel_wait, wait)
            await asyncio.sleep(.06)
            self.assertFalse(wait.done())
            with path.open("ab") as stream:
                stream.write(b"\n")
            await asyncio.wait_for(wait, .2)
            self.assertEqual(len(bridge.interactions()), 1)

    async def test_bridge_wakes_when_game_publishes_status_backed_interactions(self):
        with TemporaryDirectory() as temporary:
            bridge = runtime.Bridge(Path(temporary), Mock())
            path = bridge.directory / "status.tsv"
            frame = "schema\t1\nseq\t{}\nsession\tclient\tconnected\tObservatory\t1\t0\n"
            path.write_text(frame.format(1), encoding="utf-8")
            self.assertEqual(bridge.snapshot()["sequence"], 1)
            wait = asyncio.create_task(bridge.wait_for_interaction(5, guest=True))
            self.addAsyncCleanup(self.cancel_wait, wait)
            await asyncio.sleep(.06)
            self.assertFalse(wait.done())
            temp = path.with_suffix(".tmp")
            temp.write_text(frame.format(2), encoding="utf-8")
            temp.replace(path)
            await asyncio.wait_for(wait, .2)
            self.assertEqual(bridge.snapshot()["sequence"], 2)

    async def cancel_wait(self, task):
        task.cancel()
        await asyncio.gather(task, return_exceptions=True)

    async def test_world_change_requests_one_early_snapshot_with_current_delta_base(self):
        epoch = "a" * 32
        transport = Mock(spec=service.link.ClientLink)
        transport.address = ("127.0.0.1", 7777)
        transport.session_end = None
        release = asyncio.Event()

        async def snapshot(payload, *, timeout):
            await release.wait()
            return {"ok": True, "gameplay": {"players": {}}, "zone_epoch": epoch, "zone": OBSERVATORY}

        transport.request = AsyncMock(side_effect=snapshot)
        transport.gameplay_changed.side_effect = lambda visit: visit == epoch
        transport.consume_gameplay_change.side_effect = lambda: setattr(transport.gameplay_changed, "side_effect", lambda _: False)
        temporary = TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        bridge = runtime.Bridge(Path(temporary.name), Mock())
        client = service.Client(Mock(), transport, {"character_id": "guest"}, bridge)
        self.addAsyncCleanup(client.cancel_gameplay_snapshot)
        client.zone_epoch, client.expected_zone = epoch, OBSERVATORY
        client.last_game = {"state": "connected", "map": OBSERVATORY}
        client.gameplay_snapshots.base = "b" * 32
        client.last_snapshot_started, client.next_snapshot = 100.0, 100.5
        clock = Mock(return_value=100.04)

        with (patch.object(service, "time", SimpleNamespace(monotonic=clock)),
              interaction_timing.capture() as timing):
            await client.refresh_gameplay(project=False, wait=False)
            self.assertIsNone(client.snapshot_request)
            client.wake_for_gameplay_change()
            self.assertFalse(bridge._guest_update_wakeup.is_set())
            clock.return_value = 100.15
            client.zone_epoch = "c" * 32
            client.wake_for_gameplay_change()
            self.assertFalse(bridge._guest_update_wakeup.is_set())
            client.zone_epoch = epoch
            self.assertTrue(client.gameplay_change_ready())
            waiter = asyncio.create_task(bridge.wait_for_interaction(5, guest=True))
            await asyncio.sleep(0)
            client.wake_for_gameplay_change()
            await asyncio.wait_for(waiter, .2)
            await client.refresh_gameplay(project=False, wait=False)
            await client.refresh_gameplay(project=False, wait=False)
            await asyncio.sleep(0)
            transport.request.assert_awaited_once_with({"action": "snapshot", gameplay_snapshot.BASE: "b" * 32}, timeout=2)
            transport.consume_gameplay_change.assert_called_once_with()
            waiter = asyncio.create_task(bridge.wait_for_interaction(5, guest=True))
            await asyncio.sleep(0)
            release.set()
            await asyncio.wait_for(waiter, .2)
            await client.refresh_gameplay(project=False)
            self.assertFalse(client.gameplay_change_ready())
            self.assertEqual(client.next_snapshot, 100.65)
            self.assertEqual(timing.take_snapshot_window(), {"host_hint": 1})

            clock.return_value = 100.20
            client.last_game["player_local_sprint"] = True
            await client.refresh_gameplay(project=False)
            self.assertEqual(timing.take_snapshot_window(), {"local_update": 1})
            clock.return_value = 100.71
            await client.refresh_gameplay(project=False)
            self.assertEqual(timing.take_snapshot_window(), {"periodic": 1})

    async def test_world_change_wakes_at_the_snapshot_deadline_without_starting_a_request(self):
        request = AsyncMock()
        client = self.guest(request)
        transport = client.transport = Mock(spec=service.link.ClientLink)
        transport.request = request
        epoch = "a" * 32
        transport.gameplay_changed.side_effect = lambda visit: visit == epoch
        client.zone_epoch, client.expected_zone = epoch, OBSERVATORY
        client.last_game = {"state": "connected", "map": OBSERVATORY}
        client.last_snapshot_started = 100.0
        clock = Mock(return_value=100.030)
        timer = Mock()
        loop = asyncio.get_running_loop()

        with (patch.object(service, "time", SimpleNamespace(monotonic=clock)),
              patch.object(loop, "call_later", return_value=timer) as later):
            pending = client.snapshot_request = loop.create_future()
            client.wake_for_gameplay_change()
            client.wake_for_gameplay_change()
            later.assert_called_once()
            delay, wake = later.call_args.args
            self.assertAlmostEqual(delay, .020)
            self.assertFalse(client.gameplay_change_ready())
            client.bridge.wake_guest_update.assert_not_called()

            pending.set_result(({}, 100.040))
            client.snapshot_request = None
            clock.return_value = 100.050
            wake()
            client.bridge.wake_guest_update.assert_called_once_with()
            self.assertTrue(client.gameplay_change_ready())
            request.assert_not_called()

            # A queued wake rechecks the visit at the deadline.
            client.last_snapshot_started = 200.0
            clock.return_value = 200.030
            client.wake_for_gameplay_change()
            client.zone_epoch = "b" * 32
            clock.return_value = 200.050
            later.call_args.args[1]()
            client.bridge.wake_guest_update.assert_called_once_with()
            self.assertFalse(client.gameplay_change_ready())

            # Bridge teardown and disconnect use the snapshot cancellation path.
            client.zone_epoch = epoch
            client.last_snapshot_started = 300.0
            clock.return_value = 300.030
            client.wake_for_gameplay_change()
            await client.cancel_gameplay_snapshot()
            timer.cancel.assert_called_once_with()

    def test_host_coalesces_interaction_and_loot_motion_changes_in_their_visit(self):
        host = service.Host.__new__(service.Host)
        host.stopping = host.transitioning = host.native_checkpoint_unsafe = False
        host.gameplay_change_scope = host.gameplay_change_state = None
        host.gameplay_change_avatar_rows = {}
        host.game_link_connected = Mock(return_value=True)
        host.zone_epoch = "a" * 32
        host.stock_doors = native_stock_door.Interactions()
        host.world_loot = service.native_world_loot.Projection()
        host.guest_wallet_receipts = {}
        host.guest_pickup_revisions = {}
        doors = native_stock_door.KEY
        switches = service.native_stock_switch.KEY
        host.last_game = {"state": "hosting", "map": OBSERVATORY, "sequence": 4,
                          doors: {"door": {"open": False, "locked": False, "broken": False}},
                          switches: {"switch": {"powered": False, "lights": {}}}}
        host.party = {}
        transport = Mock(spec=service.link.HostLink)
        host.publish_gameplay_change(transport)
        transport.send_gameplay_change.assert_not_called()
        host.stock_doors.confirmed_scope = OBSERVATORY, host.zone_epoch
        host.stock_doors.confirmed["door"] = 5, host.last_game[doors]["door"] | {"open": True}
        host.last_game = {**host.last_game, switches: {"switch": {"powered": True, "lights": {}}}}
        host.party[native_loot.STATE_KEY] = {"crate": {"id": "roll"}}
        host.publish_gameplay_change(transport)
        transport.send_gameplay_change.assert_called_once_with("a" * 32)
        host.publish_gameplay_change(transport)
        host.world_loot.note_player_drop((OBSERVATORY, host.zone_epoch, "host pawn"), "d" * 32)
        host.publish_gameplay_change(transport)
        self.assertEqual(transport.send_gameplay_change.call_count, 2)
        host.publish_gameplay_change(transport)
        # Trader stock can change without moving the shared wallet.
        host.last_game = {**host.last_game, service.native_finite_shop.STOCK_REVISION: {"counter": 5}}
        host.publish_gameplay_change(transport)
        self.assertEqual(transport.send_gameplay_change.call_count, 3)
        host.publish_gameplay_change(transport)
        host.zone_epoch = "b" * 32
        host.publish_gameplay_change(transport)
        self.assertEqual(transport.send_gameplay_change.call_count, 3)

    def test_host_targets_private_receipt_wakeups_and_broadcasts_shared_changes(self):
        host = service.Host.__new__(service.Host)
        host.stopping = host.transitioning = host.native_checkpoint_unsafe = False
        host.gameplay_change_scope = host.gameplay_change_state = None
        host.gameplay_change_avatar_rows = {}
        host.game_link_connected = Mock(return_value=True)
        identities = {"peer1": ("guest", "first"), "peer2": ("guest2", "second"),
                      "peer3": ("guest3", "third")}
        host.authenticated_guest = identities.get
        host.zone_epoch = "a" * 32
        host.stock_doors = native_stock_door.Interactions()
        host.world_loot = service.native_world_loot.Projection()
        host.guest_wallet_receipts = {"third": ["c" * 32, 3, 0]}
        host.guest_pickup_revisions = {}
        host.party = {}
        host.last_game = {"state": "hosting", "map": OBSERVATORY, "native_wallet": 50}
        transport = Mock(spec=service.link.HostLink)

        host.publish_gameplay_change(transport)
        transport.send_gameplay_change.assert_not_called()
        host.guest_pickup_revisions["first"] = 1
        host.guest_wallet_receipts["second"] = ["d" * 32, 1, 0]
        host.publish_gameplay_change(transport)
        transport.send_gameplay_change.assert_called_once()
        self.assertEqual(transport.send_gameplay_change.call_args.args, (host.zone_epoch,))
        allowed = transport.send_gameplay_change.call_args.kwargs["allowed"]
        self.assertEqual({peer for peer in (*identities, "unknown") if allowed(peer)}, {"peer1", "peer2"})

        transport.reset_mock()
        host.publish_gameplay_change(transport)
        transport.send_gameplay_change.assert_not_called()
        host.guest_pickup_revisions["first"] = 2
        host.last_game = {**host.last_game, "native_wallet": 55}
        host.publish_gameplay_change(transport)
        transport.send_gameplay_change.assert_called_once_with(host.zone_epoch)

        transport.reset_mock()
        host.publish_gameplay_change(transport)
        transport.send_gameplay_change.assert_not_called()
        host.guest_pickup_revisions["first"] = 3
        host.zone_epoch = "b" * 32
        host.publish_gameplay_change(transport)
        transport.send_gameplay_change.assert_not_called()

    def test_host_notifies_for_world_roster_edges_without_polling_unchanged_state(self):
        host = service.Host.__new__(service.Host)
        host.stopping = host.transitioning = host.native_checkpoint_unsafe = False
        host.gameplay_change_scope = host.gameplay_change_state = None
        host.gameplay_change_avatar_rows = {}
        host.game_link_connected = Mock(return_value=True)
        host.zone_epoch = "a" * 32
        host.stock_doors = native_stock_door.Interactions()
        host.world_loot = service.native_world_loot.Projection()
        host.guest_wallet_receipts = {}
        host.guest_pickup_revisions = {}
        host.party = {}
        stock = {"state": "hosting", "map": OBSERVATORY}
        breakables, acid = service.native_destructibles.KEY, service.native_anomaly_effects.ACID_POOLS
        transport = Mock(spec=service.link.HostLink)

        def observe(notices, **rosters):
            host.last_game = {**stock, **rosters}
            host.publish_gameplay_change(transport)
            self.assertEqual(transport.send_gameplay_change.call_count, notices)

        observe(0, **{breakables: ["LandMine_C_1"], acid: []})
        observe(0, **{breakables: ["LandMine_C_1"], acid: []})
        observe(0)
        observe(1, **{breakables: [], acid: []})
        observe(1)
        observe(2, **{acid: ["AcidPool_C_1:a"]})
        observe(2, **{acid: ["AcidPool_C_1:a"]})
        observe(3, **{acid: []})
        host.zone_epoch = "b" * 32
        observe(3, **{breakables: ["LandMine_C_2"], acid: []})
        observe(4, **{breakables: [], acid: []})
        self.assertEqual(transport.send_gameplay_change.call_args.args, (host.zone_epoch,))
        mobile = service.native_anomaly_effects.MOBILE_CANISTERS
        barrel = "/Game/Maps/Depot-Room.Depot_Room:PersistentLevel.Prop_FuelDrum_C_1"
        observe(5, **{mobile: [barrel + ":1"]})
        observe(5, **{mobile: [barrel + ":1"]})
        observe(5)
        observe(6, **{mobile: [barrel + ":2"]})
        observe(6, **{mobile: [barrel + ":2"]})

    def test_host_notifies_only_observers_of_new_stock_cues(self):
        store = Mock(status=Mock(return_value={"world": {}}), character_names=Mock(return_value={}))
        host = service.Host(store, Mock(generation="a" * 32), "build", None, "127.0.0.1", 0, False, None,
                            native_backend="cpp", native_events=False, native_guest=True, native_zones=True)
        identities = {"source": ("guest", "first"), "nearby": ("guest2", "second"),
                      "third": ("guest3", "third")}
        host.authenticated_guest = identities.get
        host.native_recipients = lambda: {"first": {"pawn": "Player_FP_C actor"}, "second": {"pawn": "Player_FP_C listener"}}
        host.game_link_connected = Mock(return_value=True)
        stock = {"state": "hosting", "map": OBSERVATORY}
        transport = Mock(spec=service.link.HostLink)
        cues = service.native_anomaly_effects.KEY
        origins = service.native_anomaly_effects.CUE_ORIGINS
        blast = [31, "projectilefrag", [1, 2, 3], 1, 1]

        def observe(**sample):
            host.last_game = stock | sample
            host.publish_gameplay_change(transport)

        observe()
        observe(**{cues: [blast], origins: {31: "Player_FP_C actor"}})
        transport.send_gameplay_change.assert_called_once()
        args = transport.send_gameplay_change.call_args
        self.assertEqual(args.args, (host.zone_epoch,))
        self.assertEqual({peer for peer in (*identities, "unknown") if args.kwargs["allowed"](peer)}, {"nearby", "third"})

        transport.reset_mock()
        observe()
        observe(**{cues: [blast], origins: {31: "Player_FP_C actor"}})
        transport.send_gameplay_change.assert_not_called()
        observe(**{cues: [[32, "bottle", [1, 2, 3], 1, 1]], "native_wallet": 25})
        transport.send_gameplay_change.assert_called_once_with(host.zone_epoch)
        transport.reset_mock()
        observe(native_wallet=25)
        transport.send_gameplay_change.assert_not_called()
        host.zone_epoch = "b" * 32
        observe(native_wallet=25)
        observe(**{cues: [blast], "native_wallet": 25})
        transport.send_gameplay_change.assert_called_once_with(host.zone_epoch)

    def test_host_notifies_for_loose_pickups_and_quest_visibility_edges(self):
        host = service.Host.__new__(service.Host)
        host.stopping = host.transitioning = host.native_checkpoint_unsafe = False
        host.gameplay_change_scope = host.gameplay_change_state = None
        host.gameplay_change_avatar_rows = {}
        host.game_link_connected = Mock(return_value=True)
        host.zone_epoch = "a" * 32
        host.stock_doors = native_stock_door.Interactions()
        host.world_loot = service.native_world_loot.Projection()
        host.guest_wallet_receipts = {}
        host.guest_pickup_revisions = {}
        host.party = {}
        loose = service.native_loose_pickup
        stock = {"state": "hosting", "map": OBSERVATORY}
        host.last_game = {**stock, loose.QUEST_SOURCES: {}}
        transport = Mock(spec=service.link.HostLink)

        host.publish_gameplay_change(transport)
        transport.send_gameplay_change.assert_not_called()
        host.party[loose.STATE] = {"bandage": {"mode": 1}}
        host.publish_gameplay_change(transport)
        transport.send_gameplay_change.assert_called_once_with(host.zone_epoch)
        transport.reset_mock()

        host.last_game = {**stock, loose.QUEST_SOURCES: {"case": {"transform": [10, 10, 10]}}}
        host.publish_gameplay_change(transport)
        transport.send_gameplay_change.assert_called_once_with(host.zone_epoch)
        transport.reset_mock()

        host.last_game = {**stock, loose.QUEST_SOURCES: {"case": {"transform": [20, 20, 20]}}}
        host.publish_gameplay_change(transport)
        host.last_game = stock
        host.publish_gameplay_change(transport)
        transport.send_gameplay_change.assert_not_called()

        host.last_game = {**stock, loose.QUEST_SOURCES: {}}
        host.publish_gameplay_change(transport)
        transport.send_gameplay_change.assert_called_once_with(host.zone_epoch)
        transport.reset_mock()
        host.last_game = {**stock, loose.RESPAWN_HIDDEN: ["earlier stock bandage"]}
        host.publish_gameplay_change(transport)
        transport.send_gameplay_change.assert_called_once_with(host.zone_epoch)

        transport.reset_mock()
        drop = "d" * 32
        key = service.native_guest_drop_record.STATE
        host.party[key] = {drop: {"map": "other area", "claim_id": None}}
        host.publish_gameplay_change(transport)
        transport.send_gameplay_change.assert_not_called()
        host.party[key][drop]["map"] = OBSERVATORY
        host.publish_gameplay_change(transport)
        transport.send_gameplay_change.assert_called_once_with(host.zone_epoch)
        transport.reset_mock()
        host.party[key][drop]["location"] = [20, 30, 10]
        host.publish_gameplay_change(transport)
        transport.send_gameplay_change.assert_not_called()
        host.party[key][drop]["claim_id"] = "a" * 32
        host.publish_gameplay_change(transport)
        transport.send_gameplay_change.assert_called_once_with(host.zone_epoch)

import asyncio
from functools import partial
from pathlib import Path
from tempfile import TemporaryDirectory
import threading
import time
from types import SimpleNamespace
import unittest
from unittest.mock import AsyncMock, Mock, patch

from tools.silverfish import link
from tools.silverfish.campaign import CampaignStore
from tools.silverfish.join_admission import CHECKPOINT_PENDING, ENROLLMENT_PENDING, ENROLLMENT_WAIT, JoinRefused
from tools.silverfish.local_bridge import LocalCommandNotSubmitted, LocalCommandReplyUnavailable
from tools.silverfish.multi_host import MultiHost
from tools.silverfish.runtime import MAP
from tools.silverfish.service import NATIVE_RUNTIME_RETIRING, PROTOCOL, Client, Host, open_admission
from tools.silverfish.travel import CROSSROADS
from test_party_members import connection, snapshot


class AdmissionTests(unittest.IsolatedAsyncioTestCase):
    invite = {"host": "127.0.0.1", "port": 7777, "certificate": "unused test certificate"}

    async def test_catalog_handoff_retries_an_in_flight_release(self):
        transport = Mock()
        transport.connect = AsyncMock(side_effect=[
            {"accepted": False, "reason": "guest_already_connected"}, {"accepted": True},
        ])
        result = await open_admission(transport, self.invite, {}, timeout=1)
        self.assertTrue(result["accepted"])
        self.assertEqual(transport.connect.await_count, 2)

    async def test_initial_join_waits_for_travel_and_publishes_wait_reason(self):
        transport = Mock()
        transport.connect = AsyncMock(side_effect=[
            {"accepted": False, "reason": "travel_in_progress"}, {"accepted": True},
        ])
        waiting = Mock()
        result = await open_admission(transport, self.invite, {}, timeout=1, queue=True, on_wait=waiting)
        self.assertTrue(result["accepted"])
        waiting.assert_called_once_with("travel_in_progress")

    async def test_admission_keeps_waiting_as_travel_advances_to_save_and_enrollment(self):
        travel = {"accepted": False, "reason": "travel_in_progress"}
        saving = {"accepted": False, "reason": CHECKPOINT_PENDING}
        enrolling = {"accepted": False, "reason": ENROLLMENT_PENDING}
        accepted = {"accepted": True}
        transport = Mock(connect=AsyncMock(side_effect=[travel, saving, saving, enrolling, accepted]))
        clock = SimpleNamespace(monotonic=Mock(side_effect=[0, 24, 25, 45, 49]))
        scheduler = SimpleNamespace(sleep=AsyncMock())
        with (patch("tools.silverfish.service.time", clock),
              patch("tools.silverfish.service.asyncio", scheduler)):
            result = await open_admission(transport, self.invite, {}, timeout=1, queue=True)
        self.assertIs(result, accepted)
        self.assertEqual(transport.connect.await_count, 5)

    async def test_link_rejoin_waits_for_destination_checkpoint_without_holding_admission(self):
        directory = Path(self.enterContext(TemporaryDirectory()))
        store = self.enterContext(CampaignStore(directory))
        identity = link.make_server_identity()
        host = Host(store, Mock(generation="a" * 32), "build", identity, "127.0.0.1", 0, False, None,
                    native_backend=None, native_events=False, native_guest=False)
        host.last_game = {"state": "hosting", "map": MAP}
        disconnected = asyncio.Event()

        def depart(guest_id):
            host.disconnected(guest_id)
            disconnected.set()

        server = await link.start_host("127.0.0.1", 0, "127.0.0.1", 32123, identity,
                                       partial(host.admit_link, direct_enrollment=None), depart)
        self.addAsyncCleanup(server.close)
        guest = await link.start_client()
        self.addAsyncCleanup(guest.close)
        catalogue = await link.start_client(catalog_only=True)
        self.addAsyncCleanup(catalogue.close)
        request = dict(store.issue_invitation("Guest", "Scout"), game_build="build", protocol_version=PROTOCOL,
                       runtime_id=guest.runtime_id)
        invite = dict(self.invite, port=server.address[1], certificate=identity.certificate_pem)
        first = await open_admission(guest, invite, request, timeout=2)
        self.assertTrue(first["accepted"], first)
        lease = host.guest["lease_id"]
        await guest.disconnect()
        await asyncio.wait_for(disconnected.wait(), 2)

        host.transitioning = True
        host.last_game["state"] = "loading"
        revision = store.revision
        travel_wait, checkpoint_wait, writer_started = asyncio.Event(), asyncio.Event(), asyncio.Event()
        writer_release = threading.Event()
        loop = asyncio.get_running_loop()
        original = store._checkpoint_candidate

        def blocked_candidate(*args, **kwargs):
            # Hold the writer's real campaign lock while the relay responds.
            loop.call_soon_threadsafe(writer_started.set)
            if not writer_release.wait(12):
                raise TimeoutError("Fixture did not release the campaign writer")
            return original(*args, **kwargs)

        def waiting(reason):
            waits = {"travel_in_progress": travel_wait, CHECKPOINT_PENDING: checkpoint_wait}
            waits[reason].set()

        with patch.object(store, "_checkpoint_candidate", blocked_candidate):
            checkpoint = asyncio.create_task(store.checkpoint_async({}, {}))
            rejoin = asyncio.create_task(open_admission(guest, invite, request, timeout=2, queue=True, on_wait=waiting))
            try:
                await asyncio.wait_for(writer_started.wait(), 2)
                await asyncio.wait_for(travel_wait.wait(), 2)
                self.assertFalse(guest.game_access)
                host.last_game = {"state": "hosting", "map": CROSSROADS}
                host.zone_epoch = "c" * 32
                host.transitioning = False
                await asyncio.wait_for(checkpoint_wait.wait(), 2)
                self.assertFalse(guest.game_access)
                self.assertFalse(server.connected(request["guest_id"]))
                self.assertEqual(host.guest["lease_id"], lease)
                browse = {key: request[key] for key in ("guest_id", "credential", "game_build", "protocol_version")}
                refused = await catalogue.connect(invite["host"], invite["port"], invite["certificate"],
                                                   dict(browse, catalog=True), timeout=2)
                self.assertEqual(refused, {"accepted": False, "reason": CHECKPOINT_PENDING})
            finally:
                writer_release.set()
                committed, result = await asyncio.gather(checkpoint, rejoin)
        self.assertEqual(committed, revision + 1)
        self.assertTrue(result["resumed"])
        self.assertEqual((result["character_id"], result["zone"], result["zone_epoch"]),
                         (request["character_id"], CROSSROADS, host.zone_epoch))
        self.assertTrue(guest.game_access)
        self.assertEqual(host.guest["lease_id"], lease)

    async def test_credentials_or_character_refusal_is_not_retried(self):
        transport = Mock()
        transport.connect = AsyncMock(return_value={"accepted": False, "reason": "guest_or_character_unavailable"})
        result = await open_admission(transport, self.invite, {}, timeout=1, queue=True)
        self.assertFalse(result["accepted"])
        self.assertEqual(transport.connect.await_count, 1)

    async def test_initial_join_waits_for_native_runtime_retirement(self):
        transport = Mock()
        transport.connect = AsyncMock(side_effect=[
            {"accepted": False, "reason": NATIVE_RUNTIME_RETIRING}, {"accepted": True},
        ])
        waiting = Mock()
        result = await open_admission(transport, self.invite, {}, timeout=1, queue=True, on_wait=waiting)
        self.assertTrue(result["accepted"])
        self.assertEqual(transport.connect.await_count, 2)
        waiting.assert_called_once_with(NATIVE_RUNTIME_RETIRING)

    async def test_initial_join_uses_a_bounded_enrollment_wait_after_the_generic_roster_window(self):
        refusal = {"accepted": False, "reason": ENROLLMENT_PENDING}
        transport = Mock(connect=AsyncMock(return_value=refusal))
        waiting = Mock()
        clock = SimpleNamespace(monotonic=Mock(side_effect=[0, 6, ENROLLMENT_WAIT]))
        scheduler = SimpleNamespace(sleep=AsyncMock())
        with (patch("tools.silverfish.service.time", clock),
              patch("tools.silverfish.service.asyncio", scheduler)):
            result = await open_admission(transport, self.invite, {}, timeout=1, queue=True, on_wait=waiting)
        self.assertIs(result, refusal)
        self.assertEqual(transport.connect.await_count, 2)
        waiting.assert_called_once_with(ENROLLMENT_PENDING)
        scheduler.sleep.assert_awaited_once()

    async def test_disconnected_guest_retention_timeout_is_logged_once_and_keeps_host_running(self):
        control = Mock()
        store = Mock(status=Mock(return_value={"world": {}}))
        host = Host(store, control, "build", None, "127.0.0.1", 0, False, None,
                    native_backend=None, native_events=False, native_guest=True)
        host.last_game = {"state": "hosting", "map": MAP, "native_guest_save_retention": True}
        bridge = Mock(command=AsyncMock(side_effect=TimeoutError("guest pawn already retired")))

        await host.retain_disconnected_guest(bridge, "guest", "scout", "old pawn")
        await host.retain_disconnected_guest(bridge, "guest", "scout", "old pawn")

        bridge.command.assert_awaited_once_with("native-guest-save-retain", "old pawn", "scout", timeout=1)
        control.event.assert_called_once_with("guest_disconnect_retention_unavailable", character_id="scout",
                                              reason="guest pawn already retired")
        self.assertFalse(host.stopping)
        self.assertFalse(host.native_checkpoint_unsafe)

    async def test_disconnected_guest_retention_retries_only_on_a_new_exact_stock_frame(self):
        for interrupted in (TimeoutError("lost retain reply"),
                            LocalCommandReplyUnavailable("unreadable retain reply"),
                            LocalCommandNotSubmitted("retention was not claimed")):
            with self.subTest(failure=type(interrupted).__name__):
                control = Mock()
                store = Mock(status=Mock(return_value={"world": {}}))
                host = Host(store, control, "build", None, "127.0.0.1", 0, False, None,
                            native_backend=None, native_events=False, native_guest=True)
                old = connection(1)
                assert old is not None
                pawn = old["pawn"]

                def frame(sequence, *, bound=True):
                    observed = snapshot(sequence, old, map_name=MAP)
                    observed["native_guest_save_retention"] = True
                    if bound:
                        observed["native_guest_save_members"] = {pawn: {"state": "bound", "pawn": pawn}}
                    return observed

                host.last_game = frame(10)
                bridge = Mock(command=AsyncMock(side_effect=[interrupted, frame(13)]))

                await host.retain_disconnected_guest(bridge, "guest", "scout", pawn)
                await host.retain_disconnected_guest(bridge, "guest", "scout", pawn)
                host.last_game = frame(11, bound=False)
                await host.retain_disconnected_guest(bridge, "guest", "scout", pawn)
                bridge.command.assert_awaited_once()

                host.last_game = frame(12)
                await host.retain_disconnected_guest(bridge, "guest", "scout", pawn)
                await host.retain_disconnected_guest(bridge, "guest", "scout", pawn)
                self.assertEqual(bridge.command.await_count, 2)
                self.assertTrue(all(call.args == ("native-guest-save-retain", pawn, "scout")
                                    for call in bridge.command.await_args_list))
                self.assertEqual(host.pending_guest_saves["scout"][0], pawn)
                self.assertEqual(host.last_game["sequence"], 13)
                control.event.assert_any_call("guest_disconnect_save_retained", character_id="scout", pawn=pawn)
                store.checkpoint.assert_not_called()
                self.assertFalse(host.stopping)

    async def test_departure_retention_ignores_a_late_reply_from_a_replaced_save(self):
        control = Mock()
        store = Mock(status=Mock(return_value={"world": {}}))
        host = Host(store, control, "build", None, "127.0.0.1", 0, False, None,
                    native_backend=None, native_events=False, native_guest=True)
        old = connection(1)
        pawn = old["pawn"]
        before = snapshot(10, old, map_name=MAP)
        before.update(native_guest_save_retention=True, save_scope="a" * 32,
                      native_guest_save_members={pawn: {"state": "bound", "pawn": pawn}})
        host.last_game = before
        replaced = dict(before, sequence=11, save_scope="b" * 32)

        async def delayed_reply(*args, **kwargs):
            host.last_game = replaced
            return {"state": "hosting", "map": MAP, "native_guest_save_retained": "scout"}

        bridge = Mock(command=AsyncMock(side_effect=delayed_reply))
        await host.retain_disconnected_guest(bridge, "guest", "scout", pawn)
        self.assertIs(host.last_game, replaced)
        self.assertFalse(host.pending_guest_saves)
        self.assertFalse(host.stopping)
        store.checkpoint.assert_not_called()

    async def test_disconnected_guest_retention_keeps_an_accepted_save_when_the_pawn_has_departed(self):
        for accepted in (True, False):
            with self.subTest(accepted=accepted):
                control = Mock()
                store = Mock(status=Mock(return_value={"world": {}}))
                host = Host(store, control, "build", None, "127.0.0.1", 0, False, None,
                            native_backend=None, native_events=False, native_guest=True)
                departing, observer = connection(1), connection(2)
                pawn = departing["pawn"]
                before = snapshot(10, departing, observer, map_name=MAP)
                before["native_guest_save_retention"] = True
                before["native_guest_save_members"] = {pawn: {"state": "bound", "pawn": pawn}}
                host.last_game = before
                reply = snapshot(11, observer, aliases=["guest2"], map_name=MAP)
                if accepted:
                    reply["ack"] = {"result": "accepted", "message": "retained exact co-op guest inventory"}
                bridge = Mock(command=AsyncMock(return_value=reply))

                await host.retain_disconnected_guest(bridge, "guest", "scout", pawn)

                bridge.command.assert_awaited_once_with("native-guest-save-retain", pawn, "scout", timeout=1)
                if accepted:
                    self.assertEqual(host.pending_guest_saves["scout"],
                                     (pawn, {"map": MAP, "location": [1.0, 10.0, 20.0], "health": 99.0}))
                    control.event.assert_called_once_with("guest_disconnect_save_retained", character_id="scout", pawn=pawn)
                else:
                    self.assertFalse(host.pending_guest_saves)
                    self.assertEqual(control.event.call_args.args, ("guest_disconnect_retention_unavailable",))
                self.assertIs(host.last_game, reply)
                self.assertFalse(host.stopping)
                store.checkpoint.assert_not_called()

    async def test_client_disables_routes_when_admission_does_not_confirm_selected_character(self):
        invite = dict(self.invite, guest_id="guest", credential="credential", character_id="scout", game_build="build")
        for character in (None, "different-character"):
            with self.subTest(character=character):
                response = {"accepted": True, "session_id": "a" * 32, "zone": MAP, "zone_epoch": "first"}
                if character is not None:
                    response["character_id"] = character
                transport = Mock(address=("127.0.0.1", 7778), game_access=True,
                                 connect=AsyncMock(return_value=response), disconnect=AsyncMock())
                control = Mock()
                client = Client(control, transport, invite, Mock())

                with self.assertRaisesRegex(RuntimeError, "did not confirm the selected character"):
                    await client.connect()

                transport.disconnect.assert_awaited_once_with()
                control.event.assert_not_called()
                self.assertIsNone(client.host_session)

    async def test_gameplay_refusal_exposes_only_recognized_reasons(self):
        invite = dict(self.invite, guest_id="guest", credential="credential", character_id="scout", game_build="build")
        for reason, recognized in (("wipe_in_progress", "wipe_in_progress"), ("private credentials", None), ([], None)):
            with self.subTest(reason=reason):
                transport = Mock(address=("127.0.0.1", 7778), game_access=False, runtime_id=None, connect=AsyncMock(return_value={
                    "accepted": False, "reason": reason,
                }))
                client = Client(Mock(), transport, invite, Mock())
                with self.assertRaises(JoinRefused) as refusal:
                    await client.connect()
                self.assertEqual(refusal.exception.reason, recognized)
                self.assertIn("respawn" if recognized else "Host declined admission", str(refusal.exception))
                self.assertIsNone(client.host_session)


class RuntimeAdmissionTests(unittest.TestCase):
    def setUp(self):
        directory = Path(self.enterContext(TemporaryDirectory()))
        self.store = self.enterContext(CampaignStore(directory, clock=lambda: 1_000))
        self.control = Mock(generation="1" * 32)
        self.host = Host(self.store, self.control, "build", None, "127.0.0.1", 0, False, None,
                         native_backend=None, native_events=False, native_guest=False)
        self.host.last_game = {"state": "hosting", "map": MAP, "remote_clients": 1}
        self.host.checkpoint = Mock()
        invite = self.store.issue_invitation("Guest", "Scout")
        self.guest_id = invite["guest_id"]
        self.character_id = invite["character_id"]
        self.owned_other = self.store.create_character(self.guest_id, invite["credential"], "Another Scout")["character_id"]
        self.old_request = dict(invite, game_build="build", protocol_version=PROTOCOL, runtime_id="a" * 32)
        self.fresh_request = dict(self.old_request, runtime_id="b" * 32)
        self.assertTrue(self.host.admit(self.old_request)["accepted"])
        self.host.relay = Mock()
        self.host.relay.guest_runtime_id.return_value = self.old_request["runtime_id"]
        self.host.enrollment = Mock(assignments={self.guest_id: SimpleNamespace(connection_id="c1")})
        self.host.enrollment.reserve.return_value = SimpleNamespace(state="bound")
        self.host.guest_pawn = "old native pawn"
        self.host.disconnected(self.guest_id)
        self.old_guest = self.host.guest.copy()
        self.old_status = self.store.status()
        self.control.event.reset_mock()

    def assert_old_state(self):
        self.assertEqual(self.host.guest, self.old_guest)
        self.assertEqual(self.host.guest_pawn, "old native pawn")
        self.assertEqual(self.store.status(), self.old_status)
        self.host.enrollment.reserve.assert_not_called()

    def test_travel_preserves_authenticated_catalogue_access_without_a_game_route(self):
        self.host.transitioning = True
        request = {key: self.old_request[key] for key in ("guest_id", "credential", "game_build", "protocol_version")}
        request["catalog"] = True
        self.assertEqual(self.host.admit(request),
                         {"accepted": True, "game_access": False, "session_id": self.control.generation})
        self.assertEqual(self.host.admit(dict(request, credential="wrong"))["reason"], "guest_unavailable")
        self.assertEqual(self.host.admit(dict(request, game_build="different"))["reason"],
                         "incompatible_game_or_protocol")
        self.assertEqual(self.host.admit(self.fresh_request)["reason"], "travel_in_progress")
        self.assert_old_state()

    def test_fresh_runtime_is_parked_until_the_old_native_seat_retires(self):
        refusal = {"accepted": False, "reason": NATIVE_RUNTIME_RETIRING}
        self.assertEqual(self.host.admit(self.fresh_request), refusal)
        self.assertEqual(self.host.admit(self.fresh_request), refusal)
        self.assert_old_state()
        proof = dict(guest_id=self.guest_id, character_id=self.character_id, zone_epoch=self.host.zone_epoch,
                     old_connection_id="c1")
        self.assertEqual(self.host.guest_runtime_replacements, {self.guest_id: proof})
        self.control.event.assert_called_once_with("guest_runtime_replacement_pending", **proof)

        self.store.release(self.old_guest["lease_id"])
        self.host.guest = None
        self.host.last_game["remote_clients"] = 0
        self.host.enrollment.assignments.clear()
        self.host.report_guest_runtime_retired(self.guest_id)
        result = self.host.admit(self.fresh_request)

        self.assertTrue(result["accepted"])
        self.assertFalse(result["resumed"])
        self.assertTrue(result["rotate_game_route"])
        self.assertNotEqual(self.host.guest["lease_id"], self.old_guest["lease_id"])
        self.assertIsNone(self.host.guest_pawn)
        self.control.event.assert_any_call("guest_runtime_retired", **proof)

    def test_wrong_credential_and_wrong_character_do_not_affect_old_lease(self):
        self.host.last_game["remote_clients"] = 0
        for request in (dict(self.fresh_request, credential="incorrect"),
                        dict(self.fresh_request, character_id=self.owned_other)):
            with self.subTest(character_id=request["character_id"]):
                self.assertEqual(self.host.admit(request), {
                    "accepted": False, "reason": "guest_or_character_unavailable",
                })
                self.assert_old_state()
                self.assertFalse(self.host.guest_runtime_replacements)
                self.control.event.assert_not_called()

    def test_warm_runtime_can_resume_the_original_lease_while_fresh_runtime_is_parked(self):
        self.assertEqual(self.host.admit(self.fresh_request)["reason"], NATIVE_RUNTIME_RETIRING)

        result = self.host.admit(self.old_request)

        self.assertTrue(result["accepted"])
        self.assertTrue(result["resumed"])
        self.assertNotIn("rotate_game_route", result)
        self.assertEqual(self.host.guest["lease_id"], self.old_guest["lease_id"])
        self.assertEqual(self.host.guest_pawn, "old native pawn")
        self.assertFalse(self.host.guest_runtime_replacements)


class QualifiedRuntimeDepartureTests(unittest.TestCase):
    def test_loading_frame_during_travel_returns_a_wait_instead_of_a_closed_session(self):
        directory = Path(self.enterContext(TemporaryDirectory()))
        store = self.enterContext(CampaignStore(directory))
        host = MultiHost(store, Mock(), "build", None, "127.0.0.1", 0, False, None, max_guests=2,
                         native_backend="cpp", native_events=True, native_guest=True, verify_native_roster=True,
                         persist_native_guest=True, native_profile=object())
        request = dict(store.issue_invitation("Guest", "Scout"), game_build="build", protocol_version=PROTOCOL)
        host.transitioning = True
        host.last_game = {"state": "loading"}

        self.assertEqual(host.admit(request), {"accepted": False, "reason": "travel_in_progress"})
        self.assertFalse(host.members.members)
        host.transitioning = False
        self.assertEqual(host.admit(request), {"accepted": False, "reason": "host_unavailable"})
        host.transitioning = True
        host.stopping = True
        self.assertEqual(host.admit(request), {"accepted": False, "reason": "host_unavailable"})

    def test_abandoned_reservations_keep_a_verified_native_departure_for_the_next_runtime(self):
        directory = Path(self.enterContext(TemporaryDirectory()))
        store = self.enterContext(CampaignStore(directory))
        host = MultiHost(store, Mock(), "build", None, "127.0.0.1", 0, False, None, max_guests=2,
                         native_backend="cpp", native_events=True, native_guest=True, verify_native_roster=True,
                         persist_native_guest=True, native_profile=object())
        first = dict(store.issue_invitation("Guest", "Scout"), game_build="build", protocol_version=PROTOCOL,
                     runtime_id="a" * 32)
        guest_id = first["guest_id"]
        host.last_game = snapshot(1)
        self.assertTrue(host.admit(first)["accepted"])
        host.last_game = snapshot(2, connection(1))
        original = host.members.observe(host.last_game).assignment
        host.members.mark_ready(guest_id, original)
        lease = host.members.get(guest_id).lease_id
        host.disconnected(guest_id)
        host.last_game = snapshot(3)
        host.members.observe(host.last_game)
        host.last_seen = time.monotonic()
        self.assertTrue(host.enrollment.departure_current(guest_id, first["character_id"], host.last_game))

        for index, runtime_id in enumerate(("a" * 32, "b" * 32, "c" * 32), 4):
            request = dict(first, runtime_id=runtime_id)
            admitted = host.admit(request)
            self.assertTrue(admitted["accepted"], admitted)
            self.assertTrue(admitted["resumed"])
            self.assertEqual(admitted.get("rotate_game_route", False), runtime_id != first["runtime_id"])
            self.assertEqual(host.members.get(guest_id).lease_id, lease)
            self.assertFalse(host.enrollment.departure_current(guest_id, first["character_id"], host.last_game))
            if index < 6:
                # Admission stopped before Unreal entered the world.
                host.disconnected(guest_id)
                self.assertIsNone(host.enrollment.pending)
                host.last_game = snapshot(index)
                host.members.observe(host.last_game)
                host.last_seen = time.monotonic()

        host.last_game = snapshot(6, connection(2))
        rebound = host.members.observe(host.last_game).assignment
        self.assertEqual(rebound.character_id, first["character_id"])
        self.assertEqual(rebound.connection_id, "c2")
        self.assertFalse(host.enrollment.departure_current(guest_id, first["character_id"], host.last_game))

    def test_replacement_resumes_before_grace_only_after_qualified_departure(self):
        directory = Path(self.enterContext(TemporaryDirectory()))
        store = self.enterContext(CampaignStore(directory))
        control = Mock()
        host = MultiHost(store, control, "build", None, "127.0.0.1", 0, False, None, max_guests=3,
                         native_backend="cpp", native_events=True, native_guest=True, verify_native_roster=True,
                         persist_native_guest=True, native_profile=object())
        guest = dict(store.issue_invitation("Guest", "Scout"), game_build="build", protocol_version=PROTOCOL,
                     runtime_id="a" * 32)
        observer = dict(store.issue_invitation("Observer", "Pilot"), game_build="build", protocol_version=PROTOCOL,
                        runtime_id="b" * 32)
        replacement = dict(guest, runtime_id="c" * 32)
        first, second, fresh = connection(1), connection(2), connection(3)
        host.last_game = snapshot(1)
        self.assertTrue(host.admit(guest)["accepted"])
        host.last_game = snapshot(2, first)
        original = host.members.observe(host.last_game).assignment
        host.members.mark_ready(guest["guest_id"], original)
        member = host.members.get(guest["guest_id"])
        lease = member.lease_id

        self.assertTrue(host.admit(observer)["accepted"])
        host.last_game = snapshot(3, first, second)
        observer_binding = host.members.observe(host.last_game).assignment
        host.members.mark_ready(observer["guest_id"], observer_binding)
        host.last_seen = time.monotonic()

        host.disconnected(guest["guest_id"])
        parked = {"accepted": False, "reason": NATIVE_RUNTIME_RETIRING}
        self.assertEqual(host.admit(replacement), parked)
        warm = host.admit(guest)
        self.assertTrue(warm["resumed"])
        self.assertNotIn("rotate_game_route", warm)
        self.assertEqual(member.binding, original)

        host.disconnected(guest["guest_id"])
        self.assertEqual(host.admit(replacement), parked)
        host.last_game = snapshot(4, second)
        self.assertEqual(host.members.observe(host.last_game).state, "idle")
        self.assertIsNone(member.binding)
        self.assertTrue(host.enrollment.departure_current(member.guest_id, member.character_id, host.last_game))
        self.assertTrue(member.in_grace(time.monotonic()))

        host.last_seen = time.monotonic() - 10
        self.assertEqual(host.admit(replacement), parked)
        host.last_seen = time.monotonic()
        reservation_until = member.grace_until
        member.grace_until = time.monotonic() - 1
        self.assertEqual(host.admit(replacement), parked)
        member.grace_until = reservation_until
        self.assertFalse(host.admit(dict(replacement, credential="incorrect"))["accepted"])
        self.assertIsNone(host.enrollment.pending)
        self.assertEqual(member.lease_id, lease)

        replaced = host.admit(replacement)
        self.assertTrue(replaced["accepted"])
        self.assertTrue(replaced["resumed"])
        self.assertTrue(replaced["rotate_game_route"])
        self.assertEqual(member.lease_id, lease)
        self.assertEqual(member.runtime_id, replacement["runtime_id"])
        self.assertTrue(member.spawn_near_host)
        self.assertFalse(member.ready)
        self.assertEqual(host.enrollment.pending.guest_id, guest["guest_id"])
        host.last_game = snapshot(5, second, fresh)
        self.assertEqual(host.members.observe(host.last_game).assignment.connection_id, "c3")
        self.assertEqual(host.members.get(observer["guest_id"]).binding, observer_binding)
        self.assertFalse(host.admit(guest)["accepted"])

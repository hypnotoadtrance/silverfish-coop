import asyncio
import time
from types import SimpleNamespace
from unittest import IsolatedAsyncioTestCase
from unittest.mock import ANY, AsyncMock, Mock, patch

from tools.silverfish import gameplay_snapshot, native_session_exit, native_zone_rejoin
from tools.silverfish.link import ClientLink
from tools.silverfish.local_bridge import LocalCommandReplyUnavailable
from tools.silverfish.multi_host import MultiHost
from tools.silverfish.native_guest_clock import WORLD_START
from tools.silverfish.native_zone_rejoin import EmptyZoneRetry, InitialEntryFailed, InitialEntryRetry
from tools.silverfish.runtime import Bridge, MENU, NATIVE_RESIDENT_GUEST_STATUS
from tools.silverfish.service import Client, Host


CITY = "/Game/Classes/Maps/Maps_OverWorld/City_01_P"
BOROUGH = "/Game/Classes/Maps/Maps_SafeZones/Borough"
BASELINE_REQUEST = {"action": "snapshot", gameplay_snapshot.BASE: "",
                    gameplay_snapshot.FIELD_UPDATES: gameplay_snapshot.DEVICE_STATE_LEVEL}


class InitialEntryRetryTests(IsolatedAsyncioTestCase):
    def setUp(self):
        self.scope = "c" * 32
        self.visit = "session", "city-epoch", CITY
        self.retry = InitialEntryRetry()
        self.client = SimpleNamespace(
            host_session=self.visit[0], zone_epoch=self.visit[1], expected_zone=self.visit[2],
            invite={"character_id": "cccccccc-cccc-cccc-cccc-cccccccccccc", "native_zones": True},
            stopping=False, suspended=False, server_transitioning=False, needs_travel=True, game_visit=None,
            native_return_reservation=None, native_return_retry_allowed=False, pending_game_join=None,
            guest_inventory_bootstrap=SimpleNamespace(hydrated=None), initial_entry_retry=self.retry,
            transport=SimpleNamespace(game_access=True, connected=False),
            bridge=SimpleNamespace(snapshot=Mock(), wait_for=AsyncMock()), control=SimpleNamespace(event=Mock()),
            check_host_end=Mock(return_value=False), empty_zone_retry=Mock(), host_route_closed=None,
            leave_for_rejoin=AsyncMock(), open_game_link=AsyncMock(), _complete_game_link=Mock(),
        )

    def frame(self, sequence, *, title=False):
        return {"map": MENU if title else self.client.expected_zone, "sequence": sequence,
                "save_scope": self.scope, NATIVE_RESIDENT_GUEST_STATUS: True,
                "state": "ready" if title else "joining", "mode": "idle" if title else "client",
                "server_connection": False, "remote_clients": 0}

    async def test_client_stops_after_three_proven_native_entries_and_title_returns(self):
        async def wait_for(predicate, timeout):
            self.assertFalse(predicate(entry))
            self.assertTrue(predicate(connected))
            return connected

        self.client.bridge.wait_for.side_effect = wait_for
        for attempt in range(3):
            entry = self.frame(10 * attempt + 1)
            connected = dict(entry, state="connected", sequence=entry["sequence"] + 1)
            await Client.wait_game_link(self.client, 1, visit=self.visit, after_sequence=entry["sequence"])
            self.client.bridge.snapshot.return_value = self.frame(10 * attempt + 3, title=True)
            if attempt < 2:
                await Client.reconcile_game(self.client)
            else:
                with self.assertRaises(InitialEntryFailed):
                    await Client.reconcile_game(self.client)

        self.assertTrue(self.client.stopping)
        self.assertEqual(self.client.open_game_link.await_count, 2)
        self.client.control.event.assert_called_once_with(
            native_session_exit.GUEST_INITIAL_ATTACHMENT_FAILED, zone_epoch=self.visit[1], map=CITY, attempts=3,
        )

    def test_empty_transport_retries_and_stale_or_foreign_title_do_not_consume_an_entry(self):
        for sequence in range(1, 10):
            self.assertFalse(self.retry.observe_return(self.client, self.visit, self.frame(sequence, title=True)))
        self.assertEqual(self.retry.failures, 0)
        self.retry.observe_entry(self.client, self.visit, self.frame(10))
        self.assertFalse(self.retry.observe_return(self.client, self.visit, self.frame(9, title=True)))
        foreign_title = dict(self.frame(11, title=True), save_scope="d" * 32)
        self.assertFalse(self.retry.observe_return(self.client, self.visit, foreign_title))
        self.assertFalse(self.retry.observe_return(self.client, self.visit, self.frame(12, title=True)))
        self.assertFalse(self.retry.observe_return(self.client, self.visit, self.frame(13, title=True)))
        self.assertEqual(self.retry.failures, 1)

    def test_pre_map_return_requires_a_newer_title_and_a_distinct_join_for_this_visit(self):
        join = self.visit, 10
        title = self.frame(11, title=True)
        self.assertFalse(self.retry.observe_return(self.client, self.visit, title,
                                                  pending_join=(("session", "other-epoch", CITY), 10)))
        self.assertFalse(self.retry.observe_return(self.client, self.visit, dict(title, sequence=10), pending_join=join))
        self.assertFalse(self.retry.observe_return(self.client, self.visit, dict(title, save_scope="d" * 32),
                                                  pending_join=join))
        self.assertEqual(self.retry.failures, 0)
        self.assertFalse(self.retry.observe_return(self.client, self.visit, title, pending_join=join))
        self.assertFalse(self.retry.observe_return(self.client, self.visit, dict(title, sequence=12), pending_join=join))
        self.assertEqual(self.retry.failures, 1)

    async def test_client_stops_when_the_proven_initial_arrival_cannot_return(self):
        entry = self.frame(10)
        self.retry.observe_entry(self.client, self.visit, entry)
        self.client.bridge.snapshot.return_value = entry
        self.client.leave_for_rejoin.side_effect = RuntimeError("The native guest return was refused")
        for _ in range(2):
            with self.assertRaisesRegex(RuntimeError, "return was refused"):
                await Client.reconcile_game(self.client)
            self.assertFalse(self.client.stopping)

        with self.assertRaisesRegex(InitialEntryFailed, "could not recover"):
            await Client.reconcile_game(self.client)

        self.assertTrue(self.client.stopping)
        self.client.open_game_link.assert_not_called()
        self.client.control.event.assert_called_once_with(
            "native_guest_initial_return_failed", zone_epoch=self.visit[1], map=CITY,
            reason="The native guest return was refused", attempts=3,
        )

    def timed_out_before_destination(self):
        client = self.client
        client.pending_game_join = self.visit, 10, "a" * 32
        client.bridge.snapshot.return_value = dict(self.frame(11), map=MENU)
        client.bridge.resident_guest_lifecycle = client.bridge.resident_guest_native_status = True
        client.bridge.process = SimpleNamespace(poll=Mock(return_value=None))
        client.bridge.command = AsyncMock(side_effect=RuntimeError("The native guest return was refused"))
        client.leave_for_rejoin = Client.leave_for_rejoin.__get__(client)
        client._matches_pending_game_join = Client._matches_pending_game_join.__get__(client)
        client._pending_game_connection = Client._pending_game_connection.__get__(client)
        client._finish_pending_game_join = Client._finish_pending_game_join.__get__(client)
        return client

    async def test_refused_return_keeps_the_accepted_join_for_a_late_arrival(self):
        client = self.timed_out_before_destination()
        with self.assertRaisesRegex(RuntimeError, "return was refused"):
            await Client.reconcile_game(client)
        self.assertEqual(client.pending_game_join, (self.visit, 10, "a" * 32))
        client.bridge.command.assert_awaited_once()

        arrived = dict(self.frame(12), state="connected", server_connection=True)
        client.bridge.snapshot.return_value = arrived
        await Client.reconcile_game(client)
        client._complete_game_link.assert_called_once_with(arrived)
        client.bridge.command.assert_awaited_once()
        client.open_game_link.assert_not_awaited()
        self.assertFalse(client.stopping)

    async def test_return_queued_during_late_binding_keeps_the_exact_guest_join(self):
        client = self.timed_out_before_destination()
        arrived = dict(self.frame(12), state="connected", server_connection=True)

        async def return_after_pawn_bound(action, scope, *guard, **options):
            # The last worker frame is still joining when the native command runs.
            self.assertEqual((action, scope, *guard), ("native-resident-guest-return", self.scope, "a" * 32))
            client.bridge.snapshot.return_value = arrived
            return {"sequence": 11, "ack": {"id": options["command_id"], "result": "accepted",
                                            "message": native_zone_rejoin.JOINED_BEFORE_RETURN}}

        async def wait_for(condition, timeout):
            self.assertFalse(condition(dict(arrived, save_scope="d" * 32)))
            self.assertFalse(condition(dict(arrived, sequence=10)))
            self.assertTrue(condition(arrived))
            return arrived

        client.bridge.command.side_effect = return_after_pawn_bound
        client.bridge.wait_for.side_effect = wait_for
        client.wait_game_link = Client.wait_game_link.__get__(client)

        await Client.reconcile_game(client)

        client._complete_game_link.assert_called_once_with(arrived)
        client.open_game_link.assert_not_awaited()
        self.assertFalse(client.stopping)

    async def test_guarded_return_refusal_accepts_a_newer_ready_title_for_the_same_save(self):
        client = self.timed_out_before_destination()
        attempt = client.bridge.snapshot.return_value
        ready = self.frame(12, title=True)

        async def finish_return(*_, **__):
            client.bridge.snapshot.return_value = ready
            raise RuntimeError("The co-op guest return did not match its save scope")

        client.bridge.command.side_effect = finish_return
        await Client.reconcile_game(client)

        client.bridge.command.assert_awaited_once()
        client.bridge.wait_for.assert_not_awaited()
        client.open_game_link.assert_awaited_once()
        self.assertIs(client.last_game, ready)
        self.assertIsNone(client.pending_game_join)
        self.assertEqual(self.retry.failures, 1)
        self.assertGreater(ready["sequence"], attempt["sequence"])

    async def test_guarded_return_refusal_rejects_stale_or_foreign_title_readback(self):
        for changes in ({"sequence": 11}, {"save_scope": "d" * 32}, {"server_connection": True}):
            with self.subTest(changes=changes):
                self.setUp()
                client = self.timed_out_before_destination()

                async def finish_return(*_, **__):
                    client.bridge.snapshot.return_value = dict(self.frame(12, title=True), **changes)
                    raise RuntimeError("The co-op guest return did not match its save scope")

                client.bridge.command.side_effect = finish_return
                with self.assertRaisesRegex(RuntimeError, "did not match its save scope"):
                    await Client.reconcile_game(client)
                self.assertIsNotNone(client.pending_game_join)
                client.open_game_link.assert_not_awaited()

    async def test_repeated_refused_returns_stop_a_proven_pre_destination_join(self):
        client = self.timed_out_before_destination()
        for _ in range(2):
            with self.assertRaisesRegex(RuntimeError, "return was refused"):
                await Client.reconcile_game(client)
            self.assertFalse(client.stopping)
        with self.assertRaises(InitialEntryFailed):
            await Client.reconcile_game(client)

        self.assertTrue(client.stopping)
        self.assertEqual(client.session_stop_reason, native_session_exit.GUEST_INITIAL_ATTACHMENT_FAILED)
        self.assertEqual(client.bridge.command.await_count, 3)
        client.open_game_link.assert_not_awaited()
        client.control.event.assert_called_once_with(
            "native_guest_initial_return_failed", zone_epoch=self.visit[1], map=CITY,
            reason="The native guest return was refused", attempts=3,
        )

    def test_unscoped_return_errors_do_not_consume_initial_recovery(self):
        entry = self.frame(10)
        self.retry.observe_entry(self.client, self.visit, entry)
        for _ in range(3):
            self.assertFalse(self.retry.observe_return_error(self.client, self.visit, dict(entry, save_scope="d" * 32)))
            self.assertFalse(self.retry.observe_return_error(self.client, self.visit, self.frame(9)))
        self.assertEqual(self.retry.return_errors, 0)

    def test_new_visit_resets_failures_and_warm_recovery_never_uses_the_cap(self):
        for sequence in (1, 3):
            self.retry.observe_entry(self.client, self.visit, self.frame(sequence))
            self.assertFalse(self.retry.observe_return(self.client, self.visit, self.frame(sequence + 1, title=True)))
        self.assertEqual(self.retry.failures, 2)
        self.client.zone_epoch, self.client.expected_zone = "borough-epoch", BOROUGH
        visit = self.client.host_session, self.client.zone_epoch, self.client.expected_zone
        self.retry.observe_entry(self.client, visit, self.frame(5))
        self.assertFalse(self.retry.observe_return(self.client, visit, self.frame(6, title=True)))
        self.assertEqual(self.retry.failures, 1)
        self.client.guest_inventory_bootstrap.hydrated = (self.client.host_session, self.client.invite["character_id"])
        for sequence in range(7, 17, 2):
            self.retry.observe_entry(self.client, visit, self.frame(sequence))
            self.assertFalse(self.retry.observe_return(self.client, visit, self.frame(sequence + 1, title=True)))
        self.assertEqual(self.retry.failures, 1)


class EmptyZoneRetryTests(IsolatedAsyncioTestCase):
    def setUp(self):
        self.retry = EmptyZoneRetry()
        self.joining = {"map": MENU, "state": "joining", "mode": "client", "server_connection": False,
                        "remote_clients": 0, "ack": {"result": "accepted", "message": "client travel requested"}}
        self.ready = dict(self.joining, state="ready", mode="idle")
        self.client = SimpleNamespace(
            host_session="session", zone_epoch="city-epoch", expected_zone=CITY, needs_travel=True,
            stopping=False, suspended=False, server_transitioning=False, native_return_reservation=None,
            pending_game_join=None, gameplay_seen=1, last_game=self.joining, session_stop_reason=None,
            transport=SimpleNamespace(game_access=True, game_packets_sent=0, game_packets_received=0,
                                      game_local_datagrams=0, session_end=None),
            bridge=SimpleNamespace(snapshot=Mock(return_value=self.joining),
                                   process=SimpleNamespace(poll=lambda: None)),
            control=SimpleNamespace(event=Mock()),
            refresh_gameplay=AsyncMock(side_effect=self.refresh),
            leave_for_rejoin=AsyncMock(side_effect=self.leave),
            open_game_link=AsyncMock(),
        )
        self.client.check_host_end = Client.check_host_end.__get__(self.client)
        self.retry.note_transition("session", "city-epoch", CITY)

    def refresh(self, *, project, force):
        self.assertFalse(project)
        self.assertTrue(force)
        self.client.gameplay_seen += 1

    def leave(self, frame):
        self.assertEqual(frame, self.joining)
        self.client.last_game = self.ready

    async def test_confirmed_empty_join_rotates_local_endpoint_only_once(self):
        client = self.client
        client.transport.game_local_datagrams = 1
        self.assertTrue(await self.retry.after_timeout(client, "city-epoch"))
        self.retry.note_transition("session", "city-epoch", CITY)
        self.assertFalse(await self.retry.after_timeout(client, "city-epoch"))
        client.refresh_gameplay.assert_awaited_once_with(project=False, force=True)
        client.leave_for_rejoin.assert_awaited_once_with(self.joining)
        client.open_game_link.assert_awaited_once_with(renew_endpoint=True)
        client.control.event.assert_called_once_with(
            "native_zone_empty_join_retry", zone_epoch="city-epoch", map=CITY,
            local_datagrams=1, sent=0, received=0,
        )

    async def test_same_visit_title_ejection_retries_one_empty_join_on_a_fresh_endpoint(self):
        client = self.client
        scope = "c" * 32
        ejected = dict(self.ready, state="disconnected", mode="client", save_scope=scope)
        self.joining["save_scope"], self.ready["save_scope"] = scope, scope
        client.invite = {"character_id": "cccccccc-cccc-cccc-cccc-cccccccccccc", "native_zones": True}
        client.game_visit = (client.host_session, client.zone_epoch, CITY)
        client.allowed_maps = {CITY}
        client.needs_travel = False
        client.empty_zone_retry = self.retry
        client.bridge.local_bridge = object()
        self.retry.clear()
        self.assertFalse(self.retry.note_title_ejection(client, ejected))
        client.needs_travel = True
        self.assertTrue(await self.retry.after_timeout(client, client.zone_epoch))
        client.leave_for_rejoin.assert_awaited_once_with(self.joining)
        client.open_game_link.assert_awaited_once_with(renew_endpoint=True)
        client.control.event.assert_called_once_with(
            "native_guest_title_empty_join_retry", zone_epoch="city-epoch", map=CITY,
            local_datagrams=0, sent=0, received=0,
        )
        self.assertFalse(await self.retry.after_timeout(client, client.zone_epoch))

    async def test_repeated_title_returns_stop_only_the_guest_after_two_recovery_attempts(self):
        client = self.client
        scope = "c" * 32
        client.invite = {"character_id": "cccccccc-cccc-cccc-cccc-cccccccccccc", "native_zones": True}
        client.game_visit = (client.host_session, client.zone_epoch, CITY)
        client.allowed_maps = {CITY}
        client.empty_zone_retry = self.retry
        client.initial_entry_retry = InitialEntryRetry()
        client.guest_inventory_bootstrap = SimpleNamespace(hydrated=(client.host_session, client.invite["character_id"]))
        client.bridge.local_bridge = object()
        client.needs_travel = False
        self.ready["save_scope"] = scope

        def title(sequence):
            return dict(self.ready, **{NATIVE_RESIDENT_GUEST_STATUS: True, "sequence": sequence})

        client.bridge.snapshot.return_value = dict(title(1), save_scope="d" * 32)
        await Client.reconcile_game(client)
        client.open_game_link.assert_not_awaited()

        def leave(frame):
            client.last_game = frame if frame["map"] == MENU else title(frame["sequence"] + 1)

        def join(**_):
            self.retry.note_stock_join(client.game_visit, client.last_game["sequence"] + 1)

        client.leave_for_rejoin.side_effect = leave
        client.open_game_link.side_effect = join
        client.bridge.snapshot.return_value = title(2)
        await Client.reconcile_game(client)
        self.assertFalse(self.retry.note_title_ejection(client, title(2)))
        client.needs_travel = True
        client.bridge.snapshot.return_value = title(5)
        await Client.reconcile_game(client)
        client.bridge.snapshot.return_value = dict(title(8), map=CITY, state="disconnected", mode="client")
        client.native_return_reservation = 5
        client.native_return_retry_allowed = True
        await Client.reconcile_game(client)

        self.assertTrue(client.stopping)
        self.assertEqual(client.session_stop_reason, native_session_exit.GUEST_TITLE_RETRY_EXHAUSTED)
        self.assertEqual(client.open_game_link.await_count, 2)
        self.assertEqual(client.leave_for_rejoin.await_count, 3)
        client.control.event.assert_called_once_with(client.session_stop_reason, zone_epoch="city-epoch", map=CITY)
        self.assertIsNone(client.transport.session_end)

    async def test_repeated_status_from_one_title_return_does_not_end_warm_recovery(self):
        client = self.client
        client.invite = {"character_id": "cccccccc-cccc-cccc-cccc-cccccccccccc", "native_zones": True}
        client.game_visit = (client.host_session, client.zone_epoch, CITY)
        client.allowed_maps = {CITY}
        client.empty_zone_retry = self.retry
        client.initial_entry_retry = InitialEntryRetry()
        client.guest_inventory_bootstrap = SimpleNamespace(hydrated=(client.host_session, client.invite["character_id"]))
        client.bridge.local_bridge = object()
        client.needs_travel = False
        title = dict(self.ready, save_scope="c" * 32, **{NATIVE_RESIDENT_GUEST_STATUS: True})

        async def leave(frame):
            client.last_game = frame

        async def wait_for_native_travel(**_):
            client.needs_travel = True
            raise RuntimeError("Stock travel has not been accepted yet")

        client.leave_for_rejoin.side_effect = leave
        client.open_game_link.side_effect = wait_for_native_travel
        with patch.object(native_zone_rejoin.time, "monotonic", return_value=500.) as clock:
            for sequence in (10, 11, 12, 13):
                client.bridge.snapshot.return_value = dict(title, sequence=sequence)
                with self.assertRaisesRegex(RuntimeError, "Stock travel has not been accepted yet"):
                    await Client.reconcile_game(client)
                self.assertFalse(client.stopping)
            self.assertEqual(client.open_game_link.await_count, 4)
            client.control.event.assert_not_called()

            clock.return_value += native_zone_rejoin.DEFAULT_RECONNECT_GRACE
            client.bridge.snapshot.return_value = dict(title, sequence=14)
            await Client.reconcile_game(client)

        self.assertTrue(client.stopping)
        self.assertEqual(client.session_stop_reason, native_session_exit.GUEST_TITLE_RETRY_EXHAUSTED)
        self.assertEqual(client.open_game_link.await_count, 4)

    def test_well_separated_returns_and_new_visits_keep_their_recovery_attempts(self):
        client = self.client
        client.invite = {"character_id": "cccccccc-cccc-cccc-cccc-cccccccccccc", "native_zones": True}
        client.game_visit = (client.host_session, client.zone_epoch, CITY)
        client.allowed_maps = {CITY, BOROUGH}
        title = dict(self.ready, save_scope="c" * 32, **{NATIVE_RESIDENT_GUEST_STATUS: True})

        with patch.object(native_zone_rejoin.time, "monotonic", return_value=500.) as clock:
            self.assertFalse(self.retry.note_title_ejection(client, dict(title, sequence=1)))
            self.retry.note_stock_join(client.game_visit, 2)
            self.assertFalse(self.retry.note_title_ejection(client, dict(title, sequence=3)))
            self.retry.note_stock_join(client.game_visit, 4, connected=True)
            clock.return_value += native_zone_rejoin.DEFAULT_RECONNECT_GRACE
            self.assertFalse(self.retry.note_title_ejection(client, dict(title, sequence=5)))
            self.retry.note_stock_join(client.game_visit, 6)
            self.assertFalse(self.retry.note_title_ejection(client, dict(title, sequence=7)))
            client.zone_epoch, client.expected_zone = "borough-epoch", BOROUGH
            self.assertFalse(self.retry.note_title_ejection(client, dict(title, sequence=8)))
            client.game_visit = (client.host_session, client.zone_epoch, BOROUGH)
            self.assertFalse(self.retry.note_title_ejection(client, dict(title, sequence=9)))
            self.retry.note_stock_join(client.game_visit, 10)
            self.assertFalse(self.retry.note_title_ejection(client, dict(title, sequence=11)))

    async def test_same_visit_recovery_refuses_a_changed_private_title_scope(self):
        client = self.client
        scope = "c" * 32
        client.invite = {"character_id": "cccccccc-cccc-cccc-cccc-cccccccccccc", "native_zones": True}
        client.game_visit = (client.host_session, client.zone_epoch, CITY)
        client.allowed_maps = {CITY}
        client.needs_travel = False
        self.retry.clear()

        ejected = dict(self.ready, state="disconnected", mode="client", save_scope="d" * 32)
        self.retry.note_title_ejection(client, ejected)
        client.needs_travel = True
        self.joining["save_scope"] = scope
        self.assertFalse(await self.retry.after_timeout(client, client.zone_epoch))

        client.needs_travel = False
        self.retry.note_title_ejection(client, dict(ejected, save_scope=scope))
        client.needs_travel = True
        self.joining["save_scope"] = "d" * 32
        self.assertFalse(await self.retry.after_timeout(client, client.zone_epoch))
        client.refresh_gameplay.assert_not_awaited()
        client.open_game_link.assert_not_awaited()

    async def test_resident_reconcile_yields_to_a_released_or_replaced_save_scope(self):
        client = self.client
        client.invite = {"character_id": "cccccccc-cccc-cccc-cccc-cccccccccccc", "native_zones": True}
        client.game_visit = (client.host_session, client.zone_epoch, CITY)
        client.allowed_maps = {CITY}
        client.needs_travel = False
        client.empty_zone_retry = self.retry
        client.bridge.local_bridge = object()
        client.leave_for_rejoin.side_effect = None

        for state in (
            dict(self.ready, state="disconnected", mode="client", save_scope="d" * 32),
            dict(self.ready, save_scope=None),
            dict(self.ready, map=BOROUGH, save_scope=None),
            self.ready,
        ):
            with self.subTest(state=state):
                client.bridge.snapshot.return_value = state
                await Client.reconcile_game(client)
                self.assertIs(client.last_game, state)

        client.leave_for_rejoin.assert_not_awaited()
        client.open_game_link.assert_not_awaited()

    async def test_timeout_without_exact_empty_title_does_not_rotate(self):
        client = self.client
        self.assertFalse(await self.retry.after_timeout(client, "initial-or-old-epoch"))
        client.native_return_reservation = 3
        self.assertFalse(await self.retry.after_timeout(client, "city-epoch"))
        client.native_return_reservation = None
        client.transport.game_packets_sent = 1
        self.assertFalse(await self.retry.after_timeout(client, "city-epoch"))
        client.transport.game_packets_sent = 0
        for fields in ({"map": CITY}, {"server_connection": True}, {"ack": {}}, {"state": "ready"}):
            with self.subTest(fields=fields):
                client.bridge.snapshot.return_value = dict(self.joining, **fields)
                self.assertFalse(await self.retry.after_timeout(client, "city-epoch"))
        client.refresh_gameplay.assert_not_awaited()
        client.leave_for_rejoin.assert_not_awaited()
        client.open_game_link.assert_not_awaited()

    async def test_retry_requires_fresh_authenticated_same_epoch(self):
        client = self.client
        client.refresh_gameplay.side_effect = lambda **_: None
        self.assertFalse(await self.retry.after_timeout(client, "city-epoch"))

        def advance_destination(**kwargs):
            self.refresh(**kwargs)
            client.zone_epoch, client.expected_zone = "borough-epoch", BOROUGH
            self.retry.note_transition("session", "borough-epoch", BOROUGH)

        client.refresh_gameplay.side_effect = advance_destination
        self.assertFalse(await self.retry.after_timeout(client, "city-epoch"))
        client.leave_for_rejoin.assert_not_awaited()
        client.open_game_link.assert_not_awaited()
        client.refresh_gameplay.side_effect = self.refresh
        self.assertTrue(await self.retry.after_timeout(client, "borough-epoch"))

    async def test_late_game_packets_during_title_reset_prevent_rotation(self):
        client = self.client

        def leave_with_late_packet(frame):
            self.leave(frame)
            client.transport.game_packets_received = 1

        client.leave_for_rejoin.side_effect = leave_with_late_packet
        self.assertFalse(await self.retry.after_timeout(client, "city-epoch"))
        client.open_game_link.assert_not_awaited()

    async def test_authenticated_end_during_title_reset_prevents_endpoint_rotation(self):
        client = self.client

        def leave_after_end(frame):
            self.leave(frame)
            client.transport.session_end = (client.host_session, 17)

        client.leave_for_rejoin.side_effect = leave_after_end
        self.assertFalse(await self.retry.after_timeout(client, "city-epoch"))
        self.assertTrue(client.stopping)
        client.open_game_link.assert_not_awaited()
        client.control.event.assert_called_once_with("host_session_ended", revision=17)

    async def test_a_failed_rotation_does_not_repeat(self):
        client = self.client
        client.open_game_link.side_effect = TimeoutError
        with self.assertRaises(TimeoutError):
            await self.retry.after_timeout(client, "city-epoch")
        self.assertFalse(await self.retry.after_timeout(client, "city-epoch"))
        client.open_game_link.assert_awaited_once()

    def test_pre_filter_local_telemetry_resets_with_attempt_counts(self):
        transport = ClientLink()
        transport._from_game(b"fixture packet before admission", ("127.0.0.1", 32123))
        self.assertEqual((transport.game_local_datagrams, transport.game_packets_sent, transport.game_packets_received),
                         (1, 0, 0))
        transport.reset_game_endpoint()
        self.assertEqual((transport.game_local_datagrams, transport.game_packets_sent, transport.game_packets_received),
                         (0, 0, 0))


class ReservedReturnTests(IsolatedAsyncioTestCase):
    def setUp(self):
        self.session, self.epoch, self.scope = "a" * 32, "b" * 32, "c" * 32
        self.character = "cccccccc-cccc-cccc-cccc-cccccccccccc"
        self.title = dict(map=MENU, state="ready", mode="idle", save_scope=self.scope)
        self.frame = self.title
        self.bridge = SimpleNamespace(local_bridge=object(), snapshot=lambda: self.frame,
                                      process=SimpleNamespace(poll=lambda: None))
        self.transport = SimpleNamespace(address=("127.0.0.1", 31000), game_access=True, session_end=None,
                                         request=AsyncMock(return_value={"ok": True}))
        self.client = Client(SimpleNamespace(event=Mock()), self.transport,
                             {"character_id": self.character, "native_zones": True}, self.bridge,
                             allowed_maps=frozenset({CITY, BOROUGH}))
        self.client.game_visit = (self.session, "e" * 32, BOROUGH)
        self.client.host_session, self.client.zone_epoch, self.client.expected_zone = self.session, self.epoch, CITY
        self.client.needs_travel = True
        self.client.native_return_reservation = 7
        self.client.native_return_retry_allowed = True
        self.client.open_game_link = AsyncMock(side_effect=[TimeoutError, None])
        self.client.leave_for_rejoin = AsyncMock()
        self.client.wait_game_link = AsyncMock()
        self.client.refresh_gameplay = AsyncMock()

    def set_destination_title(self):
        self.title = dict(self.title, **{NATIVE_RESIDENT_GUEST_STATUS: True},
                          sequence=10, server_connection=False, remote_clients=0)
        self.frame = self.title
        self.client.guest_inventory_bootstrap.hydrated = self.session, self.character
        self.visit = self.session, self.epoch, CITY

    async def test_destination_returns_stop_after_three_accepted_attempts(self):
        self.set_destination_title()
        self.client.native_return_reservation = None
        self.client.leave_for_rejoin = Client.leave_for_rejoin.__get__(self.client)
        self.client.open_game_link = Client.open_game_link.__get__(self.client)
        self.client.wait_game_link = Client.wait_game_link.__get__(self.client)
        self.client.start_guest_zone_loading = AsyncMock()
        self.bridge.resident_guest_lifecycle = self.bridge.resident_guest_native_status = True
        self.transport.reset_game_endpoint = Mock()
        self.transport.request.return_value = {"ok": False}
        self.frame = dict(self.title, map=BOROUGH, mode="client", state="connected", server_connection=True)

        async def command(action, scope, *arguments, **_):
            self.assertEqual(scope, self.scope)
            sequence = self.frame["sequence"] + 1
            if action == "native-resident-guest-return":
                self.frame = dict(self.title, sequence=sequence)
            else:
                self.assertEqual(action, "native-resident-guest-join")
                self.assertEqual(arguments[:3], self.visit)
                self.frame = dict(self.title, mode="client", state="joining", sequence=sequence)
            return self.frame

        async def wait_for(predicate, timeout):
            self.assertFalse(predicate(self.frame))
            self.frame = dict(self.title, sequence=self.frame["sequence"] + 1)
            self.assertTrue(predicate(self.frame))
            return self.frame

        self.bridge.command = AsyncMock(side_effect=command)
        self.bridge.wait_for = AsyncMock(side_effect=wait_for)
        for _ in range(4):
            await self.client.reconcile_game()

        self.assertTrue(self.client.stopping)
        self.assertEqual(self.client.session_stop_reason, native_session_exit.GUEST_TITLE_RETRY_EXHAUSTED)
        self.assertEqual(self.transport.reset_game_endpoint.call_count, 3)
        self.assertEqual(self.client.game_visit, (self.session, "e" * 32, BOROUGH))
        self.assertIsNone(self.transport.session_end)
        self.assertEqual([call.args[0]["action"] for call in self.transport.request.await_args_list],
                         ["snapshot"] * 3)

    async def test_reservation_does_not_dial_again_after_final_destination_return(self):
        self.set_destination_title()
        for sequence in (5, 7):
            self.client.empty_zone_retry.note_stock_join(self.visit, sequence)
            self.assertFalse(self.client.empty_zone_retry.note_title_ejection(
                self.client, dict(self.title, sequence=sequence + 1)))

        async def accept_and_return(**_):
            self.client.pending_game_join = self.visit, 11, None
            self.client.empty_zone_retry.note_stock_join(self.visit, 11)
            self.frame = dict(self.title, sequence=12)
            raise TimeoutError

        self.client.open_game_link.side_effect = accept_and_return
        await self.client.reconcile_game()

        self.assertEqual(self.client.session_stop_reason, native_session_exit.GUEST_TITLE_RETRY_EXHAUSTED)
        self.client.open_game_link.assert_awaited_once()
        self.transport.request.assert_not_awaited()

    async def test_reserved_timeout_does_not_leave_or_rearm_a_released_title_scope(self):
        def release_scope():
            self.frame = dict(self.title, save_scope=None)

        self.client.refresh_gameplay.side_effect = release_scope
        await self.client.reconcile_game()

        self.client.leave_for_rejoin.assert_awaited_once_with(self.title, CITY)
        self.transport.request.assert_not_awaited()
        self.client.open_game_link.assert_awaited_once_with(timeout=10, renew_endpoint=True)
        self.assertTrue(self.client.needs_travel)

    async def test_authentic_host_end_during_stock_leave_prevents_initial_rejoin(self):
        async def leave_after_end(*args):
            self.transport.session_end = (self.session, 17)

        self.client.leave_for_rejoin.side_effect = leave_after_end
        await self.client.reconcile_game()

        self.client.leave_for_rejoin.assert_awaited_once_with(self.title, CITY)
        self.client.open_game_link.assert_not_awaited()
        self.transport.request.assert_not_awaited()
        self.assertTrue(self.client.stopping)
        self.assertEqual(self.client.session_stop_reason, "host_session_ended")

    async def test_a_new_visit_during_stock_leave_prevents_dialing_the_old_reservation(self):
        async def leave(*args):
            self.client.zone_epoch = "f" * 32
            self.client.expected_zone = BOROUGH

        self.client.leave_for_rejoin.side_effect = leave
        await self.client.reconcile_game()

        self.client.leave_for_rejoin.assert_awaited_once_with(self.title, CITY)
        self.client.open_game_link.assert_not_awaited()
        self.transport.request.assert_not_awaited()
        self.assertTrue(self.client.needs_travel)

    async def test_reserved_timeout_does_not_accept_a_different_guest_on_the_same_map(self):
        def replace_scope():
            self.frame = dict(map=CITY, state="connected", mode="client", save_scope="d" * 32)

        self.client.refresh_gameplay.side_effect = replace_scope
        await self.client.reconcile_game()

        self.assertTrue(self.client.needs_travel)
        self.assertNotEqual(self.client.last_game, self.frame)
        self.client.wait_game_link.assert_not_awaited()
        self.transport.request.assert_not_awaited()

    async def test_reserved_timeout_records_the_exact_guest_who_connected_as_it_expired(self):
        def connect():
            self.frame = dict(map=CITY, state="connected", mode="client", save_scope=self.scope)

        self.client.refresh_gameplay.side_effect = connect
        self.client.loading_zone = CITY
        self.client.source_fade = (self.client.game_visit, CITY, time.monotonic())
        await self.client.reconcile_game()

        self.assertFalse(self.client.needs_travel)
        self.assertEqual(self.client.last_game, self.frame)
        self.assertEqual(self.client.game_visit, (self.session, self.epoch, CITY))
        self.assertIsNone(self.client.loading_zone)
        self.assertIsNone(self.client.source_fade)
        self.transport.request.assert_not_awaited()

    async def test_reserved_timeout_rechecks_visit_after_stock_leave_and_host_retry_reply(self):
        async def leave(frame, cover=None):
            if cover is None:
                self.frame = dict(self.title, save_scope=None)

        self.client.leave_for_rejoin.side_effect = leave
        await self.client.reconcile_game()
        self.transport.request.assert_not_awaited()
        self.client.open_game_link.assert_awaited_once_with(timeout=10, renew_endpoint=True)

        self.frame = self.title
        self.client.leave_for_rejoin.side_effect = None
        self.client.open_game_link.reset_mock(side_effect=True)
        self.client.open_game_link.side_effect = [TimeoutError, None]

        def replace_reservation(*args, **kwargs):
            self.client.native_return_reservation = 8
            return {"ok": True}

        self.transport.request.side_effect = replace_reservation
        await self.client.reconcile_game()

        self.transport.request.assert_awaited_once_with({"action": "retry-native-return", "zone_epoch": self.epoch,
                                                        "reservation": 7}, timeout=6)
        self.client.open_game_link.assert_awaited_once_with(timeout=10, renew_endpoint=True)
        self.assertTrue(self.client.native_return_retry_allowed)

    async def test_reserved_timeout_rearms_a_qualified_reservation_once(self):
        await self.client.reconcile_game()

        self.transport.request.assert_awaited_once_with({"action": "retry-native-return", "zone_epoch": self.epoch,
                                                        "reservation": 7}, timeout=6)
        self.assertEqual([call.kwargs for call in self.client.open_game_link.await_args_list],
                         [{"timeout": 10, "renew_endpoint": True}, {"timeout": 12, "renew_endpoint": True}])
        self.assertFalse(self.client.native_return_retry_allowed)


class ZoneRejoinIntegrationTests(IsolatedAsyncioTestCase):
    async def test_reserved_travel_keeps_the_original_active_game_route(self):
        session, epoch, scope = "a" * 32, "b" * 32, "c" * 32
        visit = session, epoch, CITY
        title = dict(mode="idle", state="ready", map=MENU, save_scope=scope, sequence=40,
                     server_connection=False, remote_clients=0, **{NATIVE_RESIDENT_GUEST_STATUS: True})
        joining = dict(title, mode="client", state="joining", sequence=41)
        arriving = dict(joining, map=CITY, sequence=42)
        arrived = dict(arriving, state="connected", server_connection=True, sequence=43)
        frame = title
        waits = []

        async def wait_for(predicate, *, timeout):
            nonlocal frame
            waits.append(timeout)
            if len(waits) == 1:
                frame = arriving
                self.assertFalse(predicate(frame))
                raise TimeoutError
            frame = arrived
            self.assertTrue(predicate(frame))
            return frame

        bridge = SimpleNamespace(
            local_bridge=object(), resident_guest_lifecycle=True, resident_guest_native_status=True,
            process=SimpleNamespace(poll=lambda: None), snapshot=lambda: frame,
            command=AsyncMock(return_value=joining), wait_for=AsyncMock(side_effect=wait_for),
        )
        transport = SimpleNamespace(
            address=("127.0.0.1", 31000), game_access=True, connected=False, session_end=None,
            renew_game_endpoint=AsyncMock(), game_packets_sent=2, game_packets_received=1, game_local_datagrams=2,
            request=AsyncMock(return_value={"ok": True}),
        )
        client = Client(SimpleNamespace(event=Mock()), transport,
                        {"character_id": scope, "native_zones": True}, bridge, allowed_maps=frozenset({CITY, BOROUGH}))
        client.host_session, client.zone_epoch, client.expected_zone = visit
        client.game_visit = session, "e" * 32, BOROUGH
        client.needs_travel = client.native_return_retry_allowed = True
        client.native_return_reservation = 7
        client.refresh_gameplay = AsyncMock()
        # The source has already reached title. Keep the first departure and join.
        client.leave_for_rejoin = AsyncMock()

        await client.reconcile_game()

        self.assertEqual(waits, [10, 15])
        client.leave_for_rejoin.assert_awaited_once_with(title, CITY)
        transport.renew_game_endpoint.assert_awaited_once()
        transport.request.assert_awaited_once_with({"action": "snapshot", "zone_epoch": epoch, WORLD_START: True},
                                                   timeout=1)
        bridge.command.assert_awaited_once_with("native-resident-guest-join", scope, *visit, "31000",
                                               command_id=ANY, timeout=8)
        self.assertEqual(client.game_visit, visit)
        self.assertFalse(client.needs_travel)

    async def test_reserved_return_reopens_route_as_soon_as_the_stock_title_is_confirmed(self):
        session, epoch, scope = "a" * 32, "b" * 32, "c" * 32
        visit = session, epoch, CITY
        frame = dict(mode="idle", state="ready", map=MENU, save_scope=scope, sequence=40,
                     server_connection=False, remote_clients=0, **{NATIVE_RESIDENT_GUEST_STATUS: True})
        join_count = 0

        async def command(action, save, *arguments, **options):
            nonlocal frame, join_count
            self.assertEqual((action, save, arguments[:3]), ("native-resident-guest-join", scope, visit))
            join_count += 1
            frame = dict(frame, state="joining", mode="client", sequence=frame["sequence"] + 1)
            return frame

        async def wait_for(predicate, *, timeout):
            nonlocal frame
            self.assertFalse(predicate(frame))
            if join_count == 1:
                self.assertEqual(timeout, 10)
                title = dict(frame, state="ready", mode="idle", sequence=42)
                self.assertFalse(predicate(dict(title, sequence=41)))
                self.assertFalse(predicate(dict(title, save_scope="d" * 32)))
                self.assertTrue(predicate(title), "A confirmed title return should end the reserved wait")
                frame = title
            else:
                self.assertEqual(timeout, 12)
                frame = dict(frame, state="connected", mode="client", map=CITY, server_connection=True, sequence=44)
                self.assertTrue(predicate(frame))
            return frame

        bridge = SimpleNamespace(local_bridge=object(), resident_guest_lifecycle=True,
                                 resident_guest_native_status=True, process=SimpleNamespace(poll=lambda: None),
                                 snapshot=lambda: frame, command=command, wait_for=wait_for)
        transport = SimpleNamespace(address=("127.0.0.1", 31000), game_access=True, connected=False, session_end=None,
                                    renew_game_endpoint=AsyncMock(), request=AsyncMock(return_value={"ok": True}))
        client = Client(SimpleNamespace(event=Mock()), transport, {"character_id": scope, "native_zones": True},
                        bridge, allowed_maps=frozenset({CITY, BOROUGH}))
        client.host_session, client.zone_epoch, client.expected_zone = visit
        client.game_visit = session, "e" * 32, BOROUGH
        client.needs_travel = client.native_return_retry_allowed = True
        client.native_return_reservation = 7
        client.refresh_gameplay = AsyncMock()
        client.leave_for_rejoin = AsyncMock()

        await client.reconcile_game()

        requests = [entry.args[0] for entry in transport.request.await_args_list]
        self.assertEqual([request["action"] for request in requests], ["snapshot", "retry-native-return", "snapshot"])
        self.assertEqual(requests[1], {"action": "retry-native-return", "zone_epoch": epoch, "reservation": 7})
        self.assertEqual(client.game_visit, visit)
        self.assertEqual(join_count, 2)
        self.assertFalse(client.native_return_retry_allowed)
        self.assertFalse(client.needs_travel)

    async def test_cold_join_stops_after_three_title_returns_without_a_destination_frame(self):
        session, epoch, scope = "a" * 32, "b" * 32, "c" * 32
        character = "cccccccc-cccc-cccc-cccc-cccccccccccc"
        game = {"state": "ready", "mode": "idle", "map": MENU, "save_scope": scope, "remote_clients": 0,
                "server_connection": False, "sequence": 40, NATIVE_RESIDENT_GUEST_STATUS: True}

        async def command(action, *_args, **kwargs):
            nonlocal game
            self.assertEqual(action, "native-resident-guest-join")
            joining = dict(game, state="joining", mode="client", sequence=game["sequence"] + 1,
                           ack={"id": kwargs["command_id"], "result": "accepted", "message": "client travel requested"})
            game = dict(game, sequence=joining["sequence"] + 1)
            return joining

        async def wait_for(predicate, *, timeout):
            self.assertTrue(predicate(game))
            return game

        bridge = SimpleNamespace(local_bridge=object(), resident_guest_lifecycle=True, resident_guest_native_status=True,
                                 process=SimpleNamespace(poll=lambda: None), snapshot=lambda: game,
                                 command=AsyncMock(side_effect=command), wait_for=AsyncMock(side_effect=wait_for))
        transport = SimpleNamespace(address=("127.0.0.1", 31000), game_access=True, connected=False, session_end=None,
                                    reset_game_endpoint=Mock(), game_packets_sent=1, game_packets_received=1,
                                    game_local_datagrams=1, request=AsyncMock(return_value={"ok": False}))
        client = Client(SimpleNamespace(event=Mock(), status=Mock()), transport,
                        {"character_id": character, "native_zones": True}, bridge, allowed_maps=frozenset({CITY}))
        client.host_session, client.zone_epoch, client.expected_zone = session, epoch, CITY

        await client.open_game_link()
        for _ in range(2):
            await client.reconcile_game()
            self.assertFalse(client.stopping)
        with self.assertRaises(InitialEntryFailed):
            await client.reconcile_game()

        self.assertEqual(bridge.command.await_count, 3)
        self.assertTrue(client.stopping)
        self.assertEqual(client.session_stop_reason, native_session_exit.GUEST_INITIAL_ATTACHMENT_FAILED)
        self.assertIsNone(client.game_visit)
        self.assertEqual(client.last_game["save_scope"], scope)
        self.assertIsNone(transport.session_end)

    async def test_lost_native_departure_reply_preserves_the_completed_stock_return(self):
        scope = "c" * 32
        source = {"state": "connected", "mode": "client", "map": BOROUGH, "save_scope": scope,
                  "server_connection": True, "sequence": 40, NATIVE_RESIDENT_GUEST_STATUS: True}
        game = source

        async def command(*args, **options):
            nonlocal game
            nonce = options.get("command_id", "d" * 32)
            game = dict(source, state="ready", mode="idle", map=MENU, sequence=41,
                        server_connection=False, remote_clients=0,
                        ack={"id": nonce, "result": "accepted", "message": "leaving session"})
            raise LocalCommandReplyUnavailable("The native game did not return the departure reply")

        async def wait_for(condition, *, timeout, interval=None):
            self.assertFalse(condition(dict(game, save_scope="e" * 32)))
            self.assertTrue(condition(game))
            return game

        bridge = SimpleNamespace(local_bridge=object(), resident_guest_lifecycle=True,
            resident_guest_native_status=True, process=SimpleNamespace(poll=lambda: None),
            snapshot=lambda: game, command=AsyncMock(side_effect=command),
            wait_for=AsyncMock(side_effect=wait_for))
        client = Client(SimpleNamespace(event=Mock()), SimpleNamespace(address=("127.0.0.1", 31000)),
                        {"character_id": "cccccccc-cccc-cccc-cccc-cccccccccccc", "native_zones": True},
                        bridge, allowed_maps=frozenset({BOROUGH, CITY}))
        client.game_visit = "a" * 32, "b" * 32, BOROUGH
        client.source_fade = (client.game_visit, CITY, time.monotonic())

        await client.leave_for_rejoin(source, CITY)

        bridge.command.assert_awaited_once_with("native-resident-guest-return", scope, command_id=ANY, timeout=8)
        self.assertEqual(bridge.wait_for.await_count, 1)
        self.assertEqual(client.last_game, game)

    async def test_guest_return_waits_for_the_idle_stock_title_that_owns_the_return_scope(self):
        scope = "c" * 32
        source = {"state": "connected", "mode": "client", "map": BOROUGH, "save_scope": scope,
                  "server_connection": True, "sequence": 40, NATIVE_RESIDENT_GUEST_STATUS: True}

        for returned_scope in (scope, None):
            with self.subTest(returned_scope=returned_scope):
                receipt = {"sequence": 41, "save_scope": returned_scope}
                ready = dict(source, state="ready", mode="idle", map=MENU, sequence=43,
                             save_scope=returned_scope, server_connection=False, remote_clients=0)

                async def wait_for(predicate, *, timeout):
                    self.assertFalse(predicate(dict(ready, sequence=41)))
                    self.assertFalse(predicate(dict(ready, save_scope="d" * 32)))
                    self.assertFalse(predicate(dict(ready, mode="client", map=CITY)))
                    self.assertFalse(predicate(dict(ready, server_connection=True)))
                    self.assertTrue(predicate(ready))
                    return ready

                bridge = SimpleNamespace(local_bridge=object(), resident_guest_lifecycle=True,
                    resident_guest_native_status=True, command=AsyncMock(return_value=receipt),
                    wait_for=AsyncMock(side_effect=wait_for))
                client = Client(SimpleNamespace(event=Mock()), SimpleNamespace(address=("127.0.0.1", 31000)),
                                {"character_id": scope, "native_zones": True},
                                bridge, allowed_maps=frozenset({BOROUGH, CITY}))
                client.game_visit = "a" * 32, "b" * 32, BOROUGH
                await client.leave_for_rejoin(source)
                bridge.command.assert_awaited_once()
                self.assertIs(client.last_game, ready)

    def test_native_join_distinguishes_an_unreadable_reply_from_a_refusal(self):
        nonce, scope = "a" * 32, "b" * 32
        action = "native-resident-guest-join"
        fields = (nonce, action, scope)
        header = f"native-resident-guest-reply\t1\t{nonce}\t{action}\t42\t"
        for invalid in ("truncated", header + f"accepted\t{'c' * 32}\tclient travel requested\n"):
            with self.assertRaises(LocalCommandReplyUnavailable):
                Bridge._local_resident_lifecycle_reply(invalid, fields)
        with self.assertRaisesRegex(RuntimeError, "The stock guest travel request was refused") as refused:
            Bridge._local_resident_lifecycle_reply(
                header + f"error\t{scope}\tThe stock guest travel request was refused\n", fields)
        self.assertNotIsInstance(refused.exception, LocalCommandReplyUnavailable)

    async def test_reconnect_rejoins_an_expired_lease_even_with_a_stale_connected_frame(self):
        session, epoch, scope = "a" * 32, "b" * 32, "c" * 32
        character = "cccccccc-cccc-cccc-cccc-cccccccccccc"
        visit = session, epoch, CITY
        invite = {"character_id": character, "guest_id": "guest", "credential": "pass",
                  "game_build": "build", "host": "127.0.0.1", "port": 28018,
                  "certificate": "pinned", "native_zones": True}
        for resumed in (True, False):
            with self.subTest(resumed=resumed):
                game = {"state": "connected", "map": CITY, "mode": "client", "save_scope": scope,
                        "sequence": 10, "server_connection": True, NATIVE_RESIDENT_GUEST_STATUS: True}

                async def command(action, *_, **options):
                    if action == "native-resident-guest-return":
                        game.update(state="ready", map=MENU, mode="idle", sequence=12,
                                    server_connection=False, remote_clients=0)
                        return {"sequence": 11, "save_scope": scope}
                    self.assertEqual(action, "native-resident-guest-join")
                    game.update(state="connected", map=CITY, mode="client", sequence=14, server_connection=True)
                    return dict(game, sequence=game["sequence"] - 1)

                async def wait_for(condition, *, timeout):
                    self.assertTrue(condition(game))
                    return dict(game)

                bridge = SimpleNamespace(
                    local_bridge=object(), resident_guest_lifecycle=True, resident_guest_native_status=True,
                    process=SimpleNamespace(poll=lambda: None), snapshot=lambda: dict(game),
                    command=AsyncMock(side_effect=command), wait_for=AsyncMock(side_effect=wait_for),
                    wake_guest_update=Mock(),
                )
                response = {"accepted": True, "resumed": resumed, "character_id": character,
                            "session_id": session, "zone_epoch": epoch, "zone": CITY}

                async def admit(*_, **_options):
                    self.assertFalse(transport.connected)
                    transport.connected = transport.game_access = True
                    return response

                transport = SimpleNamespace(
                    address=("127.0.0.1", 31000), game_access=False, connected=False, session_end=None,
                    runtime_id=None, connect=AsyncMock(side_effect=admit), reset_game_endpoint=Mock(),
                    request=AsyncMock(return_value={"ok": False}),
                )
                client = Client(SimpleNamespace(event=Mock()), transport, invite, bridge,
                                allowed_maps=frozenset({CITY}))
                client.host_session, client.zone_epoch, client.expected_zone = client.game_visit = visit
                client.last_game, client.needs_travel = dict(game), not resumed
                if not resumed:
                    client.pending_game_join = visit, game["sequence"] - 1, None

                self.assertEqual(await client.recover(), response)

                commands = [request.args for request in bridge.command.await_args_list]
                self.assertEqual(commands, [] if resumed else [
                    ("native-resident-guest-return", scope),
                    ("native-resident-guest-join", scope, *visit, "31000"),
                ])
                self.assertEqual(client.game_visit, visit)
                self.assertFalse(client.needs_travel)
                self.assertEqual(client.last_game["sequence"], 10 if resumed else 14)

    async def test_late_stock_connection_finishes_the_original_join_without_returning_to_title(self):
        session, epoch, scope = "a" * 32, "b" * 32, "c" * 32
        visit = session, epoch, CITY
        character = "cccccccc-cccc-cccc-cccc-cccccccccccc"
        joining = {"state": "joining", "mode": "client", "map": MENU, "save_scope": scope,
                   "server_connection": False, "sequence": 41, NATIVE_RESIDENT_GUEST_STATUS: True}
        connected = dict(joining, state="connected", map=CITY, sequence=42, server_connection=True)

        for ready_at_timeout in (True, False):
            with self.subTest(ready_at_timeout=ready_at_timeout):
                game = joining

                async def wait_for(condition, *, timeout):
                    nonlocal game
                    self.assertFalse(condition(joining))
                    if ready_at_timeout:
                        game = connected
                    raise TimeoutError

                command = AsyncMock(return_value=joining)
                bridge = SimpleNamespace(local_bridge=object(), resident_guest_lifecycle=True,
                                         resident_guest_native_status=True, process=SimpleNamespace(poll=lambda: None),
                                         snapshot=lambda: game, command=command, wait_for=AsyncMock(side_effect=wait_for))
                transport = SimpleNamespace(address=("127.0.0.1", 31000), game_access=True, connected=False,
                                            session_end=None, reset_game_endpoint=Mock(), game_packets_sent=2,
                                            game_packets_received=1, game_local_datagrams=2,
                                            request=AsyncMock(return_value={"ok": False}))
                client = Client(SimpleNamespace(event=Mock(), status=Mock()), transport,
                                {"character_id": character, "native_zones": True},
                                bridge, allowed_maps=frozenset({CITY}))
                client.host_session, client.zone_epoch, client.expected_zone = visit
                if ready_at_timeout:
                    await client.open_game_link()
                else:
                    with self.assertRaises(TimeoutError):
                        await client.open_game_link()
                    for stale in (
                        dict(connected, sequence=joining["sequence"]),
                        dict(connected, save_scope="d" * 32),
                        dict(connected, server_connection=False),
                    ):
                        self.assertFalse(client._finish_pending_game_join(visit, stale))
                    self.assertFalse(client._finish_pending_game_join((session, "e" * 32, CITY), connected))
                    game = connected
                    await client.reconcile_game()

                command.assert_awaited_once_with("native-resident-guest-join", scope, *visit, "31000",
                                                 command_id=ANY, timeout=8)
                self.assertEqual(client.game_visit, visit)
                self.assertEqual(client.last_game, connected)
                self.assertFalse(client.needs_travel)

    async def test_join_with_stock_traffic_waits_once_for_the_original_arrival(self):
        session, epoch, scope = "a" * 32, "b" * 32, "c" * 32
        visit = session, epoch, CITY
        joining = dict(state="joining", mode="client", map=MENU, save_scope=scope,
                       server_connection=False, sequence=41, **{NATIVE_RESIDENT_GUEST_STATUS: True})
        arrived = dict(joining, state="connected", map=CITY, sequence=43, server_connection=True)

        for delayed_frame, received, complete, expected_waits in (
            (dict(joining, sequence=42), 1, True, [18, 15]),
            (dict(joining, sequence=42), 1, False, [18, 15]),
            (dict(joining, sequence=42), 0, False, [18]),
            (dict(joining, sequence=42, save_scope="d" * 32), 1, False, [18]),
            (joining, 1, False, [18]),
        ):
            with self.subTest(delayed_frame=delayed_frame, received=received, complete=complete):
                frame = joining
                waits = []

                async def wait_for(predicate, *, timeout):
                    nonlocal frame
                    waits.append(timeout)
                    if len(waits) == 1:
                        frame = delayed_frame
                        self.assertFalse(predicate(frame))
                        raise TimeoutError
                    if complete:
                        frame = arrived
                        self.assertTrue(predicate(frame))
                        return frame
                    raise TimeoutError

                bridge = SimpleNamespace(
                    local_bridge=object(), resident_guest_lifecycle=True, resident_guest_native_status=True,
                    process=SimpleNamespace(poll=lambda: None), snapshot=lambda: frame,
                    command=AsyncMock(return_value=joining), wait_for=AsyncMock(side_effect=wait_for),
                )
                transport = SimpleNamespace(
                    address=("127.0.0.1", 31000), game_access=True, connected=False, session_end=None,
                    reset_game_endpoint=Mock(), game_packets_sent=2, game_packets_received=received,
                    game_local_datagrams=2,
                )
                client = Client(SimpleNamespace(event=Mock(), status=Mock()), transport,
                                {"character_id": scope, "native_zones": True}, bridge, allowed_maps=frozenset({CITY}))
                client.host_session, client.zone_epoch, client.expected_zone = visit
                if complete:
                    await client.open_game_link()
                    self.assertEqual(client.game_visit, visit)
                    self.assertFalse(client.needs_travel)
                else:
                    with self.assertRaises(TimeoutError):
                        await client.open_game_link()
                self.assertEqual(waits, expected_waits)
                self.assertEqual(client.pending_game_join, None if complete else (visit, 41, None))
                bridge.command.assert_awaited_once_with("native-resident-guest-join", scope, *visit, "31000",
                                                        command_id=ANY, timeout=8)
                transport.reset_game_endpoint.assert_called_once()

    async def test_confirmed_stock_title_return_finishes_the_wait_for_the_exact_attempt(self):
        session, epoch, scope = "a" * 32, "b" * 32, "c" * 32
        visit = session, epoch, CITY
        joining = {"state": "joining", "mode": "client", "map": MENU, "save_scope": scope,
                   "server_connection": False, "remote_clients": 0, "sequence": 41,
                   NATIVE_RESIDENT_GUEST_STATUS: True}
        for at_deadline, mode, phase in ((False, "client", "disconnected"), (True, "idle", "ready")):
            with self.subTest(at_deadline=at_deadline, mode=mode, phase=phase):
                title = dict(joining, mode=mode, state=phase, sequence=42)
                control = SimpleNamespace(event=Mock())
                bridge = SimpleNamespace(
                    process=SimpleNamespace(poll=lambda: None), snapshot=lambda: title,
                    wait_for=AsyncMock(),
                )
                transport = SimpleNamespace(address=("127.0.0.1", 31000), game_access=True,
                                            connected=False, session_end=None)
                client = Client(control, transport, {"character_id": scope, "native_zones": True},
                                bridge, allowed_maps=frozenset({CITY}))
                client.host_session, client.zone_epoch, client.expected_zone = visit
                client.pending_game_join = visit, joining["sequence"], None
                client.last_game, client.needs_travel = joining, True

                async def wait_for(predicate, *, timeout):
                    self.assertFalse(predicate(joining))
                    for ignored in (dict(title, sequence=41), dict(title, save_scope="d" * 32),
                                    dict(title, server_connection=True), dict(title, remote_clients=1),
                                    dict(title, state="leaving", mode="client"), dict(title, map=CITY),
                                    dict(title, **{NATIVE_RESIDENT_GUEST_STATUS: False}),
                                    dict(joining, state="connected", map=CITY, server_connection=True,
                                         save_scope="d" * 32, sequence=42)):
                        self.assertFalse(predicate(ignored))
                    if at_deadline:
                        raise TimeoutError
                    self.assertTrue(predicate(title))
                    return title

                bridge.wait_for.side_effect = wait_for
                await client.wait_game_link(18, visit=visit, after_sequence=joining["sequence"])

                self.assertEqual(client.last_game, title)
                self.assertTrue(client.needs_travel)
                self.assertEqual(client.pending_game_join, (visit, joining["sequence"], None))
                self.assertIsNone(client.game_visit)
                control.event.assert_called_once_with("native_guest_join_returned_to_title",
                                                      zone_epoch=epoch, map=CITY)

    async def test_first_native_join_renews_the_endpoint_once_only_without_game_traffic(self):
        session, epoch, scope = "a" * 32, "b" * 32, "c" * 32
        visit = session, epoch, CITY
        for result in ("success", "traffic", "scope_changed", "second_timeout"):
            with self.subTest(result=result):
                game = {"state": "ready", "mode": "idle", "map": MENU, "save_scope": scope,
                        "server_connection": False, "remote_clients": 0, "sequence": 40,
                        NATIVE_RESIDENT_GUEST_STATUS: True}
                transport = SimpleNamespace(
                    address=("127.0.0.1", 31000), game_access=True, connected=False, session_end=None,
                    reset_game_endpoint=Mock(), request=AsyncMock(return_value={"ok": False}),
                    game_packets_sent=0, game_packets_received=0, game_local_datagrams=0,
                )

                async def renew():
                    transport.address = ("127.0.0.1", 31001)

                async def command(action, scope_arg, *args, command_id, timeout):
                    self.assertEqual(scope_arg, scope)
                    sequence = game["sequence"] + 1
                    if action == "native-resident-guest-return":
                        game.update(state="ready", mode="idle", sequence=sequence, server_connection=False)
                        return dict(game)
                    self.assertEqual(action, "native-resident-guest-join")
                    joined = result == "success" and args[-1] == "31001"
                    game.update(state="connected" if joined else "joining", mode="client",
                                map=CITY if joined else MENU, sequence=sequence + int(joined),
                                server_connection=joined,
                                ack={"id": command_id, "result": "accepted", "message": "client travel requested"})
                    if result == "traffic":
                        transport.game_packets_received = 1
                    return dict(game, sequence=sequence)

                async def wait_for(predicate, *, timeout):
                    if predicate(game):
                        return dict(game)
                    raise TimeoutError

                transport.renew_game_endpoint = AsyncMock(side_effect=renew)
                bridge = SimpleNamespace(
                    local_bridge=object(), resident_guest_lifecycle=True, resident_guest_native_status=True,
                    process=SimpleNamespace(poll=lambda: None), snapshot=lambda: dict(game),
                    command=AsyncMock(side_effect=command), wait_for=wait_for, wake_guest_update=Mock(),
                )
                control = SimpleNamespace(event=Mock(), status=Mock())
                client = Client(control, transport, {"character_id": scope, "native_zones": True},
                                bridge, allowed_maps=frozenset({CITY}))
                client.host_session, client.zone_epoch, client.expected_zone = visit

                async def snapshot(_request, *, timeout):
                    if result == "scope_changed":
                        game.update(save_scope="d" * 32)
                    return {"ok": True, "gameplay": {}, "zone": CITY, "zone_epoch": epoch}

                transport.request.side_effect = snapshot
                client.next_snapshot = float("inf")
                if result == "success":
                    await client.open_game_link()
                    self.assertEqual(client.game_visit, visit)
                    self.assertFalse(client.needs_travel)
                else:
                    with self.assertRaises(TimeoutError):
                        await client.open_game_link()

                calls = [call.args for call in bridge.command.await_args_list]
                expected = [("native-resident-guest-join", scope, *visit, "31000")]
                if result in ("success", "second_timeout"):
                    transport.renew_game_endpoint.assert_awaited_once_with()
                    join_request = bridge.command.await_args_list[0].kwargs["command_id"]
                    expected += [("native-resident-guest-return", scope, join_request),
                                 ("native-resident-guest-join", scope, *visit, "31001")]
                else:
                    transport.renew_game_endpoint.assert_not_awaited()
                self.assertEqual(calls, expected)
                events = [call.args[0] for call in control.event.call_args_list]
                self.assertEqual(events.count("native_zone_empty_join_retry"),
                                 int(result in ("success", "second_timeout")))

    async def test_lost_join_reply_recovers_original_native_acknowledgement(self):
        session, epoch, scope = "a" * 32, "b" * 32, "c" * 32
        visit = session, epoch, CITY
        character = "cccccccc-cccc-cccc-cccc-cccccccccccc"
        title = {"state": "ready", "mode": "idle", "map": MENU, "save_scope": scope,
                 "server_connection": False, "sequence": 40, NATIVE_RESIDENT_GUEST_STATUS: True}
        for error in (TimeoutError, LocalCommandReplyUnavailable):
            with self.subTest(error=error):
                game = title
                reads = 0

                async def command(*args, **options):
                    nonlocal game
                    nonce = options.get("command_id", "d" * 32)
                    game = dict(title, state="joining", mode="client", sequence=41,
                                ack={"id": nonce, "result": "accepted", "message": "client travel requested"})
                    raise error("The native game did not return the join reply")

                async def wait_for(condition, *, timeout, interval=None):
                    nonlocal game, reads
                    reads += 1
                    if reads == 1:
                        self.assertFalse(condition(dict(game, save_scope="e" * 32)))
                        self.assertFalse(condition(dict(game, ack={**game["ack"], "id": "f" * 32})))
                    else:
                        game = dict(game, state="connected", map=CITY, sequence=42, server_connection=True)
                    self.assertTrue(condition(game))
                    return game

                bridge = SimpleNamespace(local_bridge=object(), resident_guest_lifecycle=True,
                    resident_guest_native_status=True, process=SimpleNamespace(poll=lambda: None),
                    snapshot=lambda: game, command=AsyncMock(side_effect=command),
                    wait_for=AsyncMock(side_effect=wait_for))
                transport = SimpleNamespace(address=("127.0.0.1", 31000), game_access=True, connected=False,
                                            session_end=None, reset_game_endpoint=Mock(),
                                            request=AsyncMock(return_value={"ok": False}))
                client = Client(SimpleNamespace(event=Mock(), status=Mock()), transport,
                                {"character_id": character, "native_zones": True}, bridge, allowed_maps=frozenset({CITY}))
                client.host_session, client.zone_epoch, client.expected_zone = visit

                await client.open_game_link()

                self.assertEqual(bridge.command.await_count, 1)
                self.assertEqual(bridge.command.await_args.args,
                                 ("native-resident-guest-join", scope, *visit, "31000"))
                self.assertRegex(bridge.command.await_args.kwargs["command_id"], "^[0-9a-f]{32}$")
                self.assertEqual(reads, 2)
                self.assertEqual(client.game_visit, visit)
                self.assertFalse(client.needs_travel)

    async def test_active_join_follows_a_new_visit_and_ignores_the_old_connection(self):
        session, epoch, successor = "a" * 32, "b" * 32, "c" * 32
        joining = {"state": "joining", "map": MENU, "sequence": 50}
        stale_connected = {"state": "connected", "map": CITY, "sequence": 49}
        late_connected = dict(stale_connected, sequence=51)
        snapshot = {"ok": True, "gameplay": {}, "zone_epoch": successor, "zone": BOROUGH}
        bridge = SimpleNamespace(snapshot=lambda: joining, wait_for=AsyncMock(), wake_guest_update=Mock())
        transport = SimpleNamespace(address=("127.0.0.1", 31000), connected=True, game_access=True,
                                    session_end=None, request=AsyncMock(return_value=snapshot))
        client = Client(SimpleNamespace(event=Mock()), transport, {"character_id": "guest"}, bridge)
        self.addAsyncCleanup(client.cancel_gameplay_snapshot)
        client.host_session, client.zone_epoch, client.expected_zone = session, epoch, CITY
        client.last_game, client.needs_travel = joining, True

        async def wait_for_world(condition, *, timeout):
            self.assertFalse(condition(stale_connected))
            async with asyncio.timeout(1):
                while not condition(joining):
                    await asyncio.sleep(.01)
            return late_connected

        bridge.wait_for.side_effect = wait_for_world
        await client.wait_game_link(18, visit=(session, epoch, CITY), after_sequence=50)

        transport.request.assert_awaited_once_with(BASELINE_REQUEST, timeout=2)
        self.assertEqual((client.zone_epoch, client.expected_zone), (successor, BOROUGH))
        self.assertIs(client.last_game, joining)
        self.assertTrue(client.needs_travel)
        self.assertIsNone(client.game_visit)
        client.control.event.assert_called_once_with("zone_rejoin_requested", zone_epoch=successor)

    async def test_absent_game_frames_do_not_keep_a_superseded_join_waiting(self):
        session, epoch, successor = "a" * 32, "b" * 32, "c" * 32
        visit = session, epoch, CITY
        for host_ended in (False, True):
            with self.subTest(host_ended=host_ended):
                waiting, cancelled = asyncio.Event(), asyncio.Event()

                async def wait_for(predicate, *, timeout):
                    waiting.set()
                    try:
                        await asyncio.Future()
                    finally:
                        cancelled.set()

                async def observe_host(*, project, wait):
                    await waiting.wait()
                    if host_ended:
                        transport.session_end = (session, 21)
                    else:
                        client.zone_epoch, client.expected_zone = successor, BOROUGH

                bridge = SimpleNamespace(snapshot=lambda: None, wait_for=wait_for)
                transport = SimpleNamespace(address=("127.0.0.1", 31000), game_access=True, connected=True,
                                            session_end=None)
                client = Client(SimpleNamespace(event=Mock()), transport, {"character_id": "guest"}, bridge)
                client.host_session, client.zone_epoch, client.expected_zone = visit
                client.needs_travel = True
                client.refresh_gameplay = observe_host

                await asyncio.wait_for(client.wait_game_link(18, visit=visit), timeout=.6)

                self.assertTrue(cancelled.is_set())
                self.assertIsNone(client.game_visit)
                self.assertTrue(client.needs_travel)
                self.assertEqual(client.stopping, host_ended)

    async def test_host_end_during_world_start_request_prevents_unreal_join(self):
        session, epoch, scope = "a" * 32, "b" * 32, "c" * 32
        title = {"state": "ready", "map": MENU, "save_scope": scope}
        bridge = SimpleNamespace(local_bridge=object(), snapshot=lambda: title, command=AsyncMock(),
                                 wait_for=AsyncMock(return_value={"state": "connected", "map": CITY}))
        transport = SimpleNamespace(address=("127.0.0.1", 31000), game_access=True, session_end=None,
                                    reset_game_endpoint=Mock(), request=AsyncMock())
        client = Client(SimpleNamespace(event=Mock()), transport,
                        {"character_id": "cccccccc-cccc-cccc-cccc-cccccccccccc", "native_zones": True},
                        bridge, allowed_maps=frozenset({CITY}))
        client.host_session, client.zone_epoch, client.expected_zone = client.game_visit = (session, epoch, CITY)

        def end_after_snapshot(*args, **kwargs):
            transport.session_end = (session, 17)
            return {"ok": False}

        transport.request.side_effect = end_after_snapshot
        await client.open_game_link()

        transport.request.assert_awaited_once()
        self.assertTrue(client.stopping)
        bridge.command.assert_not_awaited()
        bridge.wait_for.assert_not_awaited()

    async def test_host_end_stops_waiting_for_the_world_while_native_join_is_pending(self):
        session, epoch, scope = "a" * 32, "b" * 32, "c" * 32
        joining = {"state": "joining", "map": MENU, "save_scope": scope}
        bridge = SimpleNamespace(local_bridge=object(), snapshot=lambda: joining, wait_for=AsyncMock())
        transport = SimpleNamespace(address=("127.0.0.1", 31000), game_access=True, session_end=None)
        client = Client(SimpleNamespace(event=Mock()), transport,
                        {"character_id": "cccccccc-cccc-cccc-cccc-cccccccccccc", "native_zones": True}, bridge)
        client.host_session, client.zone_epoch, client.expected_zone = client.game_visit = (session, epoch, CITY)
        client.last_game = joining
        client.needs_travel = True

        def observe_joining(condition, *, timeout):
            transport.session_end = ("d" * 32, 17)
            self.assertFalse(condition(joining))
            transport.session_end = (session, 17)
            self.assertTrue(condition(joining))
            return joining

        bridge.wait_for.side_effect = observe_joining
        await client.wait_game_link(18)

        self.assertTrue(client.stopping)
        self.assertTrue(client.needs_travel)
        self.assertIs(client.last_game, joining)
        client.control.event.assert_called_once_with("host_session_ended", revision=17)

    async def test_resident_rejoin_rechecks_save_scope_after_requesting_world_start(self):
        session, visit, scope = "a" * 32, "b" * 32, "c" * 32
        character = "cccccccc-cccc-cccc-cccc-cccccccccccc"
        game = {"state": "ready", "map": MENU, "save_scope": scope}
        bridge = SimpleNamespace(local_bridge=object(), snapshot=lambda: dict(game),
                                 command=AsyncMock(return_value={"state": "joining"}),
                                 wait_for=AsyncMock(return_value={"state": "connected", "map": CITY}))

        async def change_scope(*args, **kwargs):
            game["save_scope"] = None
            return {"ok": False}

        transport = SimpleNamespace(address=("127.0.0.1", 31000), game_access=True, session_end=None,
                                    reset_game_endpoint=Mock(), request=AsyncMock(side_effect=change_scope))
        client = Client(SimpleNamespace(event=Mock()), transport, {"character_id": character, "native_zones": True},
                        bridge, allowed_maps=frozenset({CITY}))
        client.host_session, client.zone_epoch, client.expected_zone = client.game_visit = (session, visit, CITY)

        with self.assertRaisesRegex(RuntimeError, "private guest save scope changed"):
            await client.open_game_link()
        transport.request.assert_awaited_once()
        bridge.command.assert_not_awaited()
        bridge.wait_for.assert_not_awaited()

    async def test_embedded_join_uses_only_a_matching_authenticated_destination_time(self):
        session, visit, scope = "a" * 32, "b" * 32, "c" * 32
        character = "cccccccc-cccc-cccc-cccc-cccccccccccc"
        game = {"state": "ready", "map": MENU, "save_scope": scope}
        bridge = SimpleNamespace(local_bridge=object(), snapshot=lambda: game,
                                 command=AsyncMock(return_value={"state": "joining"}),
                                 wait_for=AsyncMock(return_value={"state": "connected", "map": CITY}))
        startup = {"session": session, "epoch": visit, "map": CITY, "seed": -123, "milliseconds": 113312523}
        old_snapshot = {"ok": True, "travel_in_progress": False, "zone_epoch": visit, "zone": CITY,
                        "gameplay": {"host_world": {"native_scene": {
                            "active_map": CITY, "instance_seed": -123.0, "game_seconds": 113312.523,
                        }}}}
        reply = {**old_snapshot, WORLD_START: startup}
        transport = SimpleNamespace(address=("127.0.0.1", 31000), game_access=True, session_end=None,
                                    reset_game_endpoint=Mock(), request=AsyncMock(return_value=reply))
        client = Client(SimpleNamespace(event=Mock()), transport, {"character_id": character, "native_zones": True},
                        bridge, allowed_maps=frozenset({CITY, BOROUGH}))
        client.host_session, client.zone_epoch, client.expected_zone = session, visit, CITY
        expected = ("join", "127.0.0.1:31000", session, visit, CITY)

        await client.open_game_link()
        bridge.command.assert_awaited_once_with(*expected, "-123", "113312523")
        transport.request.assert_awaited_once_with({"action": "snapshot", "zone_epoch": visit, WORLD_START: True},
                                                   timeout=1)

        for seed, argument in ((217526, "217526"), (None, "-"), (-2147483648, "-2147483648")):
            bridge.command.reset_mock()
            transport.request.return_value = {**reply, WORLD_START: {**startup, "static_world_seed": seed}}
            await client.open_game_link()
            bridge.command.assert_awaited_once_with(*expected, "-123", "113312523", argument)

        invalid = (old_snapshot, {**reply, WORLD_START: {**startup, "static_world_seed": True}},
                   {**reply, WORLD_START: {**startup, "static_world_seed": 2147483648}}, {"ok": False, "error": "unknown_action"},
                   {**reply, "zone_epoch": "d" * 32}, {**reply, "zone": BOROUGH}, {**reply, "travel_in_progress": True},
                   {**reply, WORLD_START: {**startup, "session": "d" * 32}},
                   {**reply, WORLD_START: {**startup, "epoch": "d" * 32}},
                   {**reply, WORLD_START: {**startup, "map": BOROUGH}})
        for response in invalid:
            with self.subTest(response=response):
                bridge.command.reset_mock()
                transport.request.return_value = response
                await client.open_game_link()
                bridge.command.assert_awaited_once_with(*expected)

        bridge.command.reset_mock()
        transport.request.reset_mock()
        game["save_scope"] = "e" * 32
        with self.assertRaisesRegex(RuntimeError, "private guest save scope changed"):
            await client.open_game_link()
        transport.request.assert_not_awaited()
        bridge.command.assert_not_awaited()

    @staticmethod
    def world_start_host(host_type=Host):
        host = object.__new__(host_type)
        host.stopping = host.transitioning = host.native_checkpoint_unsafe = host.native_guest = False
        host.native_zones = True
        host.zone_epoch = "b" * 32
        host.allowed_maps = {CITY}
        host.last_seen = time.monotonic()
        host.last_game = {"state": "hosting", "map": CITY, "server_connection": False,
                          "native_scene": {"active_map": CITY, "instance_seed": -123.0, "game_seconds": 113312.523}}
        host.control = SimpleNamespace(generation="a" * 32)
        host.map_preflight = host.relay = host.prop_carry_bridge = None
        host.roles = Mock(return_value={"guest": "guest-character"})
        host.party = {}
        host.prepared_guest_leaves, host.confirmed_guest_leaves = {}, set()
        host.public_gameplay = Mock(side_effect=lambda **_: {"native_quests": {"example": {"step": 1}}})
        host.crate_publication = SimpleNamespace(observe=Mock(return_value=0))
        host.gameplay_snapshots = gameplay_snapshot.HostSnapshots()
        return host

    def test_host_omits_world_start_from_a_stale_scene_for_the_same_authenticated_visit(self):
        host = self.world_start_host()
        host.authenticated_guest = Mock(return_value=("guest", "guest-character"))
        session, visit, game = host.control.generation, host.zone_epoch, host.last_game
        host.last_seen -= 10
        query = {"action": "snapshot", "zone_epoch": visit, WORLD_START: True}
        self.assertNotIn(WORLD_START, Host.guest_request(host, "authenticated-guest", query))
        host.last_seen = time.monotonic()
        self.assertEqual(Host.guest_request(host, "authenticated-guest", query)[WORLD_START],
                         {"session": session, "epoch": visit, "map": CITY, "seed": -123, "milliseconds": 113312523})
        self.assertNotIn(WORLD_START, Host.guest_request(host, "authenticated-guest", {"action": "snapshot"}))
        game["static_world_seed"] = {"map": CITY, "value": -56}
        self.assertEqual(Host.guest_request(host, "authenticated-guest", query)[WORLD_START]["static_world_seed"], -56)
        game["static_world_seed"]["value"] = None
        self.assertIsNone(Host.guest_request(host, "authenticated-guest", query)[WORLD_START]["static_world_seed"])
        game["static_world_seed"]["map"] = BOROUGH
        self.assertNotIn("static_world_seed", Host.guest_request(host, "authenticated-guest", query)[WORLD_START])

    def test_clock_only_request_skips_gameplay_without_replacing_a_snapshot_base(self):
        host = self.world_start_host()
        host.authenticated_guest = Mock(return_value=("guest", "guest-character"))
        initial = host.guest_request("peer", {"action": "snapshot", gameplay_snapshot.BASE: ""})
        self.assertIn("native_quests", initial["gameplay"])
        host.public_gameplay.reset_mock()

        query = {"action": "snapshot", "zone_epoch": host.zone_epoch, WORLD_START: True}
        # A stock join retry uses the same narrow response as the first attempt.
        for _ in range(2):
            reply = host.guest_request("peer", query)
            self.assertEqual((reply["zone"], reply["zone_epoch"], reply["travel_in_progress"]),
                             (CITY, host.zone_epoch, False))
            self.assertEqual(reply[WORLD_START]["milliseconds"], 113312523)
            self.assertNotIn("gameplay", reply)
            self.assertNotIn(gameplay_snapshot.REVISION, reply)
        host.public_gameplay.assert_not_called()

        base = initial[gameplay_snapshot.REVISION]
        delta = host.guest_request("peer", {"action": "snapshot", gameplay_snapshot.BASE: base})
        self.assertEqual(delta[gameplay_snapshot.BASE], base)
        self.assertEqual(delta[gameplay_snapshot.DELTA], {"changed": {}, "removed": []})

        mixed = host.guest_request("peer", {**query, gameplay_snapshot.BASE: base})
        self.assertIn("native_quests", mixed["gameplay"])
        self.assertIn(WORLD_START, mixed)
        self.assertNotIn(gameplay_snapshot.REVISION, mixed)
        self.assertEqual(host.guest_request("peer", {**query, "unknown": True}),
                         {"ok": False, "error": "action_unavailable"})

        host.transitioning = True
        host._resident_travel_source = ("d" * 32, BOROUGH)
        host.public_gameplay.reset_mock()
        fenced = host.guest_request("peer", query)
        self.assertEqual((fenced["zone"], fenced["zone_epoch"], fenced["travel_in_progress"]),
                         (BOROUGH, "d" * 32, True))
        self.assertNotIn(WORLD_START, fenced)
        host.public_gameplay.assert_not_called()

        host.authenticated_guest.return_value = None
        self.assertEqual(host.guest_request("peer", query), {"ok": False, "error": "guest_not_active"})

    def test_clock_only_request_keeps_multi_host_return_reservations(self):
        host = self.world_start_host(MultiHost)
        guest = SimpleNamespace(character_id="guest-character", role="guest2", disconnected_at=None, binding=None)
        host.members = {"peer": guest}
        host.returning_guests = ["peer"]
        host.party = {"wipe": None, "pending_spawns": {}}
        host.enrollment = SimpleNamespace(pending=SimpleNamespace(guest_id="other", id=4))
        host.return_waiting, host.handshake_census_floor = 7, None
        query = {"action": "snapshot", "zone_epoch": host.zone_epoch, WORLD_START: True}

        blocked = host.guest_request("peer", query)
        self.assertTrue(blocked["travel_in_progress"])
        self.assertNotIn(WORLD_START, blocked)
        self.assertNotIn("native_return_reservation", blocked)

        host.enrollment.pending = SimpleNamespace(guest_id="peer", id=7)
        allowed = host.guest_request("peer", query)
        self.assertFalse(allowed["travel_in_progress"])
        self.assertEqual((allowed["viewer_role"], allowed["native_return_reservation"],
                          allowed["native_return_retry_allowed"]), ("guest2", 7, True))
        self.assertIn(WORLD_START, allowed)

        host.handshake_census_floor = host.last_game["sequence"] = 10
        waiting = host.guest_request("peer", query)
        self.assertTrue(waiting["travel_in_progress"])
        self.assertNotIn(WORLD_START, waiting)
        host.public_gameplay.assert_not_called()

    async def test_client_zone_change_recovers_zero_packet_attempt_at_fresh_local_port(self):
        game = {"map": BOROUGH, "state": "connected", "mode": "client", "server_connection": True,
                "remote_clients": 0, "sequence": 1}
        commands = []
        address = "127.0.0.1"
        transport = SimpleNamespace(
            address=(address, 31000), connected=True, game_access=True,
            game_packets_sent=0, game_packets_received=0, game_local_datagrams=0,
            request=AsyncMock(return_value={"ok": True, "gameplay": {}, "zone_epoch": "city-epoch", "zone": CITY}),
            reset_game_endpoint=Mock(), session_end=None,
        )

        async def renew():
            transport.address = (address, 31001)

        transport.renew_game_endpoint = AsyncMock(side_effect=renew)

        async def command(*args):
            commands.append(args)
            action = args[0]
            acknowledged = game["sequence"] + 1
            if action == "leave":
                game.update(map=MENU, state="ready", mode="idle", server_connection=False, sequence=acknowledged + 1)
            else:
                joined = args[1] == f"{address}:31001"
                game.update(map=CITY if joined else MENU, state="connected" if joined else "joining", mode="client",
                            server_connection=joined, sequence=acknowledged + 1,
                            ack={"result": "accepted", "message": "client travel requested"})
            return dict(game, sequence=acknowledged)

        async def wait_for(predicate, *, timeout):
            if not predicate(game):
                raise TimeoutError
            return dict(game)

        control = SimpleNamespace(event=Mock())
        bridge = SimpleNamespace(snapshot=lambda: dict(game), command=command, wait_for=wait_for,
                                 process=SimpleNamespace(poll=lambda: None), local_bridge=None, wake_guest_update=Mock())
        client = Client(control, transport, {"character_id": "exact-guest"}, bridge, allowed_maps=frozenset({CITY, BOROUGH}))
        client.host_session, client.zone_epoch, client.expected_zone = "same-session", "borough-epoch", BOROUGH
        client.next_projection = float("inf")
        await client.refresh_gameplay()
        # A real join's 18-second timeout leaves the next control snapshot eligible.
        client.next_snapshot = 0
        await client.reconcile_game()
        self.assertEqual(commands, [("leave",), ("join", f"{address}:31000"),
                                    ("leave",), ("join", f"{address}:31001")])
        self.assertEqual((client.host_session, client.zone_epoch, client.last_game["map"], client.needs_travel),
                         ("same-session", "city-epoch", CITY, False))
        transport.renew_game_endpoint.assert_awaited_once_with()
        self.assertTrue(all(call.args == (BASELINE_REQUEST,) for call in transport.request.await_args_list))
        names = [call.args[0] for call in control.event.call_args_list]
        self.assertEqual(names, ["zone_rejoin_requested", "native_game_join_timeout", "native_zone_empty_join_retry"])
        self.assertTrue(control.event.call_args_list[1].kwargs["retain_fault"])

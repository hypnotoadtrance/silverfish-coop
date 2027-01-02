"""Verify that the isolated recovery fixture interrupts real QUIC traffic."""

import asyncio
from pathlib import Path
import secrets
from tempfile import TemporaryDirectory
import time
import unittest
from unittest.mock import Mock, patch

from native_selectable_recovery import drop_guest_datagrams
from test_party_members import connection, snapshot
from tools.silverfish import link, multi_host, party, service
from tools.silverfish.campaign import CampaignStore
from tools.silverfish.join_admission import ENROLLMENT_PENDING
from tools.silverfish.multi_host import MultiHost
from tools.silverfish.travel import OBSERVATORY


class SelectableRecoveryTests(unittest.IsolatedAsyncioTestCase):
    async def test_waiting_guest_enters_after_stalled_enrollment_drains_without_stopping_host(self):
        await self.check_waiting_guest_after_first_join_stops(disconnect=False)

    async def test_waiting_guest_enters_after_first_join_disconnects_before_native_connection(self):
        await self.check_waiting_guest_after_first_join_stops(disconnect=True)

    async def check_waiting_guest_after_first_join_stops(self, *, disconnect):
        directory = Path(self.enterContext(TemporaryDirectory()))
        store = self.enterContext(CampaignStore(directory))
        bridge = Mock()
        host = MultiHost(store, Mock(generation="1" * 32), "recovery-test", None, "127.0.0.1", 0,
                         False, None, max_guests=3, native_backend="cpp", native_events=True, native_guest=True,
                         verify_native_roster=True, persist_native_guest=True, native_profile=object())
        game, _ = await asyncio.get_running_loop().create_datagram_endpoint(
            asyncio.DatagramProtocol, local_addr=("127.0.0.1", 0))
        self.addCleanup(game.close)
        identity = link.make_server_identity()
        relay = await link.start_host("127.0.0.1", 0, *game.get_extra_info("sockname"), identity,
                                     host.admit, host.disconnected, max_game_guests=3,
                                     on_request=lambda *_: {"ok": True})
        self.addAsyncCleanup(relay.close)
        original = connection(1)
        stalled = dict(connection(2), state="joining", pawn=None)
        await self.observe_frame(host, bridge, relay, snapshot(1))

        async def prepare_guest(name):
            guest = await link.start_client()
            self.addAsyncCleanup(guest.close)
            request = dict(store.issue_invitation(name, name), protocol_version=service.PROTOCOL,
                           game_build="recovery-test", runtime_id=guest.runtime_id)
            return guest, request

        existing, existing_request = await prepare_guest("Existing")
        pending, pending_request = await prepare_guest("Stalled")
        waiting, waiting_request = await prepare_guest("Waiting")
        existing_id, pending_id, waiting_id = [request["guest_id"] for request in
                                               (existing_request, pending_request, waiting_request)]
        initial_revision = store.revision
        invite = dict(zip(("host", "port"), relay.address), certificate=identity.certificate_pem)

        async def connect(guest, request, **kwargs):
            return await service.open_admission(guest, invite, request, timeout=2, **kwargs)

        # Use the native roster and control link. The fixture supplies the exact
        # stock pawn attachment instead of launching an Unreal process.
        async def attach(_bridge, member, observation):
            host.members.mark_ready(member.guest_id, observation.binding)
            party.add_player(host.party, member.character_id)

        host._attach_member = attach
        self.assertTrue((await connect(existing, existing_request))["accepted"])
        await self.observe_frame(host, bridge, relay, snapshot(2, original))
        original_binding = host.members.get(existing_id).binding
        self.assertTrue(host.members.get(existing_id).ready)

        self.assertTrue((await connect(pending, pending_request))["accepted"])
        reservation, deadline = host.native_handshake
        blocked = asyncio.Event()
        reasons = []

        def wait(reason):
            reasons.append(reason)
            blocked.set()

        waiting_task = asyncio.create_task(connect(waiting, waiting_request, queue=True, on_wait=wait))
        try:
            await asyncio.wait_for(blocked.wait(), 3)
            self.assertEqual(reasons[0], ENROLLMENT_PENDING)
            self.assertEqual(host.native_handshake, (reservation, deadline))
            self.assertIsNone(relay.guest_endpoint(waiting_id))

            if disconnect:
                await pending.disconnect()
                async with asyncio.timeout(2):
                    while host.members.get(pending_id).disconnected_at is None:
                        await asyncio.sleep(.01)
                self.assertEqual(host.admit(waiting_request)["reason"], ENROLLMENT_PENDING)
                await self.observe_frame(host, bridge, relay, snapshot(2, original))
                self.assertEqual(host.admit(waiting_request)["reason"], ENROLLMENT_PENDING)
                self.assertIsNone(host.enrollment.pending)

            frame = snapshot(3, original, stalled, aliases=["guest"])
            await self.observe_frame(host, bridge, relay, frame)
            if not disconnect:
                host.native_handshake = reservation, time.monotonic() - 1
                host.last_seen = time.monotonic() - service.POSITION_MAX_AGE - 1
                await self.observe_frame(host, bridge, relay, frame)
                self.assertTrue(relay.connected(pending_id))
            await self.observe_frame(host, bridge, relay, snapshot(4, original, stalled, aliases=["guest"]))
            self.assertFalse(relay.connected(pending_id))
            await self.observe_frame(host, bridge, relay, snapshot(5, original, stalled, aliases=["guest"]))
            self.assertEqual(host.admit(waiting_request)["reason"], ENROLLMENT_PENDING)
            self.assertIsNone(host.enrollment.pending)
            self.assertFalse(waiting_task.done())

            await self.observe_frame(host, bridge, relay, snapshot(6, original))
            self.assertTrue((await asyncio.wait_for(waiting_task, 3))["accepted"])
            next_reservation, _ = host.native_handshake
            host.native_handshake = next_reservation, time.monotonic() - 1
            fresh = connection(3)
            await self.observe_frame(host, bridge, relay, snapshot(7, original, fresh))
            self.assertEqual(host.members.get(waiting_id).binding.connection_id, fresh["id"])
            self.assertTrue(host.members.get(waiting_id).ready)
            self.assertEqual(host.members.get(existing_id).binding, original_binding)
            self.assertIsNone(host.members.get(pending_id))
            self.assertIsNone(relay.guest_endpoint(pending_id))
            self.assertFalse(host.stopping)
            self.assertEqual(store.revision, initial_revision)
            self.assertEqual(await existing.request({"action": "snapshot"}), {"ok": True})
            if disconnect:
                host.control.event.assert_any_call("native_guest_enrollment_abandoned", guest_id=pending_id)
                retry = await connect(pending, pending_request)
                self.assertTrue(retry["accepted"])
                self.assertEqual(retry["character_id"], pending_request["character_id"])
                returned = connection(4)
                await self.observe_frame(host, bridge, relay, snapshot(8, original, fresh, returned))
                self.assertTrue(host.members.get(pending_id).ready)
                self.assertEqual(host.members.get(pending_id).binding.pawn, returned["pawn"])
                self.assertEqual(store.revision, initial_revision)
            else:
                host.control.event.assert_any_call("native_guest_enrollment_timed_out", guest_id=pending_id,
                                                   driver="d1", stage="awaiting_new_pawn")
        finally:
            if not waiting_task.done():
                waiting_task.cancel()
                await asyncio.gather(waiting_task, return_exceptions=True)

    @staticmethod
    async def observe_frame(host, bridge, relay, frame):
        bridge.snapshot.return_value = frame
        await host.observe(bridge, relay)

    async def test_game_link_loss_cancels_an_offered_departure_during_reconnect_grace(self):
        directory = Path(self.enterContext(TemporaryDirectory()))
        store = self.enterContext(CampaignStore(directory))
        host = MultiHost(store, Mock(generation="1" * 32), "recovery-test", None, "127.0.0.1", 0,
                         False, None, max_guests=3, native_backend="cpp", native_events=True, native_guest=True,
                         verify_native_roster=True, persist_native_guest=True, native_profile=object())
        game, _ = await asyncio.get_running_loop().create_datagram_endpoint(
            asyncio.DatagramProtocol, local_addr=("127.0.0.1", 0))
        self.addCleanup(game.close)
        identity = link.make_server_identity()
        relay = await link.start_host("127.0.0.1", 0, *game.get_extra_info("sockname"), identity,
                                     host.admit, host.disconnected, max_game_guests=3)
        self.addAsyncCleanup(relay.close)
        guest = await link.start_client()
        self.addAsyncCleanup(guest.close)
        request = dict(store.issue_invitation("Guest", "Scout"), protocol_version=service.PROTOCOL,
                       game_build="recovery-test", runtime_id=guest.runtime_id)
        peer = request["guest_id"]
        bridge = Mock()
        await self.observe_frame(host, bridge, relay, snapshot(1))
        self.assertTrue((await guest.connect(*relay.address, identity.certificate_pem, request))["accepted"])

        async def attach(_bridge, member, observation):
            host.members.mark_ready(member.guest_id, observation.binding)
            party.add_player(host.party, member.character_id)

        host._attach_member = attach
        await self.observe_frame(host, bridge, relay, snapshot(2, connection(1)))
        original_roles = host.roles()
        self.assertIn(request["character_id"], original_roles.values())
        original_revision = store.revision

        with patch.object(service, "_DEPARTURE_SETTLE_SECONDS", 15):
            departure = asyncio.create_task(host.settle_checkpoint_reports(bridge, relay, original_roles))
            try:
                await asyncio.sleep(0)
                self.assertIsNotNone(host.departure_reports)
                self.assertFalse(departure.done())
                await guest.disconnect()
                self.assertFalse(await asyncio.wait_for(departure, 2))
            finally:
                if not departure.done():
                    departure.cancel()
                    await asyncio.gather(departure, return_exceptions=True)

        self.assertFalse(relay.connected(peer))
        self.assertIsNotNone(host.members.get(peer).disconnected_at)
        self.assertEqual(host.roles(), original_roles)
        self.assertEqual(store.revision, original_revision)
        self.assertFalse(host.stopping or host.transitioning)
        host.control.event.assert_any_call("native_departure_reports_checked", epoch=host.zone_epoch,
                                           kind="exit", awaiting=1, interrupted=True)
        # A new attempt can use the retained offline seat even during reconnect grace.
        self.assertTrue(await asyncio.wait_for(host.settle_checkpoint_reports(bridge, relay, original_roles), .5))

    async def test_stalled_return_does_not_hold_other_guests_on_the_destination(self):
        await self.check_waiting_guest_after_return_stops(disconnect=False)

    async def test_return_link_loss_releases_the_reservation_but_preserves_the_character(self):
        await self.check_waiting_guest_after_return_stops(disconnect=True)

    async def test_refreshed_return_route_gets_one_full_handshake_window(self):
        await self.check_waiting_guest_after_return_stops(disconnect=False, refresh=True)

    async def check_waiting_guest_after_return_stops(self, *, disconnect, refresh=False):
        directory = Path(self.enterContext(TemporaryDirectory()))
        store = self.enterContext(CampaignStore(directory))
        host = MultiHost(store, Mock(generation="1" * 32), "recovery-test", None, "127.0.0.1", 0,
                         False, None, max_guests=3, native_backend="cpp", native_events=True, native_guest=True,
                         verify_native_roster=True, persist_native_guest=True, native_profile=object())
        game, _ = await asyncio.get_running_loop().create_datagram_endpoint(
            asyncio.DatagramProtocol, local_addr=("127.0.0.1", 0))
        self.addCleanup(game.close)
        identity = link.make_server_identity()
        relay = await link.start_host("127.0.0.1", 0, *game.get_extra_info("sockname"), identity,
                                     host.admit, host.disconnected, max_game_guests=3,
                                     on_request=host.guest_request)
        self.addAsyncCleanup(relay.close)
        bridge = Mock()

        async def connect(peer, request):
            response = await peer.connect(*relay.address, identity.certificate_pem, request, timeout=2)
            self.assertTrue(response["accepted"], response)
            return response

        async def prepare(name):
            peer = await link.start_client()
            self.addAsyncCleanup(peer.close)
            request = dict(store.issue_invitation(name, name), protocol_version=service.PROTOCOL,
                           game_build="recovery-test", runtime_id=peer.runtime_id)
            return peer, request

        # Supply native census rows and save attachment while using real admitted
        # control and game routes for all three guests.
        async def attach(_bridge, member, observation):
            host.members.mark_ready(member.guest_id, observation.binding)
            party.add_player(host.party, member.character_id)

        host._attach_member = attach
        established, existing_request = await prepare("Existing")
        returning, returning_request = await prepare("Returning")
        next_guest, next_request = await prepare("Next")
        existing_id, returning_id, next_id = (req["guest_id"] for req in
                                              (existing_request, returning_request, next_request))
        first, second, good, partial = map(connection, (1, 2, 3, 4))
        partial = dict(partial, state="joining", pawn=None)

        await self.observe_frame(host, bridge, relay, snapshot(1))
        await connect(established, existing_request)
        await self.observe_frame(host, bridge, relay, snapshot(2, first))
        await connect(returning, returning_request)
        await self.observe_frame(host, bridge, relay, snapshot(3, first, second))
        source_roles = host.roles()
        lease = host.members.get(returning_id).lease_id
        revision = store.revision

        def destination(sequence, *rows, aliases=None):
            return snapshot(sequence, *rows, aliases=aliases, driver="d2", map_name=OBSERVATORY)

        host.begin_zone_guests(relay)
        host.zone_epoch = "b" * 32
        await self.observe_frame(host, bridge, relay, destination(4))
        await host.reopen_zone_guests(relay, source_roles, {})
        self.assertEqual(host.enrollment.pending.guest_id, existing_id)
        await self.observe_frame(host, bridge, relay, destination(5, good))
        fixed_binding = host.members.get(existing_id).binding
        self.assertEqual(host.enrollment.pending.guest_id, returning_id)

        sequence = 6
        if refresh:
            reservation, _ = host.native_handshake
            deadline = time.monotonic() + 4
            host.native_handshake = reservation, deadline
            existing_route = relay.guest_endpoint(existing_id)
            original_route = relay.guest_endpoint(returning_id)
            request = {"action": "retry-native-return", "zone_epoch": host.zone_epoch,
                       "reservation": reservation}
            queued = asyncio.create_task(returning.request(request, timeout=2))
            try:
                async with asyncio.timeout(2):
                    while host.return_retry_request is None:
                        await asyncio.sleep(.01)
                await self.observe_frame(host, bridge, relay, destination(sequence, good))
                self.assertEqual(await queued, {"ok": True})
            finally:
                if not queued.done():
                    queued.cancel()
                await asyncio.gather(queued, return_exceptions=True)
            self.assertNotEqual(relay.guest_endpoint(returning_id), original_route)
            self.assertEqual(relay.guest_endpoint(existing_id), existing_route)
            self.assertEqual(host.native_handshake[0], reservation)

            # A delayed stock connection can arrive after the original deadline.
            sequence += 1
            clock = Mock(monotonic=lambda: deadline + .01)
            with patch.object(multi_host, "time", clock), patch.object(service, "time", clock):
                await self.observe_frame(host, bridge, relay, destination(sequence, good, partial, aliases=["guest"]))
            self.assertTrue(relay.connected(returning_id), "refreshed guest lost its route at the original deadline")
            self.assertEqual(await returning.request(request, timeout=2),
                             {"ok": False, "error": "native_return_retry_unavailable"})
        else:
            await self.observe_frame(host, bridge, relay, destination(sequence, good, partial, aliases=["guest"]))
        self.assertTrue(relay.connected(returning_id))
        self.assertEqual(host.enrollment.pending.guest_id, returning_id)
        if disconnect:
            await returning.disconnect()
            async with asyncio.timeout(2):
                while host.members.get(returning_id).disconnected_at is None:
                    await asyncio.sleep(.01)
            self.assertIsNone(host.native_handshake)
            self.assertIsNone(host.return_waiting)
            self.assertFalse(relay._native_route_permitted(returning_id))
            self.assertTrue(relay._native_route_permitted(existing_id))
            # The old frame is stale and may hide a half-open Unreal connection.
            self.assertEqual(host.admit(next_request)["reason"], ENROLLMENT_PENDING)
        else:
            reservation, _ = host.native_handshake
            host.native_handshake = reservation, time.monotonic() - 1
        await self.observe_frame(host, bridge, relay, destination(sequence + 1, good, partial, aliases=["guest"]))

        self.assertFalse(relay.connected(returning_id))
        self.assertIsNone(host.enrollment.pending)
        self.assertEqual(host.roles(), source_roles)
        self.assertEqual(host.members.get(returning_id).lease_id, lease)
        if disconnect:
            self.assertIsNone(host.awaiting_zone_guest)
            host.control.event.assert_any_call("native_guest_return_abandoned", guest_id=returning_id)
        else:
            host.control.event.assert_any_call("native_guest_return_timed_out", guest_id=returning_id,
                                               driver="d2", stage="awaiting_new_pawn")
        # An old connection which becomes ready after cancellation must never
        # bind to another character. Wait for it to leave the native census.
        await self.observe_frame(host, bridge, relay, destination(sequence + 2, good, connection(4)))
        invite = dict(zip(("host", "port"), relay.address), certificate=identity.certificate_pem)
        queued = asyncio.Event()

        def wait(reason):
            self.assertEqual(reason, ENROLLMENT_PENDING)
            queued.set()

        admission = asyncio.create_task(service.open_admission(next_guest, invite, next_request, timeout=2,
                                                               queue=True, on_wait=wait))
        try:
            await asyncio.wait_for(queued.wait(), 2)
            self.assertIsNone(host.enrollment.pending)
            self.assertIsNone(relay.guest_endpoint(next_id))
            await self.observe_frame(host, bridge, relay, destination(sequence + 3, good))
            self.assertTrue((await asyncio.wait_for(admission, 3))["accepted"])
        finally:
            if not admission.done():
                admission.cancel()
                await asyncio.gather(admission, return_exceptions=True)
        fifth = connection(5)
        await self.observe_frame(host, bridge, relay, destination(sequence + 4, good, fifth, aliases=["guest", "guest3"]))
        self.assertTrue(host.members.get(next_id).ready)
        await returning.disconnect()
        self.assertTrue((await connect(returning, returning_request))["resumed"])
        await self.observe_frame(host, bridge, relay,
                                 destination(sequence + 5, good, fifth, connection(6), aliases=["guest", "guest3", "guest2"]))
        self.assertTrue(host.members.get(returning_id).ready)
        self.assertEqual(host.members.get(returning_id).lease_id, lease)
        self.assertEqual(host.members.get(existing_id).binding, fixed_binding)
        self.assertTrue(relay.connected(existing_id))
        self.assertEqual(store.revision, revision)
        self.assertFalse(host.stopping)

    async def test_restarted_guest_keeps_its_lease_after_checked_travel(self):
        await self.check_guest_recovery_after_travel(route_failure=False)

    async def test_failed_socket_refresh_does_not_end_travel_or_displace_the_other_guest(self):
        await self.check_guest_recovery_after_travel(route_failure=True)

    async def check_guest_recovery_after_travel(self, *, route_failure):
        directory = Path(self.enterContext(TemporaryDirectory()))
        store = self.enterContext(CampaignStore(directory))
        host = MultiHost(store, Mock(generation="1" * 32), "recovery-test", None, "127.0.0.1", 0,
                         False, None, max_guests=3, native_backend="cpp", native_events=True, native_guest=True,
                         verify_native_roster=True, persist_native_guest=True, native_profile=object())
        game, _ = await asyncio.get_running_loop().create_datagram_endpoint(
            asyncio.DatagramProtocol, local_addr=("127.0.0.1", 0))
        self.addCleanup(game.close)
        identity = link.make_server_identity()
        relay = await link.start_host("127.0.0.1", 0, *game.get_extra_info("sockname"), identity,
                                     host.admit, host.disconnected, max_game_guests=3,
                                     on_request=lambda *_: {"ok": True})
        self.addAsyncCleanup(relay.close)
        bridge = Mock()
        restored = {}

        async def attach(_bridge, member, observation):
            restored[member.character_id] = member.restore.copy()
            host.members.mark_ready(member.guest_id, observation.binding)
            party.add_player(host.party, member.character_id)

        async def client():
            peer = await link.start_client()
            self.addAsyncCleanup(peer.close)
            return peer

        async def connect(peer, request):
            return await peer.connect(*relay.address, identity.certificate_pem,
                                      dict(request, runtime_id=peer.runtime_id), timeout=2)

        host._attach_member = attach
        old, observer = await client(), await client()
        returning = old if route_failure else await client()
        leaving = dict(store.issue_invitation("Restarting", "Scout"), protocol_version=service.PROTOCOL,
                       game_build="recovery-test")
        staying = dict(store.issue_invitation("Observer", "Pilot"), protocol_version=service.PROTOCOL,
                       game_build="recovery-test")
        first, second, observer_arrival, returned = map(connection, (1, 2, 3, 4))
        await self.observe_frame(host, bridge, relay, snapshot(1))
        self.assertTrue((await connect(old, leaving))["accepted"])
        await self.observe_frame(host, bridge, relay, snapshot(2, first))
        self.assertTrue((await connect(observer, staying))["accepted"])
        await self.observe_frame(host, bridge, relay, snapshot(3, first, second))
        member = host.members.get(leaving["guest_id"])
        lease = member.lease_id
        roles = host.roles()
        committed = {character: {"slot": f"SFCoop_{index:032x}", "character_id": character}
                     for index, character in enumerate((member.character_id, staying["character_id"]), 1)}
        for character, frame in committed.items():
            store.save_character(host.guest_lease_ids()[character], {"native_guest_save": frame})
        revision = store.revision

        host.transitioning = True
        host.begin_zone_guests(relay)
        if not route_failure:
            await old.disconnect()
            async with asyncio.timeout(3):
                while member.disconnected_at is None:
                    await asyncio.sleep(.02)
            self.assertEqual((await connect(returning, leaving))["reason"], "travel_in_progress")

        def arrival(sequence, *rows):
            return snapshot(sequence, *rows, driver="d2", map_name=OBSERVATORY)

        await self.observe_frame(host, bridge, relay, arrival(4))
        if route_failure:
            create_route = relay._create_game_route
            observer_endpoint = relay.guest_endpoint(staying["guest_id"])

            async def fail_returning_guest(guest_id):
                if guest_id == leaving["guest_id"]:
                    raise OSError("fixture could not bind the returning guest’s socket")
                return await create_route(guest_id)

            with patch.object(relay, "_create_game_route", new=fail_returning_guest), self.assertLogs("tools.silverfish.link"):
                await host.reopen_zone_guests(relay, roles, {}, committed=committed)
            self.assertIsNone(relay.guest_endpoint(leaving["guest_id"]))
            self.assertIsNotNone(member.disconnected_at)
            self.assertNotEqual(relay.guest_endpoint(staying["guest_id"]), observer_endpoint)
            await returning.disconnect()
        else:
            await host.reopen_zone_guests(relay, roles, {}, committed=committed)
        host.zone_epoch = "b" * 32
        host.transitioning = False
        await self.observe_frame(host, bridge, relay, arrival(5))
        self.assertEqual(host.enrollment.pending.guest_id, staying["guest_id"])
        wait_reason = ENROLLMENT_PENDING if route_failure else service.NATIVE_RUNTIME_RETIRING
        self.assertEqual((await connect(returning, leaving))["reason"], wait_reason)
        self.assertEqual(host.enrollment.pending.guest_id, staying["guest_id"])
        await self.observe_frame(host, bridge, relay, arrival(6, observer_arrival))

        result = await connect(returning, leaving)
        self.assertTrue(result["accepted"], result)
        self.assertTrue(result["resumed"])
        self.assertEqual(relay.guest_runtime_id(leaving["guest_id"]), returning.runtime_id)
        self.assertEqual(result["zone_epoch"], host.zone_epoch)
        await self.observe_frame(host, bridge, relay, arrival(7, observer_arrival, returned))
        self.assertEqual(member.lease_id, lease)
        self.assertEqual(member.runtime_id, returning.runtime_id)
        self.assertTrue(member.ready)
        self.assertEqual((member.binding.driver, member.binding.connection_id), ("d2", returned["id"]))
        self.assertEqual(restored[member.character_id]["native_guest_save"], committed[member.character_id])
        self.assertEqual(host.members.get(staying["guest_id"]).binding.connection_id, observer_arrival["id"])
        self.assertEqual(store.revision, revision)
        self.assertFalse(host.returning_guests or host.stopping)
        self.assertEqual(await observer.request({"action": "snapshot"}), {"ok": True})

    async def test_established_stock_exit_does_not_abort_an_identified_join(self):
        directory = Path(self.enterContext(TemporaryDirectory()))
        store = self.enterContext(CampaignStore(directory))
        host = MultiHost(store, Mock(generation="1" * 32), "recovery-test", None, "127.0.0.1", 0,
                         False, None, max_guests=3, native_backend="cpp", native_events=True, native_guest=True,
                         verify_native_roster=True, persist_native_guest=True, native_profile=object())
        game, _ = await asyncio.get_running_loop().create_datagram_endpoint(
            asyncio.DatagramProtocol, local_addr=("127.0.0.1", 0))
        self.addCleanup(game.close)
        identity = link.make_server_identity()
        relay = await link.start_host("127.0.0.1", 0, *game.get_extra_info("sockname"), identity,
                                     host.admit, host.disconnected, max_game_guests=3,
                                     on_request=lambda *_: {"ok": True})
        self.addAsyncCleanup(relay.close)
        bridge = Mock()

        async def attach(_bridge, member, observation):
            host.members.mark_ready(member.guest_id, observation.binding)
            party.add_player(host.party, member.character_id)

        async def join(name):
            client = await link.start_client()
            self.addAsyncCleanup(client.close)
            request = dict(store.issue_invitation(name, name), protocol_version=service.PROTOCOL,
                           game_build="recovery-test", runtime_id=client.runtime_id)
            reply = await client.connect(*relay.address, identity.certificate_pem, request, timeout=2)
            self.assertTrue(reply["accepted"], reply)
            return client, host.members.get(request["guest_id"])

        host._attach_member = attach
        first, observer, newcomer, rebound = map(connection, (1, 2, 3, 4))
        joining = dict(newcomer, state="joining", pawn=None)
        await self.observe_frame(host, bridge, relay, snapshot(1))
        first_client, first_member = await join("Rejoining")
        await self.observe_frame(host, bridge, relay, snapshot(2, first))
        observer_client, observer_member = await join("Observer")
        await self.observe_frame(host, bridge, relay, snapshot(3, first, observer))
        entering_client, entering_member = await join("Entering")
        lease, observer_binding, revision = first_member.lease_id, observer_member.binding, store.revision
        original_reservation = host.enrollment.pending
        original_endpoint = relay.guest_endpoint(entering_member.guest_id)
        await self.observe_frame(host, bridge, relay, snapshot(4, first, observer, joining))
        retained = first["pawn"], service._pawn(host.last_game, "guest")
        host.resident_guest_states[first_member.character_id] = retained

        # The stock connection can disappear first while its QUIC route is still active.
        departure = snapshot(5, observer, joining, aliases=["guest"])
        departure[service.NATIVE_RESIDENT_HOST_STATUS] = True
        await self.observe_frame(host, bridge, relay, departure)
        self.assertTrue(relay.connected(first_member.guest_id))
        self.assertTrue(relay.connected(entering_member.guest_id))
        self.assertEqual(host.enrollment.pending, original_reservation)
        self.assertEqual(relay.guest_endpoint(entering_member.guest_id), original_endpoint)
        self.assertFalse(relay._native_route_permitted(first_member.guest_id))
        self.assertTrue(relay._native_route_permitted(entering_member.guest_id))
        self.assertEqual(host.returning_guests, [first_member.guest_id])
        self.assertIsNone(first_member.binding)
        self.assertEqual(host.pending_guest_saves[first_member.character_id], retained)

        await self.observe_frame(host, bridge, relay, snapshot(6, observer, newcomer))
        self.assertTrue(entering_member.ready)
        self.assertEqual(entering_member.binding.connection_id, newcomer["id"])
        self.assertEqual(host.enrollment.pending.guest_id, first_member.guest_id)
        await self.observe_frame(host, bridge, relay, snapshot(7, observer, newcomer, rebound))
        self.assertTrue(first_member.ready)
        self.assertEqual(first_member.binding.connection_id, rebound["id"])
        self.assertEqual(first_member.lease_id, lease)
        self.assertEqual(observer_member.binding, observer_binding)
        self.assertEqual(host.returning_guests, [])
        self.assertFalse(host.stopping)
        self.assertEqual(store.revision, revision)
        for client in (first_client, observer_client, entering_client):
            self.assertEqual(await client.request({"action": "snapshot"}), {"ok": True})

    async def test_guest_packets_expire_live_link_and_new_connection_recovers(self):
        with patch.object(link, "PEER_IDLE_TIMEOUT", 1.0):
            game, _ = await asyncio.get_running_loop().create_datagram_endpoint(
                asyncio.DatagramProtocol, local_addr=("127.0.0.1", 0))
            self.addCleanup(game.close)
            identity = link.make_server_identity()
            lost = asyncio.Queue()
            admissions = []

            def admit(request):
                admissions.append(request)
                return {"accepted": True, "character_id": request["character_id"]}

            host = await link.start_host("127.0.0.1", 0, *game.get_extra_info("sockname"),
                                         identity, admit, lost.put_nowait)
            self.addAsyncCleanup(host.close)
            guest = await link.start_client()
            self.addAsyncCleanup(guest.close)
            request = {"guest_id": "guest", "credential": secrets.token_urlsafe(24),
                       "character_id": "scout", "protocol_version": 1, "game_build": "recovery-test",
                       "runtime_id": guest.runtime_id}

            async def connect(timeout=5):
                return await guest.connect(*host.address, identity.certificate_pem, request, timeout=timeout)

            self.assertTrue((await connect())["accepted"])
            original_protocol = guest._protocol
            handler = link._ClientProtocol.connection_made
            with drop_guest_datagrams(guest, host.address) as dropped:
                self.assertEqual(await asyncio.wait_for(lost.get(), 5), "guest")
                async with asyncio.timeout(5):
                    while guest.connected:
                        await asyncio.sleep(.02)
                self.assertTrue(original_protocol.terminated)
                self.assertIsNone(original_protocol.session_end)
                self.assertGreater(min(dropped.values()), 0)
                initial_sent = dropped["send"]
                with self.assertRaises((TimeoutError, link.LinkError)):
                    await connect(timeout=0.15)
                self.assertGreater(dropped["send"], initial_sent)
                self.assertEqual(admissions, [request])

            self.assertIs(link._ClientProtocol.connection_made, handler)
            self.assertNotIn("datagram_received", vars(original_protocol))
            self.assertNotIn("sendto", vars(original_protocol._transport))
            self.assertTrue((await connect())["accepted"])
            self.assertIsNot(guest._protocol, original_protocol)
            self.assertTrue(host.connected("guest"))
            self.assertEqual(admissions, [request, request])

    async def test_committed_drop_recovers_its_receipt_over_the_reconnected_quic_link(self):
        session, epoch, save_scope, operation = "a" * 32, "b" * 32, "c" * 32, "d" * 32
        pawn = f"Player_FP_C {OBSERVATORY}.Observitory_P:PersistentLevel.Player_FP_C_1"
        scope = session, epoch, OBSERVATORY, pawn
        target = '{"actor":"stock-drop"}'
        committed, release = asyncio.Event(), asyncio.Event()
        lost = asyncio.Queue()
        transactions, requests = {}, []

        def admit(request):
            return {"accepted": True, "character_id": request["character_id"]}

        async def accept_drop(guest_id, payload):
            requests.append((guest_id, payload))
            operation_id = payload["operation_id"]
            if operation_id not in transactions:
                transactions[operation_id] = {"ok": True}
                committed.set()
                await release.wait()
            return transactions[operation_id]

        with patch.object(link, "PEER_IDLE_TIMEOUT", 1.0):
            game, _ = await asyncio.get_running_loop().create_datagram_endpoint(
                asyncio.DatagramProtocol, local_addr=("127.0.0.1", 0))
            self.addCleanup(game.close)
            identity = link.make_server_identity()
            host = await link.start_host("127.0.0.1", 0, *game.get_extra_info("sockname"), identity,
                                         admit, lost.put_nowait, on_request=accept_drop)
            self.addAsyncCleanup(host.close)
            guest = await link.start_client()
            self.addAsyncCleanup(guest.close)
            admission = {"guest_id": "guest", "credential": secrets.token_urlsafe(24),
                         "character_id": "scout", "protocol_version": 1, "game_build": "recovery-test",
                         "runtime_id": guest.runtime_id}

            async def connect():
                return await guest.connect(*host.address, identity.certificate_pem, admission, timeout=4)

            self.assertTrue((await connect())["accepted"])
            client = service.Client(Mock(), guest, admission, Mock())
            client.host_session, client.zone_epoch, client.expected_zone = scope[:3]
            client.last_game = {"state": "connected", "map": OBSERVATORY, "save_scope": save_scope,
                                "pawns": {"local": {"name": pawn}}}
            report = asyncio.create_task(client.finish_resident_drop_report(scope, save_scope, operation, target))
            try:
                await asyncio.wait_for(committed.wait(), 3)
                with drop_guest_datagrams(guest, host.address):
                    release.set()
                    self.assertEqual(await asyncio.wait_for(lost.get(), 5), admission["guest_id"])
                    async with asyncio.timeout(4):
                        while guest.connected:
                            await asyncio.sleep(.02)
                    self.assertFalse(report.done())
                self.assertTrue((await connect())["accepted"])
                await asyncio.wait_for(report, 3)
            finally:
                release.set()
                if not report.done():
                    report.cancel()
                    await asyncio.gather(report, return_exceptions=True)

        self.assertEqual(transactions, {operation: {"ok": True}})
        self.assertEqual(requests, [("guest", {"action": service.resident_drops.REPORT, "operation_id": operation,
                                               "target": target, "zone_epoch": epoch})] * 2)
        self.assertTrue(client.world_loot_wake.is_set())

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
from tools.silverfish import link, party, service
from tools.silverfish.campaign import CampaignStore
from tools.silverfish.join_admission import ENROLLMENT_PENDING
from tools.silverfish.multi_host import MultiHost
from tools.silverfish.travel import OBSERVATORY


class SelectableRecoveryTests(unittest.IsolatedAsyncioTestCase):
    async def test_waiting_guest_enters_after_stalled_enrollment_drains_without_stopping_host(self):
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

            frame = snapshot(3, original, stalled, aliases=["guest"])
            await self.observe_frame(host, bridge, relay, frame)
            host.native_handshake = reservation, time.monotonic() - 1
            host.last_seen = time.monotonic() - service.POSITION_MAX_AGE - 1
            await self.observe_frame(host, bridge, relay, frame)
            self.assertTrue(relay.connected(pending_id))

            await self.observe_frame(host, bridge, relay, snapshot(4, original, stalled, aliases=["guest"]))
            self.assertFalse(relay.connected(pending_id))
            self.assertIsNone(relay.guest_endpoint(pending_id))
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
            self.assertFalse(host.stopping)
            self.assertEqual(store.revision, initial_revision)
            self.assertEqual(await existing.request({"action": "snapshot"}), {"ok": True})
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

"""Verify that the isolated recovery fixture interrupts real QUIC traffic."""

import asyncio
import secrets
import unittest
from unittest.mock import Mock, patch

from native_selectable_recovery import drop_guest_datagrams
from tools.silverfish import link, service
from tools.silverfish.travel import OBSERVATORY


class SelectableRecoveryTests(unittest.IsolatedAsyncioTestCase):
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

"""Verify that the isolated recovery fixture interrupts real QUIC traffic."""

import asyncio
import secrets
import unittest
from unittest.mock import patch

from native_selectable_recovery import drop_guest_datagrams
from tools.silverfish import link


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

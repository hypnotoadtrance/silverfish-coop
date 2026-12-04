import ctypes as C
import os
from threading import get_ident
import unittest
from unittest.mock import patch

from tests.test_steamworks import _Dll
from tools.silverfish import steamworks as steam


@unittest.skipUnless(steam._native_messages and os.environ.get("SILVERFISH_TEST_STEAM_DLL"),
                     "requires the native Steam message shim and SDK fixture")
class NativeSteamMessagesTests(unittest.TestCase):
    def setUp(self):
        self.dll = C.CDLL(os.environ["SILVERFISH_TEST_STEAM_DLL"])
        self.dll.SF_SteamTestBatch.argtypes = [C.POINTER(steam._Message), C.c_int32]
        self.dll.SF_SteamTestSentData.restype = C.c_void_p
        self.dll.SF_SteamTestRecipient.restype = C.c_uint64
        self.peer = 76561198000000003
        self.api = object.__new__(steam.Steamworks)
        self.api._dll = self.dll
        self.api._closed = False
        self.api._thread = get_ident()
        self.api._messages, self.api._net_utils = 1, 2
        self.api._receive_queue = None
        self.channel = steam._native_messages.open_channel(self.dll._handle, 1, 2)
        self.assertIsNotNone(self.channel)
        self.api._native_channel = None
        ptr, number, identity = C.c_void_p, C.c_int32, C.POINTER(steam._Identity)
        self.api._receive = steam._binding(self.dll, "ISteamNetworkingMessages_ReceiveMessagesOnChannel",
                                          number, ptr, number, C.POINTER(steam._Message), number)
        self.api._send = steam._binding(self.dll, "ISteamNetworkingMessages_SendMessageToUser",
                                       number, ptr, identity, ptr, C.c_uint32, number, number)
        self.api._release = steam._binding(self.dll, "SteamNetworkingMessage_t_Release", None, steam._Message)
        self.api._get_peer = steam._binding(self.dll, "SteamNetworkingIdentity_GetSteamID64", C.c_uint64, identity)
        self.api._set_peer = steam._binding(self.dll, "SteamNetworkingIdentity_SetSteamID64", None, identity, C.c_uint64)
        self.api._local_network_time = steam._binding(self.dll, "ISteamNetworkingUtils_GetLocalTimestamp", C.c_int64, ptr)

    def batch(self, specifications):
        self.buffers = [C.create_string_buffer(payload) for payload, *_ in specifications]
        self.rows = [steam._MessagePrefix(data=C.addressof(data), size=size, received_at_us=stamp)
                     for data, (_, size, _, stamp) in zip(self.buffers, specifications)]
        for row, (_, _, peer, _) in zip(self.rows, specifications):
            row.peer.data[:8] = peer.to_bytes(8, "little")
        pointers = (steam._Message * len(self.rows))(*(C.pointer(row) for row in self.rows))
        self.dll.SF_SteamTestBatch(pointers, len(pointers))

    def test_receive_matches_fallback_and_releases_every_sdk_message(self):
        inputs = [
            (b"one\0two", 7, self.peer, 94_000),
            (b"future", 6, self.peer + 1, 100_001),
            (b"no peer", 7, 0, 80_000),
        ] + [(b"x", steam.MAX_DATAGRAM + 1, self.peer, 80_000)] * 61
        observations = []
        for channel in (None, self.channel):
            self.api._native_channel = channel
            with self.api.measure_receive_queue() as counters:
                self.batch(inputs)
                packets, full = self.api.receive_datagrams()
                self.assertTrue(full)
                self.assertEqual(packets, [(self.peer, b"one\0two"), (self.peer + 1, b"future")])
                self.assertEqual(self.dll.SF_SteamTestReleased(), 64)
                self.buffers[0].raw = b"X" * len(self.buffers[0])
                self.assertEqual(packets[0][1], b"one\0two")
                self.batch([])
                self.assertEqual(self.api.receive_datagrams(), ([], False))
                self.assertEqual(self.dll.SF_SteamTestReleased(), 0)
            self.assertGreaterEqual(counters.pop("sdk_receive_poll_elapsed_ns"), 0)
            observations.append(counters)
        self.assertEqual(*observations)
        self.assertEqual(observations[0]["sdk_receive_queue_total_us"], 6_000)

    def test_native_send_matches_exact_payload_peer_and_refusal(self):
        for channel in (None, self.channel):
            self.api._native_channel = channel
            self.dll.SF_SteamTestSendResult(1)
            self.assertTrue(self.api.send_datagram(self.peer, b"test\0packet"))
            size = self.dll.SF_SteamTestSentSize()
            self.assertEqual(C.string_at(self.dll.SF_SteamTestSentData(), size), b"test\0packet")
            self.assertEqual(self.dll.SF_SteamTestRecipient(), self.peer)
            self.dll.SF_SteamTestSendResult(2)
            self.assertFalse(self.api.send_datagram(self.peer, b"blocked"))
            self.assertFalse(self.api.send_datagram(self.peer, b"x" * (steam.MAX_DATAGRAM + 1)))
            with self.assertRaises(steam.SteamError):
                self.api.send_datagram(0, b"bad")

    def test_native_receive_releases_the_batch_if_reporting_fails(self):
        self.batch([(b"data", 4, self.peer, 99_999)] * 4)
        with self.assertRaises(TypeError):
            steam._native_messages.receive(self.channel, {})
        self.assertEqual(self.dll.SF_SteamTestReleased(), 4)

    def test_steamworks_attaches_and_releases_the_native_channel(self):
        control_api = _Dll()
        original_binding = steam._binding

        def bind(fixture, name, result, *args):
            try:
                return original_binding(fixture, name, result, *args)
            except steam.SteamError:
                return original_binding(control_api, name, result, *args)

        with patch.object(steam, "_binding", bind):
            api = steam.Steamworks(self.dll)
        self.addCleanup(api.close)
        self.assertIsNotNone(api._native_channel)
        self.batch([(b"active", 6, self.peer, 99_999)])
        self.assertEqual(api.receive_datagrams(), ([(self.peer, b"active")], False))
        api.close()
        self.assertIsNone(api._native_channel)
        with self.assertRaises(steam.SteamError):
            api.receive_datagrams()

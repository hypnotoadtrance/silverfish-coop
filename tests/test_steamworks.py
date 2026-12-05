import ctypes as C
import struct
import unittest
from unittest.mock import ANY, Mock, patch

from tools.silverfish import steamworks


class _Dll:
    """Expose fake flat exports with Win64-compatible callback and message pointers."""

    def __init__(self, *, app=steamworks.APP_ID):
        self.callbacks = []
        self.callback_memory = None
        self.results = {}
        self.completed = set()
        self.exports = {}
        self.functions = {
            "InitFlat": 0,
            "GetHSteamPipe": 1,
            "SteamApps_v008": 2,
            "SteamFriends_v018": 2,
            "SteamMatchmaking_v009": 2,
            "SteamNetworkingMessages_SteamAPI_v002": 2,
            "SteamNetworkingUtils_SteamAPI_v004": 2,
            "SteamUser_v023": 2,
            "SteamUtils_v010": 2,
            "ISteamUtils_GetAppID": app,
            "ISteamUtils_IsAPICallCompleted": self.is_completed,
            "ISteamUtils_GetAPICallResult": self.result,
            "ISteamUser_BLoggedOn": True,
            "ISteamUser_GetSteamID": 76561198000000001,
            "ISteamMatchmaking_CreateLobby": 24,
            "ISteamMatchmaking_JoinLobby": 25,
            "SteamNetworkingIdentity_GetSteamID64": self.peer,
            "ManualDispatch_GetNextCallback": self.next_callback,
            "ManualDispatch_GetAPICallResult": self.result,
            "ISteamFriends_SetRichPresence": True,
        }

    def __getattr__(self, name):
        if not name.startswith("SteamAPI_"):
            raise AttributeError(name)
        return self.exports.setdefault(name, Mock(side_effect=self.functions.get(name.removeprefix("SteamAPI_"))
                                                  if callable(self.functions.get(name.removeprefix("SteamAPI_"))) else None,
                                                  return_value=self.functions.get(name.removeprefix("SteamAPI_"))))

    @staticmethod
    def peer(out):
        address = C.cast(out, C.POINTER(steamworks._Identity)).contents
        return int.from_bytes(bytes(address.data[:8]), "little")

    def next_callback(self, pipe, out):
        if not self.callbacks:
            return False
        kind, payload = self.callbacks.pop(0)
        self.callback_memory = C.create_string_buffer(payload)
        record = C.cast(out, C.POINTER(steamworks._Callback)).contents
        record.id = kind
        record.data = C.addressof(self.callback_memory)
        record.size = len(payload)
        return True

    def result(self, pipe, handle, out, size, kind, failed):
        payload = self.results[handle]
        if payload is None:
            C.cast(failed, C.POINTER(C.c_bool)).contents.value = True
            return True
        C.memmove(out, payload, size)
        return True

    def is_completed(self, utils, handle, failed):
        return handle in self.completed


class SteamworksTests(unittest.TestCase):
    def test_lobby_member_enumeration_requires_every_distinct_member(self):
        dll = _Dll()
        api = steamworks.Steamworks(dll)
        self.addCleanup(api.close)
        first, second = 76561198000000001, 76561198000000002
        dll.SteamAPI_ISteamMatchmaking_GetNumLobbyMembers.return_value = 2
        for results, expected in (
            ((first, second), {first, second}),
            ((first, 0), set()),
            ((first, first), set()),
        ):
            with self.subTest(results=results):
                dll.SteamAPI_ISteamMatchmaking_GetLobbyMemberByIndex.side_effect = results
                self.assertEqual(api.lobby_members(17), expected)

    def test_wrong_app_refuses_before_manual_dispatch(self):
        dll = _Dll(app=480)
        with self.assertRaisesRegex(steamworks.SteamError, "Project Silverfish app context"):
            steamworks.Steamworks(dll)
        dll.SteamAPI_Shutdown.assert_called_once_with()
        dll.SteamAPI_ManualDispatch_Init.assert_not_called()

    def test_dispatch_correlates_calls_releases_frames_and_ignores_unrelated_events(self):
        dll = _Dll()
        api = steamworks.Steamworks(dll)
        self.addCleanup(api.close)
        self.assertEqual(api.create_lobby(), 24)
        dll.SteamAPI_ISteamMatchmaking_CreateLobby.assert_called_once_with(api._matchmaking, 0, 5)
        self.assertEqual(api.join_lobby(17), 25)
        created = struct.pack("<i4xQ", 1, 42)
        invited = struct.pack("<QQ", 43, 44)
        roster = struct.pack("<QQQI4x", 43, 44, 44, 1)
        dll.results.update({24: created, 25: None})
        dll.callbacks.extend([(703, struct.pack("<QiI", 999, 513, 16)),
                              (703, struct.pack("<QiI", 24, 513, 16)), (333, invited),
                              (703, struct.pack("<QiI", 25, 504, 24)), (500, b"other"),
                              (steamworks.LOBBY_CHAT_UPDATE, roster)])
        self.assertEqual(api.poll_callbacks(), [(513, created, 24), (333, invited, 0), (504, b"", 25),
                                                (steamworks.LOBBY_CHAT_UPDATE, roster, 0)])
        self.assertEqual(dll.SteamAPI_ManualDispatch_FreeLastCallback.call_count, 6)
        self.assertEqual(dll.SteamAPI_ManualDispatch_GetAPICallResult.call_count, 2)

    def test_creates_each_steam_lobby_type_explicitly(self):
        dll = _Dll()
        api = steamworks.Steamworks(dll)
        self.addCleanup(api.close)
        for access, kind in (("invite", 0), ("friends", 1), ("public", 2)):
            api.create_lobby(access=access)
            dll.SteamAPI_ISteamMatchmaking_CreateLobby.assert_called_with(api._matchmaking, kind, 5)

    def test_discarded_search_handle_does_not_dispatch_or_remove_join_results(self):
        dll = _Dll()
        dll.SteamAPI_ISteamMatchmaking_RequestLobbyList.side_effect = (81, 82)
        api = steamworks.Steamworks(dll)
        self.addCleanup(api.close)
        previous = api.request_lobbies("key", "value", limit=4)
        api.discard_lobby_search(previous)
        active = api.request_lobbies("key", "value", limit=4)
        joining = api.join_lobby(17)
        api.discard_lobby_search(joining)
        matches = struct.pack("<I", 1)
        entered = struct.pack("<QIB3xI4x", 17, 0, 0, 1)
        dll.results.update({active: matches, joining: entered})
        dll.callbacks.extend([
            (703, struct.pack("<QiI", previous, 510, 4)),
            (703, struct.pack("<QiI", active, 510, 4)),
            (703, struct.pack("<QiI", joining, 504, 24)),
        ])
        self.assertEqual(api.poll_callbacks(), [(510, matches, active), (504, entered, joining)])
        self.assertEqual(dll.SteamAPI_ManualDispatch_FreeLastCallback.call_count, 3)

    def test_exact_join_result_recovery_consumes_the_manual_dispatch_entry(self):
        dll = _Dll()
        api = steamworks.Steamworks(dll)
        self.addCleanup(api.close)
        joining = api.join_lobby(17)
        self.assertIsNone(api.take_lobby_result(99))
        self.assertIsNone(api.take_lobby_result(joining))
        dll.SteamAPI_ISteamUtils_IsAPICallCompleted.assert_called_once_with(api._utils, joining, ANY)
        dll.SteamAPI_ISteamUtils_GetAPICallResult.assert_not_called()

        entered = struct.pack("<QIB3xI4x", 17, 0, 0, 1)
        dll.results[joining] = entered
        dll.completed.add(joining)
        native_result = dll.SteamAPI_ISteamUtils_GetAPICallResult
        native_result.side_effect = lambda *_: False
        self.assertIsNone(api.take_lobby_result(joining))
        native_result.side_effect = dll.result
        self.assertEqual(api.take_lobby_result(joining), (504, entered, joining))
        native_result.assert_called_with(api._utils, joining, ANY, 24, 504, ANY)
        self.assertIsNone(api.take_lobby_result(joining))

        dll.callbacks.append((703, struct.pack("<QiI", joining, 504, 24)))
        self.assertEqual(api.poll_callbacks(), [])
        dll.SteamAPI_ManualDispatch_GetAPICallResult.assert_not_called()
        dll.SteamAPI_ManualDispatch_FreeLastCallback.assert_called_once_with(api._pipe)

    def test_retired_steam_call_without_a_completion_releases_the_handle(self):
        dll = _Dll()
        api = steamworks.Steamworks(dll)
        self.addCleanup(api.close)
        operation = api.join_lobby(17)

        def retired(_, handle, failed):
            self.assertEqual(handle, operation)
            C.cast(failed, C.POINTER(C.c_bool)).contents.value = True
            return False

        dll.SteamAPI_ISteamUtils_IsAPICallCompleted.side_effect = retired
        self.assertEqual(api.take_lobby_result(operation), (steamworks.LOBBY_ENTER, b"", operation))
        self.assertIsNone(api.take_lobby_result(operation))
        dll.SteamAPI_ISteamUtils_GetAPICallResult.assert_not_called()

        dll.callbacks.append((703, struct.pack("<QiI", operation, steamworks.LOBBY_ENTER, 24)))
        self.assertEqual(api.poll_callbacks(), [])
        dll.SteamAPI_ManualDispatch_GetAPICallResult.assert_not_called()

    def test_unreadable_manual_dispatch_can_recover_the_exact_lobby_result(self):
        dll = _Dll()
        api = steamworks.Steamworks(dll)
        self.addCleanup(api.close)
        operation = api.create_lobby(access="public")
        created = struct.pack("<i4xQ", 1, 109775240000000001)
        dll.results[operation] = created
        dll.completed.add(operation)
        dll.SteamAPI_ManualDispatch_GetAPICallResult.side_effect = lambda *_: False
        notice = (703, struct.pack("<QiI", operation, steamworks.LOBBY_CREATED, 16))

        dll.callbacks.append(notice)
        self.assertEqual(api.poll_callbacks(), [])
        self.assertEqual(api.take_lobby_result(operation), (steamworks.LOBBY_CREATED, created, operation))
        dll.callbacks.append(notice)
        self.assertEqual(api.poll_callbacks(), [])
        dll.SteamAPI_ManualDispatch_GetAPICallResult.assert_called_once()

    def test_create_result_recovery_uses_the_created_callback_layout(self):
        dll = _Dll()
        api = steamworks.Steamworks(dll)
        self.addCleanup(api.close)
        creating = api.create_lobby(access="public")
        created = struct.pack("<i4xQ", 1, 109775240000000001)
        dll.results[creating] = created
        dll.completed.add(creating)

        self.assertEqual(api.take_lobby_result(creating), (513, created, creating))
        dll.SteamAPI_ISteamUtils_GetAPICallResult.assert_called_once_with(api._utils, creating, ANY, 16, 513, ANY)
        dll.callbacks.append((703, struct.pack("<QiI", creating, 513, 16)))
        self.assertEqual(api.poll_callbacks(), [])
        dll.SteamAPI_ManualDispatch_GetAPICallResult.assert_not_called()

    def test_search_result_recovery_ignores_discarded_and_duplicate_callbacks(self):
        dll = _Dll()
        api = steamworks.Steamworks(dll)
        self.addCleanup(api.close)
        request = dll.SteamAPI_ISteamMatchmaking_RequestLobbyList
        request.side_effect = (26, 27)
        old = api.request_lobbies("key", "value", limit=4)
        api.discard_lobby_search(old)
        search = api.request_lobbies("key", "value", limit=4)
        matches = struct.pack("<I", 2)
        dll.results.update({old: struct.pack("<I", 0), search: matches})
        dll.completed.update((old, search))

        self.assertIsNone(api.take_lobby_result(old))
        self.assertEqual(api.take_lobby_result(search), (510, matches, search))
        native_result = dll.SteamAPI_ISteamUtils_GetAPICallResult
        native_result.assert_called_once_with(api._utils, search, ANY, 4, 510, ANY)
        self.assertIsNone(api.take_lobby_result(search))
        dll.callbacks.extend((703, struct.pack("<QiI", handle, 510, 4)) for handle in (old, search))
        self.assertEqual(api.poll_callbacks(), [])
        dll.SteamAPI_ManualDispatch_GetAPICallResult.assert_not_called()

    def test_received_data_is_copied_and_each_message_is_released(self):
        dll = _Dll()
        api = steamworks.Steamworks(dll)
        self.addCleanup(api.close)
        payload = C.create_string_buffer(b"abc\x00def")
        peer = 76561198000000003
        one = steamworks._MessagePrefix(data=C.addressof(payload), size=7, received_at_us=92_100)
        one.peer.data[:8] = peer.to_bytes(8, "little")
        oversized = [steamworks._MessagePrefix(data=C.addressof(payload), size=steamworks.MAX_DATAGRAM + 1)
                     for _ in range(steamworks._MAX_DATAGRAMS - 1)]

        def receive(messages, channel, out, capacity):
            out[0] = C.pointer(one)
            for index, invalid in enumerate(oversized, 1):
                out[index] = C.pointer(invalid)
            return capacity

        dll.SteamAPI_ISteamNetworkingMessages_ReceiveMessagesOnChannel.side_effect = receive
        with patch.object(steamworks, "perf_counter_ns") as poll_clock:
            self.assertEqual(api.receive_datagrams(), ([(peer, b"abc\x00def")], True))
        poll_clock.assert_not_called()
        self.assertEqual(dll.SteamAPI_SteamNetworkingMessage_t_Release.call_count, steamworks._MAX_DATAGRAMS)
        dll.SteamAPI_ISteamNetworkingUtils_GetLocalTimestamp.assert_not_called()
        dll.SteamAPI_ISteamNetworkingUtils_GetLocalTimestamp.return_value = 100_000
        filtered_bytes = len(oversized) * (steamworks.MAX_DATAGRAM + 1)
        sdk_bytes = 7 + filtered_bytes
        with (api.measure_receive_queue() as counters,
              patch.object(steamworks, "perf_counter_ns", side_effect=(1000, 1600, 2000, 2300))):
            self.assertEqual(api.receive_datagrams(), ([(peer, b"abc\x00def")], True))
            with patch.object(api, "_receive", return_value=0):
                self.assertEqual(api.receive_datagrams(), ([], False))
            self.assertEqual(counters, {"sdk_receive_messages": steamworks._MAX_DATAGRAMS,
                                        "sdk_receive_bytes": sdk_bytes, "sdk_receive_polls": 2,
                                        "sdk_receive_filtered_messages": len(oversized),
                                        "sdk_receive_filtered_bytes": filtered_bytes,
                                        "sdk_receive_empty_polls": 1, "sdk_receive_poll_elapsed_ns": 900,
                                        "sdk_receive_queue_samples": 1, "sdk_receive_queue_total_us": 7900,
                                        "sdk_receive_queue_over_5ms": 1, "sdk_receive_queue_over_10ms": 0,
                                        "sdk_receive_queue_over_20ms": 0})
        dll.SteamAPI_ISteamNetworkingUtils_GetLocalTimestamp.assert_called_once_with(api._net_utils)
        self.assertEqual(steamworks._MessagePrefix.received_at_us.offset, 160)
        self.assertEqual(dll.SteamAPI_SteamNetworkingMessage_t_Release.call_count, 2 * steamworks._MAX_DATAGRAMS)

        api._local_network_time = None
        with (api.measure_receive_queue() as counters,
              patch.object(steamworks, "perf_counter_ns", side_effect=(3000, 3400))):
            self.assertEqual(api.receive_datagrams(), ([(peer, b"abc\x00def")], True))
            self.assertEqual(counters, {"sdk_receive_messages": steamworks._MAX_DATAGRAMS,
                                        "sdk_receive_bytes": sdk_bytes, "sdk_receive_polls": 1,
                                        "sdk_receive_filtered_messages": len(oversized),
                                        "sdk_receive_filtered_bytes": filtered_bytes,
                                        "sdk_receive_empty_polls": 0, "sdk_receive_poll_elapsed_ns": 400})
        dll.SteamAPI_ISteamNetworkingUtils_GetLocalTimestamp.assert_called_once_with(api._net_utils)

    def test_presence_cleanup_does_not_modify_another_connect_key(self):
        dll = _Dll()
        dll.SteamAPI_ISteamFriends_GetFriendRichPresence.return_value = b"some-other-mode"
        api = steamworks.Steamworks(dll)
        self.addCleanup(api.close)
        self.assertFalse(api.set_join_presence(17))
        dll.SteamAPI_ISteamFriends_SetRichPresence.assert_not_called()
        dll.SteamAPI_ISteamFriends_GetFriendRichPresence.return_value = b""
        self.assertTrue(api.set_join_presence(17))
        dll.SteamAPI_ISteamFriends_SetRichPresence.assert_called_once_with(2, b"connect", b"+connect_lobby 17")
        dll.SteamAPI_ISteamFriends_GetFriendRichPresence.return_value = b"a-replacement"
        self.assertTrue(api.set_join_presence(None))
        self.assertEqual(dll.SteamAPI_ISteamFriends_SetRichPresence.call_count, 1)

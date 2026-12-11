import asyncio
from hashlib import sha256
import secrets
import struct
import unittest
from unittest.mock import Mock, patch

from tools.silverfish import link, steam_transport as relay, steamworks
from tools.silverfish.steam_transport import (
    SteamBuildMismatch,
    SteamLobbyUnavailable,
    SteamTransport,
    SteamTransportError,
    _CALLBACK_CREATED,
    _CALLBACK_ENTER,
    _CALLBACK_MATCH_LIST,
    _CALLBACK_FRIEND_JOIN,
    _CALLBACK_INVITE,
    _CALLBACK_SESSION_REQUEST,
    _BUILD_KEY,
    _HEADER,
    _MAGIC,
    _METADATA_KEY,
    parse_launch_lobby,
)


FINGERPRINT = "a7" * 32
BUILD = "b8" * 32
VERSION = "rc-b8b8b8b"
HOST = 76561198000000001
GUEST = 76561198000000002
OUTSIDER = 76561198000000003
LOBBY = 109775240000000001


class Platform:
    def __init__(self):
        self.clients = {}
        self.owner = HOST
        self.members = set()
        self.metadata = {}

    def client(self, peer):
        client = FakeSteam(self, peer)
        self.clients[peer] = client
        return client


class FakeSteam:
    def __init__(self, platform, peer):
        self.platform, self.local_id = platform, peer
        self.callbacks, self.messages = [], []
        self.left, self.accepted, self.closed_channels = [], [], []
        self.discarded_searches = []
        self.completed_lobbies = {}
        self.presence = self.invited = None
        self.closed = False
        self.overlay = True
        self.lobby_access = None

    def create_lobby(self, *, access):
        self.lobby_access = access
        self.platform.members.add(self.local_id)
        self.callbacks.append((_CALLBACK_CREATED, struct.pack("<i4xQ", 1, LOBBY), 25))
        return 25

    def join_lobby(self, lobby):
        self.platform.members.add(self.local_id)
        self.callbacks.append((_CALLBACK_ENTER, struct.pack("<QIB3xI4x", lobby, 0, 0, 1), 26))
        return 26

    def take_lobby_result(self, handle):
        return self.completed_lobbies.pop(handle, None)

    def leave_lobby(self, lobby):
        self.left.append(lobby)
        self.platform.members.discard(self.local_id)

    def lobby_owner(self, lobby):
        return self.platform.owner if self.local_id in self.platform.members else 0

    def lobby_members(self, lobby):
        return self.platform.members.copy()

    def lobby_data(self, lobby, key):
        return self.platform.metadata.get(key, "")

    def persona_name(self):
        return "Fixture Host"

    def friend_name(self, peer):
        return "Fixture Guest" if peer == GUEST else "Fixture Host"

    def small_avatar_rgba(self, peer):
        return bytes((255, 192, 96, 255)) * 1024 if peer == GUEST else b""

    def request_lobbies(self, key, value, *, limit):
        count = int(self.platform.metadata.get(key) == value)
        self.callbacks.append((_CALLBACK_MATCH_LIST, struct.pack("<I", count), 27))
        return 27

    def discard_lobby_search(self, handle):
        self.discarded_searches.append(handle)

    def list_lobbies(self, count):
        return (LOBBY,) if count else ()

    def set_lobby_data(self, lobby, key, value):
        self.platform.metadata[key] = value
        return True

    def set_join_presence(self, lobby):
        self.presence = lobby
        return True

    def show_invites(self, lobby):
        self.invited = lobby
        return self.overlay

    def callback_peer(self, data):
        return int.from_bytes(data, "little")

    def accept_messages(self, peer):
        self.accepted.append(peer)
        return True

    def send_datagram(self, peer, data):
        target = self.platform.clients[peer]
        if self.local_id not in target.accepted:
            target.callbacks.append((_CALLBACK_SESSION_REQUEST, self.local_id.to_bytes(8, "little"), 0))
        target.messages.append((self.local_id, data))
        return True

    def close_messages(self, peer):
        self.closed_channels.append(peer)

    def poll_callbacks(self):
        callbacks, self.callbacks = self.callbacks, []
        return callbacks

    def receive_datagrams(self):
        capacity = steamworks._MAX_DATAGRAMS
        messages, self.messages = self.messages[:capacity], self.messages[capacity:]
        return messages, len(messages) == capacity

    def close(self):
        self.closed = True


class Inbox(asyncio.DatagramProtocol):
    def __init__(self):
        self.packets = asyncio.Queue()

    def datagram_received(self, data, address):
        self.packets.put_nowait((data, address))

    async def receive(self):
        return await asyncio.wait_for(self.packets.get(), 1)


class SteamTransportTests(unittest.IsolatedAsyncioTestCase):
    def test_receive_filter_counters_are_opt_in_and_exclude_local_delivery_failures(self):
        platform = Platform()
        api = platform.client(HOST)
        transport = SteamTransport(api, build=BUILD, version=VERSION)
        transport.lobby, transport._host, transport._owner = LOBBY, ("127.0.0.1", 9123), HOST
        transport._members.update((HOST, GUEST))
        accepted = _HEADER.pack(_MAGIC, LOBBY, 1) + b"current lobby"
        filters = {
            "size": (GUEST, accepted[:_HEADER.size]),
            "peer": (OUTSIDER, accepted),
            "header": (GUEST, _HEADER.pack(_MAGIC, LOBBY, 0) + b"old header"),
            "lobby": (GUEST, _HEADER.pack(_MAGIC, LOBBY + 1, 1) + b"previous lobby"),
        }

        for peer, packet in filters.values():
            transport._receive(peer, packet)
        self.assertFalse(any(key.startswith("receive_filtered") for key in transport.pressure_counters()))

        with transport.measure_peer_traffic(), patch.object(
                transport, "_forward_incoming", side_effect=(True, False)) as forward:
            for peer, packet in filters.values():
                transport._receive(peer, packet)
            transport._receive(GUEST, accepted)
            transport._receive(GUEST, accepted)
            self.assertEqual(forward.call_count, 2)
            pressure = transport.pressure_counters()
            for reason, (_, packet) in filters.items():
                self.assertEqual(pressure[f"receive_filtered_{reason}_messages"], 1)
                self.assertEqual(pressure[f"receive_filtered_{reason}_bytes"], len(packet))
            self.assertEqual(pressure["receive_unforwarded_messages"], 1)
            self.assertEqual(pressure["receive_unforwarded_bytes"], len(accepted))
            self.assertEqual(transport.traffic_counters()[2:4], (2, 2 * len(accepted)))
            self.assertEqual(transport.peer_traffic_counters(), {"1": (0, 0, 2, 2 * len(accepted))})

        self.assertFalse(any(key.startswith("receive_filtered") for key in transport.pressure_counters()))

    async def test_full_sdk_batches_drain_promptly_with_callback_and_timer_budget(self):
        platform = Platform()
        api = platform.client(HOST)
        tunnel = SteamTransport(api, build=BUILD, version=VERSION)
        tunnel.lobby, tunnel._host, tunnel._owner = LOBBY, ("127.0.0.1", 9123), HOST
        peers = tuple(GUEST + index for index in range(4))
        platform.members.update((HOST, *peers))
        batch_size = steamworks._MAX_DATAGRAMS
        full_budget = batch_size * relay._MAX_DRAIN_BATCHES
        burst = [(peers[index % 4], _HEADER.pack(_MAGIC, LOBBY, index % 4 + 1) + index.to_bytes(2, "big"))
                 for index in range(2 * full_budget + 1)]
        burst.append((GUEST, _HEADER.pack(_MAGIC, LOBBY + 2, 1) + b"wrong lobby"))
        arrived, delays, callbacks = [], [], []
        now = 0.0

        def forward(payload):
            arrived.append((int.from_bytes(payload, "big"), now))
            if len(arrived) == full_budget:
                self.assertEqual(tunnel.pending_invites.qsize(), 1)

        for token, peer in enumerate(peers, 1):
            tunnel._host_flows[peer, token] = relay._HostFlow(Mock(sendto=Mock(side_effect=forward)), now)

        def read_batch():
            packets = burst[:batch_size]
            del burst[:batch_size]
            return packets, len(packets) == batch_size

        def poll_callbacks():
            callbacks.append(len(arrived))
            if len(arrived) == full_budget - batch_size:
                return [(_CALLBACK_INVITE, struct.pack("<QQ", LOBBY + 1, GUEST), 0)]
            return []

        async def sleep(interval):
            nonlocal now
            delays.append(interval)
            now += interval
            if not burst:
                tunnel.close()

        with (patch.object(api, "receive_datagrams", side_effect=read_batch),
              patch.object(api, "poll_callbacks", side_effect=poll_callbacks),
              patch.object(tunnel, "_refresh_roster", wraps=tunnel._refresh_roster) as roster,
              patch.object(relay.time, "monotonic", side_effect=lambda: now),
              patch.object(relay.asyncio, "sleep", side_effect=sleep)):
            await tunnel.run()

        self.assertEqual([index for index, _ in arrived], list(range(2 * full_budget + 1)))
        self.assertEqual(arrived[full_budget - 1][1], 0)
        self.assertEqual(arrived[2 * full_budget - 1][1], relay._ACTIVE_RECEIVE_POLL_INTERVAL)
        self.assertEqual(arrived[-1][1], 2 * relay._ACTIVE_RECEIVE_POLL_INTERVAL)
        drain_delays = [0] * (relay._MAX_DRAIN_BATCHES - 1) + [relay._ACTIVE_RECEIVE_POLL_INTERVAL]
        self.assertEqual(delays, 2 * drain_delays + [relay._ACTIVE_RECEIVE_POLL_INTERVAL])
        self.assertEqual(callbacks, list(range(0, full_budget, batch_size))
                         + list(range(full_budget + batch_size, 2 * full_budget, batch_size)))
        self.assertEqual(tunnel.received_messages, 2 * full_budget + 1)
        self.assertEqual(tunnel.pressure_counters(), {
            "send_rejected_messages": 0, "send_rejected_bytes": 0,
            "full_receive_batches": 2 * relay._MAX_DRAIN_BATCHES, "receive_drain_budget_hits": 2,
            "receive_unforwarded_messages": 0, "receive_unforwarded_bytes": 0,
        })
        self.assertEqual(tunnel.pending_invites.get_nowait().lobby, LOBBY + 1)
        roster.assert_called_once()

    async def test_relay_capture_attributes_burst_work_without_counting_idle_wait(self):
        platform = Platform()
        api = platform.client(HOST)
        tunnel = SteamTransport(api, build=BUILD, version=VERSION)
        tunnel.lobby, tunnel._host, tunnel._owner = LOBBY, ("127.0.0.1", 9123), HOST
        platform.members.update((HOST, GUEST))
        packet = _HEADER.pack(_MAGIC, LOBBY, 1)
        clock_ns = 0
        frames, delivered = [], []

        def poll():
            nonlocal clock_ns
            clock_ns += 2_000_000
            return []

        def read():
            nonlocal clock_ns
            clock_ns += 1_000_000
            if not frames:
                return [(GUEST, packet + b"queued")], True
            return [], False

        def forward(payload):
            nonlocal clock_ns
            clock_ns += 3_000_000
            delivered.append(payload)

        async def sleep(interval):
            nonlocal clock_ns
            frames.append(interval)
            clock_ns += 50_000_000
            if len(frames) == 2:
                tunnel.close()

        tunnel._host_flows[GUEST, 1] = relay._HostFlow(
            Mock(sendto=forward), relay.time.monotonic())
        with (tunnel.measure_peer_traffic(),
              patch.object(api, "poll_callbacks", side_effect=poll),
              patch.object(api, "receive_datagrams", side_effect=read),
              patch.object(relay.time, "perf_counter_ns", side_effect=lambda: clock_ns),
              patch.object(relay.asyncio, "sleep", side_effect=sleep)):
            await tunnel.run()
            pressure = tunnel.pressure_counters()
            self.assertEqual(pressure["relay_lobby_work_ns"], 4_000_000)
            self.assertEqual(pressure["relay_receive_work_ns"], 2_000_000)
            self.assertEqual(pressure["relay_forward_work_ns"], 3_000_000)
            self.assertEqual(pressure["relay_turns_over_5ms"], 1)
        self.assertEqual(delivered, [b"queued"])
        self.assertNotIn("relay_lobby_work_ns", tunnel.pressure_counters())

    async def test_sdk_filtered_batch_drains_and_refreshes_roster_before_reading_again(self):
        platform = Platform()
        api = platform.client(HOST)
        tunnel = SteamTransport(api, build=BUILD, version=VERSION)
        tunnel.lobby, tunnel._host, tunnel._owner = LOBBY, ("127.0.0.1", 9123), HOST
        platform.members.update((HOST, GUEST))
        current = Mock()
        tunnel._host_flows[GUEST, 1] = relay._HostFlow(current, relay.time.monotonic())
        waits = []
        now = 1.
        packet = _HEADER.pack(_MAGIC, LOBBY, 1)
        update = struct.pack("<QQQI4x", LOBBY, OUTSIDER, OUTSIDER, 1)

        def read():
            if not waits:
                return [(GUEST, packet + b"first")], True
            self.assertEqual(waits, [0])
            self.assertIn(OUTSIDER, tunnel._members)
            return [(GUEST, packet + b"second")], False

        async def sleep(interval):
            nonlocal now
            waits.append(interval)
            now += interval
            if interval == 0:
                platform.members.add(OUTSIDER)
                api.callbacks.append((steamworks.LOBBY_CHAT_UPDATE, update, 0))
            else:
                tunnel.close()

        with (patch.object(api, "receive_datagrams", side_effect=read),
              patch.object(relay.time, "monotonic", side_effect=lambda: now),
              patch.object(relay.asyncio, "sleep", side_effect=sleep)):
            await tunnel.run()
        self.assertEqual([call.args for call in current.sendto.call_args_list], [(b"first",), (b"second",)])
        self.assertEqual(waits, [0, relay._ACTIVE_RECEIVE_POLL_INTERVAL])
        self.assertEqual(tunnel.pressure_counters()["full_receive_batches"], 1)

    async def test_active_message_poll_runs_between_regular_callback_frames(self):
        for connected in (False, True):
            with self.subTest(connected=connected):
                platform = Platform()
                api = platform.client(HOST)
                tunnel = SteamTransport(api, build=BUILD, version=VERSION)
                tunnel.lobby, tunnel._host, tunnel._owner = LOBBY, ("127.0.0.1", 9123), HOST
                platform.members.add(HOST)
                if connected:
                    platform.members.add(GUEST)
                callbacks, receives = [], []
                now = 0.

                def receive():
                    receives.append(round(now, 5))
                    return [], False

                def poll():
                    callbacks.append(round(now, 4))
                    return []

                async def sleep(delay):
                    nonlocal now
                    now += delay
                    if now > .022:
                        tunnel.close()

                with (patch.object(api, "receive_datagrams", side_effect=receive),
                      patch.object(api, "poll_callbacks", side_effect=poll),
                      patch.object(relay.time, "monotonic", side_effect=lambda: now),
                      patch.object(relay.asyncio, "sleep", side_effect=sleep)):
                    await tunnel.run()

                self.assertEqual(callbacks, [0., .01, .02])
                active_receives = [round(step * .00125, 5) for step in range(18)]
                self.assertEqual(receives, active_receives if connected else callbacks)

    async def test_slow_new_peer_socket_does_not_delay_an_established_peer(self):
        platform = Platform()
        api = platform.client(HOST)
        tunnel = SteamTransport(api, build=BUILD, version=VERSION)
        tunnel.lobby, tunnel._host, tunnel._owner = LOBBY, ("127.0.0.1", 9123), HOST
        platform.members.update((HOST, GUEST, OUTSIDER))
        established = Mock()
        tunnel._host_flows[GUEST, 1] = relay._HostFlow(established, relay.time.monotonic())
        pending = Mock()
        started = asyncio.Event()
        release = asyncio.Event()

        async def open_endpoint(protocol, *, remote_addr):
            self.assertEqual(remote_addr, tunnel._host)
            started.set()
            await release.wait()
            return pending, protocol()

        incoming = [bytes([index]) for index in range(relay._MAX_OPENING_PACKETS + 1)]
        api.messages.extend((OUTSIDER, _HEADER.pack(_MAGIC, LOBBY, 2) + payload) for payload in incoming)
        api.messages.append((GUEST, _HEADER.pack(_MAGIC, LOBBY, 1) + b"combat"))
        with patch.object(asyncio.get_running_loop(), "create_datagram_endpoint", side_effect=open_endpoint) as bind:
            runner = asyncio.create_task(tunnel.run())
            try:
                await asyncio.wait_for(started.wait(), 1)
                established.sendto.assert_called_once_with(b"combat")
                pending.sendto.assert_not_called()
                task = tunnel._opening_host_flows[OUTSIDER, 2].task
                release.set()
                await asyncio.wait_for(asyncio.shield(task), 1)
                self.assertIs(tunnel._host_flows[OUTSIDER, 2].transport, pending)
                self.assertEqual([call.args[0] for call in pending.sendto.call_args_list], incoming[:-1])
                self.assertEqual(tunnel.pressure_counters()["receive_unforwarded_messages"], 1)
                self.assertEqual(tunnel.pressure_counters()["receive_unforwarded_bytes"], _HEADER.size + 1)
                bind.assert_awaited_once()
            finally:
                tunnel.close()
                await asyncio.wait_for(runner, 1)

    async def test_roster_removal_discards_a_socket_that_completes_after_cancellation(self):
        platform = Platform()
        api = platform.client(HOST)
        tunnel = SteamTransport(api, build=BUILD, version=VERSION)
        tunnel.lobby, tunnel._host, tunnel._owner = LOBBY, ("127.0.0.1", 9123), HOST
        platform.members.update((HOST, GUEST))
        tunnel._refresh_roster()
        self.addCleanup(tunnel.close)
        started = asyncio.Event()
        late = Mock()

        async def bind(protocol, **_):
            started.set()
            try:
                await asyncio.Future()
            except asyncio.CancelledError:
                return late, protocol()

        packet = _HEADER.pack(_MAGIC, LOBBY, 1) + b"old session"
        with patch.object(asyncio.get_running_loop(), "create_datagram_endpoint", side_effect=bind):
            tunnel._receive(GUEST, packet)
            opening = tunnel._opening_host_flows[GUEST, 1]
            await asyncio.wait_for(started.wait(), 1)
            platform.members.remove(GUEST)
            tunnel._callback(steamworks.LOBBY_CHAT_UPDATE,
                             struct.pack("<QQQI4x", LOBBY + 1, GUEST, GUEST, 2), 0)
            self.assertIs(tunnel._opening_host_flows[GUEST, 1], opening)
            tunnel._callback(steamworks.LOBBY_CHAT_UPDATE, b"short callback", 0)
            self.assertIs(tunnel._opening_host_flows[GUEST, 1], opening)
            tunnel._callback(steamworks.LOBBY_CHAT_UPDATE, struct.pack("<QQQI4x", LOBBY, GUEST, GUEST, 2), 0)
            self.assertFalse(tunnel._opening_host_flows)
            self.assertNotIn(GUEST, tunnel._members)
            # A quick rejoin cannot make the previous opening eligible again.
            platform.members.add(GUEST)
            tunnel._callback(steamworks.LOBBY_CHAT_UPDATE, struct.pack("<QQQI4x", LOBBY, GUEST, GUEST, 1), 0)
            await asyncio.wait_for(asyncio.shield(opening.task), 1)
        late.abort.assert_called_once()
        late.sendto.assert_not_called()
        self.assertNotIn((GUEST, 1), tunnel._host_flows)
        self.assertEqual(tunnel.pressure_counters()["receive_unforwarded_messages"], 1)
        self.assertEqual(tunnel.pressure_counters()["receive_unforwarded_bytes"], len(packet))

    async def test_departure_cancels_a_pending_write_on_the_retired_windows_relay(self):
        loop = asyncio.get_running_loop()
        proactor = getattr(loop, "_proactor", None)
        if proactor is None:
            self.skipTest("This regression uses the Windows Proactor datagram transport")
        sink, _ = await loop.create_datagram_endpoint(Inbox, local_addr=("127.0.0.1", 0))
        self.addCleanup(sink.abort)
        platform = Platform()
        tunnel = SteamTransport(platform.client(HOST), build=BUILD, version=VERSION)
        self.addCleanup(tunnel.close)
        tunnel.lobby, tunnel._host, tunnel._owner = LOBBY, sink.get_extra_info("sockname"), HOST
        platform.members.update((HOST, GUEST))
        tunnel._refresh_roster()
        write = loop.create_future()
        key = GUEST, 1
        with patch.object(proactor, "send", return_value=write):
            tunnel._receive(GUEST, _HEADER.pack(_MAGIC, LOBBY, 1) + b"old game packet")
            await asyncio.wait_for(tunnel._opening_host_flows[key].task, 1)
        endpoint = tunnel._host_flows[key].transport
        self.addCleanup(endpoint.abort)
        sock = endpoint.get_extra_info("socket")
        self.assertIs(endpoint._write_fut, write)
        platform.members.remove(GUEST)
        tunnel._callback(steamworks.LOBBY_CHAT_UPDATE, struct.pack("<QQQI4x", LOBBY, GUEST, GUEST, 2), 0)
        self.assertNotIn(key, tunnel._host_flows)
        self.assertTrue(write.cancelled())
        await asyncio.sleep(0)
        self.assertEqual(sock.fileno(), -1)

    async def test_retry_reuses_timed_out_join_and_recovers_its_missing_callback(self):
        platform = Platform()
        host = await self.start(platform.client(HOST))
        api = platform.client(GUEST)
        guest = await self.start(api)
        await host.host(9123, fingerprint=FINGERPRINT)

        with patch.object(api, "join_lobby", return_value=81) as join:
            with patch("tools.silverfish.steam_transport._LOBBY_TIMEOUT", 0):
                for _ in range(2):
                    with self.assertRaisesRegex(SteamTransportError, "did not answer the lobby request"):
                        await guest.join(LOBBY)
                    guest.leave()
            self.assertIsNone(guest.lobby)
            self.assertEqual(join.call_count, 1)
            with self.assertRaisesRegex(SteamTransportError, "finishing a previous lobby request"):
                await guest.join(LOBBY + 1)

            # Steam leaves a completed, retrievable result without the dispatch notification.
            retry = asyncio.create_task(guest.join(LOBBY))
            await asyncio.sleep(0)
            self.assertTrue(guest._opening)
            platform.members.add(GUEST)
            entered = struct.pack("<QIB3xI4x", LOBBY, 0, 0, 1)
            api.completed_lobbies[81] = _CALLBACK_ENTER, entered, 81
            route = await asyncio.wait_for(retry, 2)
            self.assertEqual((route.lobby, route.fingerprint), (LOBBY, FINGERPRINT))
            join.assert_called_once_with(LOBBY)

            # A result delivered later and an uncorrelated broadcast cannot remove membership.
            api.callbacks.extend(((_CALLBACK_ENTER, entered, 81), (_CALLBACK_ENTER, entered, 0)))
            async with asyncio.timeout(2):
                while api.callbacks:
                    await asyncio.sleep(.01)
            self.assertEqual(guest.lobby, LOBBY)
            self.assertIn(GUEST, platform.members)
            self.assertEqual(api.left, [])

    async def test_expired_join_allows_a_new_lobby_and_recovers_if_a_late_entry_displaces_it(self):
        platform = Platform()
        host = await self.start(platform.client(HOST))
        api = platform.client(GUEST)
        guest = await self.start(api)
        await host.host(9123, fingerprint=FINGERPRINT, access="public")
        listing, = await guest.public_lobbies()
        older_lobby = LOBBY + 1
        with (patch.object(api, "join_lobby", return_value=81), patch.object(relay, "_LOBBY_TIMEOUT", 0)):
            with self.assertRaisesRegex(SteamLobbyUnavailable, "did not answer the lobby request"):
                await guest.join(older_lobby)
        self.assertTrue(guest.waiting_for_lobby_callback(LOBBY))
        guest._calls[81].reuse_until = 0
        self.assertFalse(guest.waiting_for_lobby_callback(LOBBY))
        route = await guest.join(LOBBY, public_listing=listing)
        endpoint = guest._guest

        async with guest.maintain_guest_relay(route):
            # A late entry for another regular Steam lobby can take the guest
            # out of the newer lobby. The SDK need not send a separate chat event.
            platform.members.remove(GUEST)
            result = struct.pack("<QIB3xI4x", older_lobby, 0, 0, 1)
            guest._callback(_CALLBACK_ENTER, result, 81)
            self.assertEqual(api.left[0], older_lobby)
            self.assertIsNone(guest.lobby)
            self.assertIs(guest._guest, endpoint)
            async with asyncio.timeout(2):
                while not guest._allowed(HOST):
                    await asyncio.sleep(.01)
            self.assertEqual(guest.lobby, LOBBY)
            self.assertIs(guest._guest, endpoint)
            self.assertEqual(guest._guest.get_extra_info("sockname"), (route.host, route.port))
            self.assertEqual(platform.members, {HOST, GUEST})

    async def test_late_entry_to_the_retry_lobby_survives_both_callback_orders(self):
        platform = Platform()
        host = await self.start(platform.client(HOST))
        api = platform.client(GUEST)
        guest = await self.start(api)
        await host.host(9123, fingerprint=FINGERPRINT)
        entered = struct.pack("<QIB3xI4x", LOBBY, 0, 0, 1)
        for first in ("original", "retry"):
            with self.subTest(first=first), patch.object(api, "join_lobby", side_effect=(81, 82)) as join:
                with patch.object(relay, "_LOBBY_TIMEOUT", 0):
                    with self.assertRaisesRegex(SteamLobbyUnavailable, "did not answer the lobby request"):
                        await guest.join(LOBBY)
                guest._calls[81].reuse_until = 0
                joining = asyncio.create_task(guest.join(LOBBY))
                await asyncio.sleep(0)
                self.assertEqual(join.call_count, 2)
                platform.members.add(GUEST)
                order = (81, 82) if first == "original" else (82, 81)
                left_before = list(api.left)
                for handle in order:
                    guest._callback(_CALLBACK_ENTER, entered, handle)
                route = await joining
                self.assertEqual((route.lobby, route.fingerprint), (LOBBY, FINGERPRINT))
                self.assertEqual(api.left, left_before)
                self.assertEqual(platform.members, {HOST, GUEST})
                guest.leave()

    async def test_retired_steam_join_allows_a_fresh_public_join(self):
        platform = Platform()
        host = await self.start(platform.client(HOST))
        api = platform.client(GUEST)
        guest = await self.start(api)
        await host.host(9123, fingerprint=FINGERPRINT, access="public")
        listing, = await guest.public_lobbies()

        with patch.object(api, "join_lobby", return_value=81) as join:
            attempt = asyncio.create_task(guest.join(listing.lobby, public_listing=listing))
            await asyncio.sleep(0)
            join.assert_called_once_with(listing.lobby)
            api.completed_lobbies[81] = _CALLBACK_ENTER, b"", 81
            with self.assertRaisesRegex(relay.SteamLobbyUnavailable, "Steam did not return a lobby entry result"):
                await asyncio.wait_for(attempt, 2)

        self.assertFalse(guest.waiting_for_lobby_callback(listing.lobby))
        self.assertIsNone(guest.lobby)
        self.assertEqual(api.left, [])
        route = await guest.join(listing.lobby, public_listing=listing)
        self.assertEqual((route.lobby, route.fingerprint), (listing.lobby, FINGERPRINT))
        self.assertIn(GUEST, platform.members)

    async def test_recovered_late_join_without_waiter_leaves_exact_lobby_and_allows_fresh_join(self):
        platform = Platform()
        host = await self.start(platform.client(HOST))
        api = platform.client(GUEST)
        guest = await self.start(api)
        await host.host(9123, fingerprint=FINGERPRINT)
        with (patch.object(api, "join_lobby", return_value=81),
              patch("tools.silverfish.steam_transport._LOBBY_TIMEOUT", 0)):
            with self.assertRaisesRegex(SteamTransportError, "did not answer the lobby request"):
                await guest.join(LOBBY)
        guest.leave()
        platform.members.add(GUEST)
        api.completed_lobbies[81] = _CALLBACK_ENTER, struct.pack("<QIB3xI4x", LOBBY, 0, 0, 1), 81
        async with asyncio.timeout(2):
            while not api.left:
                await asyncio.sleep(.01)
        self.assertEqual(api.left, [LOBBY])
        self.assertNotIn(GUEST, platform.members)
        self.assertEqual((await guest.join(LOBBY)).lobby, LOBBY)
        self.assertIn(GUEST, platform.members)

    async def test_host_publishes_public_lobby_from_completed_create_without_callback(self):
        platform = Platform()
        api = platform.client(HOST)
        host = await self.start(api)
        guest = await self.start(platform.client(GUEST))
        with patch.object(api, "create_lobby", return_value=81) as create, patch.object(relay, "_LOBBY_TIMEOUT", .6):
            platform.members.add(HOST)
            api.completed_lobbies[81] = _CALLBACK_CREATED, struct.pack("<i4xQ", 1, LOBBY), 81
            self.assertEqual(await host.host(9123, fingerprint=FINGERPRINT, access="public"), LOBBY)
            create.assert_called_once_with(access="public")

        row, = await guest.public_lobbies()
        self.assertEqual(row.lobby, LOBBY)
        self.assertEqual((await guest.join(row.lobby, public_listing=row)).fingerprint, FINGERPRINT)
        self.assertTrue(host.show_invites())
        self.assertEqual(api.left, [])

    async def test_public_host_waits_for_membership_after_the_create_callback(self):
        platform = Platform()
        api = platform.client(HOST)
        host = await self.start(api)
        guest = await self.start(platform.client(GUEST))
        owner_read, roster_read = asyncio.Event(), asyncio.Event()
        snapshot = {"owner": 0, "members": set()}

        def owner(lobby):
            self.assertEqual(lobby, LOBBY)
            owner_read.set()
            return snapshot["owner"]

        def members(lobby):
            self.assertEqual(lobby, LOBBY)
            roster_read.set()
            return snapshot["members"].copy()

        with (patch.object(api, "lobby_owner", side_effect=owner),
              patch.object(api, "lobby_members", side_effect=members),
              patch.object(relay, "_ROSTER_INTERVAL", .01),
              patch.object(relay, "_LOBBY_TIMEOUT", .5)):
            task = asyncio.create_task(host.host(9123, fingerprint=FINGERPRINT, access="public"))
            try:
                await asyncio.wait_for(owner_read.wait(), .5)
                if task.done():
                    await task
                self.assertEqual(platform.metadata, {})
                self.assertIsNone(api.presence)
                self.assertEqual(api.left, [])

                snapshot["owner"] = HOST
                await asyncio.wait_for(roster_read.wait(), .5)
                if task.done():
                    await task
                self.assertEqual(platform.metadata, {})
                self.assertEqual(api.left, [])

                snapshot["members"].add(HOST)
                self.assertEqual(await asyncio.wait_for(task, .5), LOBBY)
            finally:
                if not task.done():
                    task.cancel()
                    await asyncio.gather(task, return_exceptions=True)

        listing, = await guest.public_lobbies()
        route = await guest.join(listing.lobby, public_listing=listing)
        self.assertEqual((route.peer_id, route.fingerprint), (HOST, FINGERPRINT))
        self.assertEqual(api.presence, LOBBY)
        self.assertTrue(host.show_invites())
        self.assertEqual(api.left, [])

    async def test_host_refuses_confirmed_different_owner_before_advertising(self):
        platform = Platform()
        platform.owner = GUEST
        api = platform.client(HOST)
        host = await self.start(api)

        with self.assertRaisesRegex(SteamTransportError, "owner"):
            await host.host(9123, fingerprint=FINGERPRINT, access="public")

        self.assertIsNone(host.lobby)
        self.assertEqual(platform.metadata, {})
        self.assertIsNone(api.presence)
        self.assertEqual(api.left, [LOBBY])

    async def test_unconfirmed_host_membership_times_out_and_can_host_again(self):
        platform = Platform()
        api = platform.client(HOST)
        host = await self.start(api)
        with (patch.object(api, "lobby_members", return_value=set()),
              patch.object(relay, "_ROSTER_INTERVAL", .01),
              patch.object(relay, "_LOBBY_TIMEOUT", .2)):
            with self.assertRaisesRegex(SteamLobbyUnavailable, "confirmed the new lobby membership"):
                await host.host(9123, fingerprint=FINGERPRINT, access="public")

        self.assertIsNone(host.lobby)
        self.assertEqual(api.left, [LOBBY])
        self.assertEqual(platform.metadata, {})
        self.assertIsNone(api.presence)
        self.assertEqual(await host.host(9123, fingerprint=FINGERPRINT, access="invite"), LOBBY)
        self.assertTrue(host.show_invites())
        self.assertIsNone(api.presence)

    async def test_late_create_without_waiter_releases_only_the_abandoned_lobby(self):
        platform = Platform()
        api = platform.client(HOST)
        host = await self.start(api)
        abandoned_lobby = LOBBY + 1
        with patch.object(api, "create_lobby", return_value=81), patch.object(relay, "_LOBBY_TIMEOUT", 0):
            with self.assertRaisesRegex(SteamTransportError, "did not answer the lobby request"):
                await host.host(9123, fingerprint=FINGERPRINT, access="public")

        platform.members.add(HOST)
        created = struct.pack("<i4xQ", 1, abandoned_lobby)
        api.completed_lobbies[81] = _CALLBACK_CREATED, created, 81
        async with asyncio.timeout(.8):
            while not api.left:
                await asyncio.sleep(.01)
        self.assertEqual(api.left, [abandoned_lobby])
        self.assertIsNone(api.presence)
        self.assertEqual(await host.host(9123, fingerprint=FINGERPRINT, access="invite"), LOBBY)
        host._callback(_CALLBACK_CREATED, created, 81)
        self.assertEqual(host.lobby, LOBBY)
        self.assertTrue(host.show_invites())
        self.assertIsNone(api.presence)
        self.assertEqual(api.left, [abandoned_lobby])

    async def test_completed_public_search_recovers_a_missing_steam_callback(self):
        platform = Platform()
        host = await self.start(platform.client(HOST))
        api = platform.client(GUEST)
        guest = await self.start(api)
        await host.host(9123, fingerprint=FINGERPRINT, access="public")

        old_search, active_search = 80, 81
        matches = struct.pack("<I", 1)
        api.completed_lobbies[active_search] = _CALLBACK_MATCH_LIST, matches, active_search
        api.callbacks.append((_CALLBACK_MATCH_LIST, struct.pack("<I", 0), old_search))
        with (patch.object(api, "request_lobbies", return_value=active_search),
              patch.object(relay, "_SEARCH_TIMEOUT", .8)):
            listed, = await guest.public_lobbies()

        self.assertEqual((listed.lobby, listed.version, listed.compatible), (LOBBY, VERSION, True))
        self.assertEqual(api.discarded_searches, [active_search])
        self.assertNotIn(active_search, api.completed_lobbies)
        api.callbacks.append((_CALLBACK_MATCH_LIST, matches, active_search))
        route = await guest.join(LOBBY, public_listing=listed)
        self.assertEqual((route.lobby, route.fingerprint), (LOBBY, FINGERPRINT))

    async def test_timed_out_lobby_search_discards_its_handle_and_can_retry(self):
        api = Platform().client(GUEST)
        guest = await self.start(api)
        with (patch.object(api, "request_lobbies", return_value=81),
              patch("tools.silverfish.steam_transport._SEARCH_TIMEOUT", 0)):
            with self.assertRaisesRegex(SteamTransportError, "did not return a lobby list"):
                await guest.public_lobbies()
        self.assertEqual(api.discarded_searches, [81])
        self.assertEqual(await guest.public_lobbies(), ())

    async def test_steam_lobby_access_controls_friend_join_presence_without_disabling_invites(self):
        api = Platform().client(HOST)
        host = await self.start(api)
        for access in ("invite", "friends", "public"):
            with self.subTest(access=access):
                await host.host(32124, fingerprint="d" * 64, access=access)
                self.assertEqual(api.lobby_access, access)
                self.assertEqual(api.presence, None if access == "invite" else LOBBY)
                self.assertTrue(host.show_invites())
                self.assertEqual(api.invited, LOBBY)
                host.leave()
                self.assertIsNone(api.presence)

    async def test_transient_join_presence_errors_recover_through_an_invite_only_rehost(self):
        platform = Platform()
        api = platform.client(HOST)
        host = await self.start(api)
        replacement = LOBBY + 1
        publish_failed = withdraw_failed = False
        attempts = []
        record = api.set_join_presence

        def presence(lobby):
            nonlocal publish_failed, withdraw_failed
            attempts.append(lobby)
            if lobby == LOBBY and not publish_failed:
                publish_failed = True
                raise OSError("Steam temporarily unavailable")
            if lobby is None and not withdraw_failed:
                withdraw_failed = True
                return False
            return record(lobby)

        def rehost(*, access):
            self.assertEqual(access, "invite")
            platform.members.add(HOST)
            api.callbacks.append((_CALLBACK_CREATED, struct.pack("<i4xQ", 1, replacement), 25))
            return 25

        with (patch.object(api, "set_join_presence", side_effect=presence),
              patch.object(relay, "_JOIN_PRESENCE_RETRY_INTERVAL", .05),
              patch.object(relay, "_ROSTER_INTERVAL", .01)):
            self.assertEqual(await host.host(9123, fingerprint=FINGERPRINT, access="friends"), LOBBY)
            self.assertFalse(host.friends_can_join)
            self.assertTrue(host.show_invites())
            async with asyncio.timeout(1):
                while not host.friends_can_join:
                    await asyncio.sleep(.01)
            self.assertEqual(api.presence, LOBBY)

            host.leave()
            self.assertEqual(api.left, [LOBBY])
            self.assertEqual(api.presence, LOBBY)
            with patch.object(api, "create_lobby", side_effect=rehost):
                self.assertEqual(await host.host(9123, fingerprint=FINGERPRINT, access="invite"), replacement)
            async with asyncio.timeout(1):
                while api.presence is not None:
                    await asyncio.sleep(.01)
            self.assertEqual(attempts, [LOBBY, LOBBY, None, None])
            self.assertFalse(host.friends_can_join)
            self.assertTrue(host.show_invites())
            self.assertEqual(api.invited, replacement)

    async def test_rehosting_replaces_a_pending_presence_withdrawal(self):
        platform = Platform()
        api = platform.client(HOST)
        host = await self.start(api)
        new_lobby = LOBBY + 1
        original = api.set_join_presence

        def create(*, access):
            self.assertEqual(access, "public")
            platform.members.add(HOST)
            api.callbacks.append((_CALLBACK_CREATED, struct.pack("<i4xQ", 1, new_lobby), 25))
            return 25

        def presence(lobby):
            return False if lobby is None else original(lobby)

        with (patch.object(api, "set_join_presence", side_effect=presence) as changes,
              patch.object(relay, "_JOIN_PRESENCE_RETRY_INTERVAL", .1),
              patch.object(relay, "_ROSTER_INTERVAL", .01)):
            await host.host(9123, fingerprint=FINGERPRINT, access="friends")
            host.leave()
            with patch.object(api, "create_lobby", side_effect=create):
                self.assertEqual(await host.host(9123, fingerprint=FINGERPRINT, access="public"), new_lobby)
            await asyncio.sleep(.15)

            self.assertEqual(api.presence, new_lobby)
            self.assertTrue(host.friends_can_join)
            self.assertEqual([call.args for call in changes.call_args_list], [(LOBBY,), (None,), (new_lobby,)])

    async def test_public_host_withdraws_discovery_before_leaving_a_lobby_with_guests(self):
        platform = Platform()
        host_api = platform.client(HOST)
        host = await self.start(host_api)
        guest = await self.start(platform.client(GUEST))
        browser = await self.start(platform.client(OUTSIDER))
        await host.host(9123, fingerprint=FINGERPRINT, access="public")
        listing, = await browser.public_lobbies()
        await guest.join(LOBBY, public_listing=listing)

        leave = host_api.leave_lobby

        def transfer_on_exit(lobby):
            self.assertIn(GUEST, platform.members)
            leave(lobby)
            platform.owner = GUEST

        with patch.object(host_api, "leave_lobby", side_effect=transfer_on_exit):
            host.leave()
        self.assertEqual(host_api.left, [LOBBY])
        self.assertIsNone(host_api.presence)
        self.assertEqual(await browser.public_lobbies(), ())
        self.assertNotEqual(platform.metadata.get(relay._PUBLIC_KEY), relay._METADATA_VERSION)

    async def start(self, api):
        transport = SteamTransport(api, build=BUILD, version=VERSION)
        task = asyncio.create_task(transport.run())

        async def stop():
            transport.close()
            await asyncio.wait_for(task, 1)

        self.addAsyncCleanup(stop)
        return transport

    async def bind(self):
        socket, inbox = await asyncio.get_running_loop().create_datagram_endpoint(
            Inbox, local_addr=("127.0.0.1", 0),
        )
        self.addCleanup(socket.close)
        return socket, inbox, socket.get_extra_info("sockname")

    async def test_invited_guest_keeps_distinct_udp_sources_and_fingerprints(self):
        platform = Platform()
        host_api, guest_api = platform.client(HOST), platform.client(GUEST)
        host, guest = await self.start(host_api), await self.start(guest_api)
        game, game_inbox, host_address = await self.bind()
        self.assertEqual(await host.host(host_address[1], fingerprint=FINGERPRINT), LOBBY)
        self.assertEqual(platform.metadata[_METADATA_KEY], f"1:{HOST}:{FINGERPRINT}")
        self.assertEqual(platform.metadata[_BUILD_KEY], f"{VERSION}:{BUILD}")
        self.assertEqual(host_api.presence, LOBBY)
        self.assertTrue(host.show_invites())
        self.assertEqual(host_api.invited, LOBBY)
        host_api.overlay = False
        self.assertFalse(host.show_invites())

        guest_api.callbacks.append((_CALLBACK_INVITE, struct.pack("<QQ", LOBBY, HOST), 0))
        invite = await asyncio.wait_for(guest.pending_invites.get(), 1)
        route = await guest.join(invite.lobby)
        self.assertEqual((route.lobby, route.peer_id, route.fingerprint), (LOBBY, HOST, FINGERPRINT))
        one, one_inbox, _ = await self.bind()
        two, two_inbox, _ = await self.bind()
        one.sendto(b"catalogue", (route.host, route.port))
        two.sendto(b"game packet", (route.host, route.port))
        first, second = await game_inbox.receive(), await game_inbox.receive()
        sources = dict((first, second))
        self.assertNotEqual(sources[b"catalogue"], sources[b"game packet"])
        game.sendto(b"game reply", sources[b"game packet"])
        game.sendto(b"catalogue reply", sources[b"catalogue"])
        self.assertEqual((await one_inbox.receive())[0], b"catalogue reply")
        self.assertEqual((await two_inbox.receive())[0], b"game reply")

        outsider = platform.client(OUTSIDER)
        outsider.send_datagram(HOST, _HEADER.pack(_MAGIC, LOBBY, 23) + b"outside lobby")
        guest_api.send_datagram(HOST, _HEADER.pack(_MAGIC, LOBBY + 1, 23) + b"wrong lobby")
        with self.assertRaises(TimeoutError):
            await asyncio.wait_for(game_inbox.packets.get(), .1)
        self.assertNotIn(OUTSIDER, host_api.accepted)
        request_bytes = 2 * _HEADER.size + len(b"catalogue") + len(b"game packet")
        reply_bytes = 2 * _HEADER.size + len(b"catalogue reply") + len(b"game reply")
        self.assertEqual(host.traffic_counters(), (2, reply_bytes, 2, request_bytes, 2))
        self.assertEqual(guest.traffic_counters(), (2, request_bytes, 2, reply_bytes, 2))
        guest.leave()
        host.leave()
        self.assertIn(GUEST, host_api.closed_channels)
        self.assertIn(HOST, guest_api.closed_channels)
        self.assertIsNone(host_api.presence)

    async def test_friend_join_accepts_only_the_lobby_argument(self):
        platform = Platform()
        api = platform.client(GUEST)
        guest = await self.start(api)
        api.callbacks.extend([
            (_CALLBACK_FRIEND_JOIN, struct.pack("<Q256s", HOST, b"exec anything"), 0),
            (_CALLBACK_FRIEND_JOIN, struct.pack("<Q256s", HOST, f"+connect_lobby {LOBBY}".encode()), 0),
        ])
        invite = await asyncio.wait_for(guest.pending_invites.get(), 1)
        self.assertEqual(invite.lobby, LOBBY)
        self.assertTrue(guest.pending_invites.empty())

    async def test_existing_authenticated_quic_carries_unreal_packets_over_the_tunnel(self):
        platform = Platform()
        host, guest = await self.start(platform.client(HOST)), await self.start(platform.client(GUEST))
        unreal_host, host_inbox, host_address = await self.bind()
        unreal_guest, guest_inbox, _ = await self.bind()
        identity = link.make_server_identity()
        fingerprint = sha256(identity.certificate_pem.encode("ascii")).hexdigest()
        request = {
            "guest_id": "steam-guest",
            "credential": secrets.token_urlsafe(24),
            "character_id": "steam-character",
            "protocol_version": 1,
            "game_build": "test-build",
        }
        catalog_request = dict(request, catalog=True, guest_id="steam-catalog")
        newcomer_request = dict(request, guest_id="steam-newcomer", character_id="newcomer-character")

        def admit(candidate):
            if candidate == catalog_request:
                return {"accepted": True, "game_access": False, "catalog_version": 1}
            if candidate in (request, newcomer_request):
                return {"accepted": True, "character_id": candidate["character_id"]}
            return {"accepted": False, "reason": "unexpected_guest"}

        relay = await link.start_host("127.0.0.1", 0, *host_address, identity, admit, max_game_guests=2)
        self.addAsyncCleanup(relay.close)
        await host.host(relay.address[1], fingerprint=fingerprint)
        route = await guest.join(LOBBY)
        self.assertEqual(route.fingerprint, fingerprint)
        catalog, client = await link.start_client(catalog_only=True), await link.start_client()
        self.addAsyncCleanup(catalog.close)
        self.addAsyncCleanup(client.close)
        self.assertTrue((await catalog.connect(
            route.host, route.port, identity.certificate_pem, catalog_request,
        ))["accepted"])
        self.assertTrue((await client.connect(
            route.host, route.port, identity.certificate_pem, request,
        ))["accepted"])
        self.assertTrue(relay.connected(request["guest_id"]))
        newcomer_tunnel = await self.start(platform.client(OUTSIDER))
        newcomer_route = await newcomer_tunnel.join(LOBBY)
        newcomer = await link.start_client()
        self.addAsyncCleanup(newcomer.close)
        started, finish_opening = asyncio.Event(), asyncio.Event()
        open_endpoint = asyncio.get_running_loop().create_datagram_endpoint

        async def pause_new_steam_flow(protocol, *args, **kwargs):
            if kwargs.get("remote_addr") == relay.address:
                started.set()
                await finish_opening.wait()
            return await open_endpoint(protocol, *args, **kwargs)

        with patch.object(asyncio.get_running_loop(), "create_datagram_endpoint", side_effect=pause_new_steam_flow):
            entering = asyncio.create_task(newcomer.connect(
                newcomer_route.host, newcomer_route.port, identity.certificate_pem, newcomer_request,
            ))
            try:
                await asyncio.wait_for(started.wait(), 1)
                data, reply = secrets.token_bytes(4097), secrets.token_bytes(4097)
                unreal_guest.sendto(data, client.address)
                forwarded, source = await host_inbox.receive()
                self.assertEqual(forwarded, data)
                unreal_host.sendto(reply, source)
                self.assertEqual(await guest_inbox.receive(), (reply, client.address))
                self.assertFalse(entering.done())
            finally:
                finish_opening.set()
                admitted = await asyncio.wait_for(entering, 2)
            self.assertTrue(admitted["accepted"])
        poses = asyncio.Queue()
        relay.set_prop_pose_handler(lambda guest_id, packet: poses.put_nowait((guest_id, packet)))
        pose = b"\xab" * 58
        self.assertTrue(client.send_prop_pose(pose))
        self.assertEqual(await asyncio.wait_for(poses.get(), 2), (request["guest_id"], pose))

        established = {key: flow for key, flow in host._host_flows.items() if key[0] == GUEST}
        self.assertTrue(established)
        with patch.object(host.api, "lobby_members", return_value={HOST, OUTSIDER}):
            host._refresh_roster()
            self.assertFalse(host._allowed(GUEST))
            self.assertTrue(all(host._host_flows.get(key) is flow for key, flow in established.items()))
            self.assertTrue(newcomer.send_prop_pose(pose))
            self.assertEqual(await asyncio.wait_for(poses.get(), 1), (newcomer_request["guest_id"], pose))

        host._refresh_roster()
        self.assertTrue(client.send_prop_pose(pose))
        self.assertEqual(await asyncio.wait_for(poses.get(), 1), (request["guest_id"], pose))
        self.assertTrue(all(host._host_flows.get(key) is flow for key, flow in established.items()))

    async def test_rejects_lobbies_with_the_wrong_owner_or_fingerprint(self):
        platform = Platform()
        platform.members.add(HOST)
        api = platform.client(GUEST)
        guest = await self.start(api)
        for marker in (f"1:{OUTSIDER}:{FINGERPRINT}", f"1:{HOST}:bad"):
            platform.metadata[_METADATA_KEY] = marker
            with self.assertRaisesRegex(SteamTransportError, "not a compatible Silverfish"):
                await guest.join(LOBBY)
            self.assertNotIn(GUEST, platform.members)

    async def test_owner_change_closes_the_existing_route(self):
        platform = Platform()
        platform.members = {HOST, OUTSIDER}
        platform.metadata[_METADATA_KEY] = f"1:{HOST}:{FINGERPRINT}"
        platform.metadata[_BUILD_KEY] = f"{VERSION}:{BUILD}"
        guest = await self.start(platform.client(GUEST))
        await guest.join(LOBBY)
        platform.owner = OUTSIDER
        async with asyncio.timeout(1):
            while guest.lobby is not None:
                await asyncio.sleep(.01)
        self.assertNotIn(GUEST, platform.members)

    async def test_invite_checks_the_label_and_full_build_before_opening_a_relay(self):
        platform = Platform()
        host, guest = await self.start(platform.client(HOST)), await self.start(platform.client(GUEST))
        await host.host(32124, fingerprint=FINGERPRINT, access="invite")
        platform.metadata[_BUILD_KEY] = ""
        with patch.object(relay, "_LOBBY_TIMEOUT", .05):
            with self.assertRaisesRegex(SteamLobbyUnavailable, "not provided the lobby details"):
                await guest.join(LOBBY)
        self.assertIsNone(guest.lobby)
        self.assertIsNone(guest._guest)
        self.assertEqual(platform.members, {HOST})

        for data, version in ((f"rc-abc1234:{BUILD}", "rc-abc1234"), (f"{VERSION}:{'1' * 64}", VERSION)):
            with self.subTest(data=data):
                platform.metadata[_BUILD_KEY] = data
                with self.assertRaises(SteamBuildMismatch) as refused:
                    await guest.join(LOBBY)
                self.assertEqual(refused.exception.host_version, version)
                self.assertIsNone(guest.lobby)
                self.assertEqual(platform.members, {HOST})

    async def test_brief_steam_roster_outage_keeps_the_same_loopback_route(self):
        platform = Platform()
        host, guest = await self.start(platform.client(HOST)), await self.start(platform.client(GUEST))
        game, game_inbox, host_address = await self.bind()
        await host.host(host_address[1], fingerprint=FINGERPRINT)
        route = await guest.join(LOBBY)
        client, client_inbox, _ = await self.bind()
        client.sendto(b"initial", (route.host, route.port))
        _, source = await game_inbox.receive()

        for owner, host_members, guest_members in (
            (0, {HOST, GUEST}, {HOST, GUEST}),
            (HOST, {OUTSIDER}, {HOST}),
        ):
            with self.subTest(owner=owner, members=host_members):
                platform.owner = owner
                with (patch.object(host.api, "lobby_members", return_value=host_members),
                      patch.object(guest.api, "lobby_members", return_value=guest_members)):
                    host._refresh_roster()
                    guest._refresh_roster()
                    self.assertFalse(host._allowed(OUTSIDER))
                    client.sendto(b"while unavailable", (route.host, route.port))
                    with self.assertRaises(TimeoutError):
                        await asyncio.wait_for(game_inbox.packets.get(), .1)
                    self.assertEqual((host.lobby, guest.lobby), (LOBBY, LOBBY))

                platform.owner = HOST
                host._refresh_roster()
                guest._refresh_roster()
                client.sendto(b"resumed", (route.host, route.port))
                self.assertEqual(await game_inbox.receive(), (b"resumed", source))
                game.sendto(b"reply after reconnect", source)
                self.assertEqual((await client_inbox.receive())[0], b"reply after reconnect")

    async def test_empty_membership_read_does_not_confirm_local_departure(self):
        platform = Platform()
        host, guest = await self.start(platform.client(HOST)), await self.start(platform.client(GUEST))
        _, game_inbox, host_address = await self.bind()
        await host.host(host_address[1], fingerprint=FINGERPRINT)
        route = await guest.join(LOBBY)
        client, _, _ = await self.bind()
        endpoint = guest._guest
        client.sendto(b"initial", (route.host, route.port))
        _, source = await game_inbox.receive()

        departure = struct.pack("<QQQI4x", LOBBY, GUEST, GUEST, relay._ROSTER_DISCONNECTED)
        async with guest.maintain_guest_relay(route):
            with patch.object(guest.api, "lobby_members", return_value=()):
                guest._callback(steamworks.LOBBY_CHAT_UPDATE, departure, 0)
                self.assertEqual(guest.lobby, LOBBY)
                self.assertIs(guest._guest, endpoint)
                self.assertFalse(guest._allowed(HOST))
                self.assertFalse(guest._running_guest_departure.is_set())
                self.assertEqual(guest.api.left, [])

            guest._refresh_roster()
            client.sendto(b"resumed", (route.host, route.port))
            self.assertEqual(await game_inbox.receive(), (b"resumed", source))

            # The next read can also confirm that this departure was genuine.
            platform.members.remove(GUEST)
            guest._refresh_roster()
            self.assertIsNone(guest.lobby)
            self.assertIs(guest._guest, endpoint)
            self.assertEqual(guest.api.left, [LOBBY])
            await asyncio.wait_for(guest._running_guest_departure.wait(), 1)
            async with asyncio.timeout(2):
                while not guest._allowed(HOST):
                    await asyncio.sleep(.01)
            self.assertEqual(guest._guest.get_extra_info("sockname"), (route.host, route.port))

    async def test_steam_denial_cancels_a_fresh_join_before_the_route_is_ready(self):
        for phase in ("entry pending", "entry granted", "metadata pending"):
            with self.subTest(phase=phase):
                platform = Platform()
                host_api, guest_api = platform.client(HOST), platform.client(GUEST)
                host = SteamTransport(host_api, build=BUILD, version=VERSION)
                guest = SteamTransport(guest_api, build=BUILD, version=VERSION)
                self.addCleanup(host.close)
                self.addCleanup(guest.close)

                hosting = asyncio.create_task(host.host(32124, fingerprint=FINGERPRINT, access="public"))
                await asyncio.sleep(0)
                host._callback(*host_api.poll_callbacks()[0])
                self.assertEqual(await hosting, LOBBY)
                marker = platform.metadata[_METADATA_KEY]
                if phase == "metadata pending":
                    platform.metadata[_METADATA_KEY] = ""

                joining = asyncio.create_task(guest.join(LOBBY))
                await asyncio.sleep(0)
                entered, = guest_api.poll_callbacks()
                if phase != "entry pending":
                    guest._callback(*entered)
                if phase == "metadata pending":
                    async with asyncio.timeout(1):
                        while guest.lobby != LOBBY:
                            await asyncio.sleep(0)

                other = struct.pack("<QQQI4x", LOBBY + 1, GUEST, HOST, relay._ROSTER_DENIED)
                guest._callback(steamworks.LOBBY_CHAT_UPDATE, other, 0)
                self.assertFalse(joining.done())
                self.assertEqual(guest_api.left, [])

                # Member and entry results can still reflect the earlier admission.
                denied = struct.pack("<QQQI4x", LOBBY, GUEST, HOST, relay._ROSTER_DENIED)
                guest._callback(steamworks.LOBBY_CHAT_UPDATE, denied, 0)
                platform.metadata[_METADATA_KEY] = marker
                if phase == "entry pending":
                    guest._callback(*entered)
                with self.assertRaises(SteamTransportError):
                    await asyncio.wait_for(joining, 1)
                self.assertIsNone(guest.lobby)
                self.assertIsNone(guest._guest)
                self.assertEqual(guest_api.left, [LOBBY])
                self.assertEqual(host.lobby, LOBBY)
                self.assertEqual(platform.members, {HOST})

                joining = asyncio.create_task(guest.join(LOBBY))
                await asyncio.sleep(0)
                guest._callback(*guest_api.poll_callbacks()[0])
                route = await joining
                self.assertEqual((route.lobby, route.fingerprint), (LOBBY, FINGERPRINT))
                guest._callback(steamworks.LOBBY_CHAT_UPDATE, denied, 0)
                self.assertEqual(guest.lobby, LOBBY)
                self.assertTrue(guest._allowed(HOST))

    async def test_steam_denial_while_rejoin_call_is_pending_retires_the_old_route(self):
        platform = Platform()
        host_api, guest_api = platform.client(HOST), platform.client(GUEST)
        host, guest = await self.start(host_api), await self.start(guest_api)
        await host.host(32124, fingerprint=FINGERPRINT)
        route = await guest.join(LOBBY)
        reconnecting = asyncio.Event()

        def pending_join(lobby):
            self.assertEqual(lobby, LOBBY)
            reconnecting.set()
            return 28

        async with guest.maintain_guest_relay(route):
            with patch.object(guest_api, "join_lobby", side_effect=pending_join) as rejoin:
                platform.members.remove(GUEST)
                departure = struct.pack("<QQQI4x", LOBBY, GUEST, GUEST, relay._ROSTER_DISCONNECTED)
                guest._callback(steamworks.LOBBY_CHAT_UPDATE, departure, 0)
                await asyncio.wait_for(reconnecting.wait(), 1)
                self.assertIsNone(guest.lobby)
                self.assertTrue(guest.guest_can_retry(LOBBY))

                unrelated = struct.pack("<QQQI4x", LOBBY + 1, GUEST, HOST, relay._ROSTER_DENIED)
                guest._callback(steamworks.LOBBY_CHAT_UPDATE, unrelated, 0)
                self.assertTrue(guest.guest_can_retry(LOBBY))
                denied = struct.pack("<QQQI4x", LOBBY, GUEST, HOST, relay._ROSTER_DENIED)
                guest._callback(steamworks.LOBBY_CHAT_UPDATE, denied, 0)
                self.assertFalse(guest.guest_can_retry(LOBBY))
                self.assertIsNone(guest._guest)

                platform.members.add(GUEST)
                success = struct.pack("<QIB3xI4x", LOBBY, 0, 0, 1)
                guest._callback(_CALLBACK_ENTER, success, 28)
                self.assertNotIn(GUEST, platform.members)
                self.assertIsNone(guest.lobby)
                rejoin.assert_called_once_with(LOBBY)

    def test_guest_recovers_when_partial_rosters_keep_alternating(self):
        platform = Platform()
        api = platform.client(GUEST)
        tunnel = SteamTransport(api, build=BUILD, version=VERSION)
        self.addCleanup(tunnel.close)
        tunnel.lobby, tunnel._owner, tunnel._guest = LOBBY, HOST, Mock()
        with patch.object(relay, "time") as clock:
            for index in range(14):
                clock.monotonic.return_value = 10.0 + index * .4
                platform.members = {HOST if index % 2 == 0 else GUEST, OUTSIDER}
                tunnel._refresh_roster()
                self.assertFalse(tunnel._allowed(HOST))
                if index == 4:
                    # One complete read ends the first outage.
                    platform.members = {HOST, GUEST, OUTSIDER}
                    tunnel._refresh_roster()
                    self.assertTrue(tunnel._allowed(HOST))
                if index < 13:
                    self.assertEqual(tunnel.lobby, LOBBY)
            self.assertIsNone(tunnel.lobby)
            self.assertTrue(tunnel.guest_can_retry(LOBBY))
            self.assertEqual(api.left, [LOBBY])

    def test_lobby_departure_or_sustained_absence_releases_established_flow(self):
        for explicit_departure in (False, True):
            with self.subTest(explicit_departure=explicit_departure):
                platform = Platform()
                api = platform.client(HOST)
                tunnel = SteamTransport(api, build=BUILD, version=VERSION)
                self.addCleanup(tunnel.close)
                tunnel.lobby, tunnel._host, tunnel._owner = LOBBY, ("127.0.0.1", 9123), HOST
                platform.members.update((HOST, GUEST))
                tunnel._refresh_roster()
                socket = Mock()
                key = (GUEST, 1)
                tunnel._host_flows[key] = relay._HostFlow(socket, 10.)
                tunnel._sessions.add(GUEST)
                platform.members.remove(GUEST)
                with patch.object(relay, "time") as clock:
                    clock.monotonic.return_value = 10.
                    tunnel._refresh_roster()
                    self.assertFalse(tunnel._allowed(GUEST))
                    self.assertIn(key, tunnel._host_flows)
                    self.assertEqual(api.closed_channels, [])
                    if explicit_departure:
                        departure = struct.pack("<QQQI4x", LOBBY, GUEST, GUEST, 2)
                        tunnel._callback(steamworks.LOBBY_CHAT_UPDATE, departure, 0)
                    else:
                        clock.monotonic.return_value = 10.5
                        tunnel._refresh_roster()
                        socket.abort.assert_not_called()
                        clock.monotonic.return_value = 10.75
                        tunnel._refresh_roster()
                self.assertNotIn(key, tunnel._host_flows)
                self.assertNotIn(GUEST, tunnel._sessions)
                socket.abort.assert_called_once()
                self.assertEqual(api.closed_channels, [GUEST])

    def test_stale_local_departure_does_not_close_a_recovered_lobby(self):
        for reentered in (False, True):
            with self.subTest(reentered=reentered):
                platform = Platform()
                api = platform.client(HOST)
                tunnel = SteamTransport(api, build=BUILD, version=VERSION)
                self.addCleanup(tunnel.close)
                tunnel.lobby, tunnel._host, tunnel._owner = LOBBY, ("127.0.0.1", 9123), HOST
                platform.members.update((HOST, GUEST))
                left = struct.pack("<QQQI4x", LOBBY, HOST, HOST, 2)
                with patch.object(relay, "time") as clock:
                    clock.monotonic.return_value = 10.0
                    tunnel._callback(steamworks.LOBBY_CHAT_UPDATE, left, 0)
                    if reentered:
                        entered = struct.pack("<QQQI4x", LOBBY, HOST, HOST, 1)
                        tunnel._callback(steamworks.LOBBY_CHAT_UPDATE, entered, 0)
                    else:
                        clock.monotonic.return_value += relay._RELAY_ABSENCE_GRACE
                    platform.members.remove(HOST)
                    tunnel._refresh_roster()
                    self.assertEqual(tunnel.lobby, LOBBY)
                    self.assertFalse(tunnel._allowed(GUEST))
                    self.assertEqual(api.left, [])
                    platform.members.add(HOST)
                    tunnel._refresh_roster()
                    self.assertTrue(tunnel._allowed(GUEST))

    def test_owner_departure_waits_for_the_roster_to_confirm_the_exit(self):
        for outcome in ("left", "left_during_join", "reentered", "expired"):
            with self.subTest(outcome=outcome):
                platform = Platform()
                api = platform.client(GUEST)
                tunnel = SteamTransport(api, build=BUILD, version=VERSION)
                self.addCleanup(tunnel.close)
                endpoint = Mock()
                tunnel.lobby, tunnel._owner = LOBBY, HOST
                if outcome != "left_during_join":
                    tunnel._guest = endpoint
                platform.members.update((HOST, GUEST))
                left = struct.pack("<QQQI4x", LOBBY, HOST, HOST, 2)
                with patch.object(relay, "time") as clock:
                    clock.monotonic.return_value = 10.0
                    tunnel._callback(steamworks.LOBBY_CHAT_UPDATE, left, 0)
                    self.assertTrue(tunnel._allowed(HOST))
                    endpoint.abort.assert_not_called()
                    if outcome == "reentered":
                        entered = struct.pack("<QQQI4x", LOBBY, HOST, HOST, 1)
                        tunnel._callback(steamworks.LOBBY_CHAT_UPDATE, entered, 0)
                    elif outcome == "expired":
                        clock.monotonic.return_value += relay._RELAY_ABSENCE_GRACE
                    else:
                        # An empty membership read is insufficient to confirm departure.
                        with patch.object(api, "lobby_members", return_value=()):
                            tunnel._refresh_roster()
                            self.assertEqual(tunnel.lobby, LOBBY)
                    platform.members.remove(HOST)
                    tunnel._refresh_roster()
                    self.assertFalse(tunnel._allowed(HOST))
                    self.assertEqual(platform.owner, HOST)
                    if outcome in ("left", "left_during_join"):
                        self.assertIsNone(tunnel.lobby)
                        self.assertEqual(api.left, [LOBBY])
                        self.assertFalse(tunnel.guest_can_retry(LOBBY))
                        self.assertEqual(endpoint.abort.call_count, int(outcome == "left"))
                    else:
                        self.assertEqual(tunnel.lobby, LOBBY)
                        endpoint.abort.assert_not_called()
                        platform.members.add(HOST)
                        tunnel._refresh_roster()
                        self.assertTrue(tunnel._allowed(HOST))

    async def test_pending_join_confirms_host_exit_while_waiting_for_lobby_details(self):
        for outcome in ("departed", "reentered"):
            with self.subTest(outcome=outcome):
                platform = Platform()
                api = platform.client(GUEST)
                guest = await self.start(api)
                platform.members.add(HOST)
                platform.metadata[relay._PUBLIC_KEY] = relay._METADATA_VERSION
                platform.metadata[_METADATA_KEY] = f"1:{HOST}:{FINGERPRINT}"
                listing = relay.PublicLobby(LOBBY, "Fixture Host", VERSION, True, HOST, FINGERPRINT)
                sampled = asyncio.Event()
                lobby_data = api.lobby_data

                def observe_data(lobby, key):
                    if key == _BUILD_KEY:
                        sampled.set()
                    return lobby_data(lobby, key)

                with (patch.object(api, "lobby_data", side_effect=observe_data),
                      patch.object(relay, "_ROSTER_INTERVAL", .02)):
                    pending = asyncio.create_task(guest.join(LOBBY, public_listing=listing))
                    try:
                        await asyncio.wait_for(sampled.wait(), 1)
                        self.assertIsNone(guest._owner)
                        self.assertIsNone(guest._guest)
                        platform.owner = 0
                        with patch.object(api, "lobby_members", return_value=()):
                            exit_event = struct.pack("<QQQI4x", LOBBY, HOST, HOST, relay._ROSTER_LEFT)
                            guest._callback(steamworks.LOBBY_CHAT_UPDATE, exit_event, 0)
                        self.assertEqual(guest.lobby, LOBBY)
                        if outcome == "departed":
                            platform.members.remove(HOST)
                            with self.assertRaisesRegex(relay.SteamLobbyChanged, "closed"):
                                await asyncio.wait_for(pending, .6)
                            self.assertIsNone(guest.lobby)
                            self.assertEqual(api.left, [LOBBY])
                        else:
                            entry = struct.pack("<QQQI4x", LOBBY, HOST, HOST, relay._ROSTER_ENTERED)
                            guest._callback(steamworks.LOBBY_CHAT_UPDATE, entry, 0)
                            platform.members.remove(HOST)
                            sampled.clear()
                            await asyncio.wait_for(sampled.wait(), 1)
                            self.assertFalse(pending.done())
                            platform.owner = HOST
                            platform.members.add(HOST)
                            platform.metadata[_BUILD_KEY] = f"{VERSION}:{BUILD}"
                            route = await asyncio.wait_for(pending, 1)
                            self.assertEqual((route.lobby, route.peer_id), (LOBBY, HOST))
                            self.assertTrue(guest._allowed(HOST))
                            self.assertEqual(api.left, [])
                    finally:
                        if not pending.done():
                            pending.cancel()
                            await asyncio.gather(pending, return_exceptions=True)

    async def test_fresh_invite_matches_early_departure_to_the_advertised_host(self):
        for departed, returned in ((HOST, False), (HOST, True), (OUTSIDER, False)):
            with self.subTest(departed=departed, returned=returned):
                platform = Platform()
                api = platform.client(GUEST)
                guest = SteamTransport(api, build=BUILD, version=VERSION)
                self.addCleanup(guest.close)
                platform.owner = 0
                if departed == OUTSIDER:
                    platform.members.add(HOST)
                with patch.object(relay, "_ROSTER_INTERVAL", .02):
                    pending = asyncio.create_task(guest.join(LOBBY))
                    try:
                        await asyncio.sleep(0)
                        guest._callback(*api.poll_callbacks()[0])
                        self.assertIsNone(guest.lobby)
                        left = struct.pack("<QQQI4x", LOBBY, departed, departed, relay._ROSTER_LEFT)
                        guest._callback(steamworks.LOBBY_CHAT_UPDATE, left, 0)
                        if returned:
                            entered = struct.pack("<QQQI4x", LOBBY, HOST, HOST, relay._ROSTER_ENTERED)
                            guest._callback(steamworks.LOBBY_CHAT_UPDATE, entered, 0)
                        platform.metadata[_METADATA_KEY] = f"1:{HOST}:{FINGERPRINT}"
                        if departed == HOST and not returned:
                            with self.assertRaisesRegex(relay.SteamLobbyChanged, "closed"):
                                await asyncio.wait_for(pending, .6)
                            self.assertEqual(api.left, [LOBBY])
                            self.assertIsNone(guest.lobby)
                            continue
                        await asyncio.sleep(.04)
                        self.assertFalse(pending.done())
                        platform.owner = HOST
                        platform.members.add(HOST)
                        platform.metadata[_BUILD_KEY] = f"{VERSION}:{BUILD}"
                        route = await asyncio.wait_for(pending, 1)
                        self.assertEqual((route.lobby, route.peer_id), (LOBBY, HOST))
                        self.assertEqual(api.left, [])
                    finally:
                        if not pending.done():
                            pending.cancel()
                            await asyncio.gather(pending, return_exceptions=True)

    async def test_cancel_after_steam_success_releases_unclaimed_membership(self):
        platform = Platform()
        host_api = platform.client(HOST)
        guest_api = platform.client(GUEST)
        host = SteamTransport(host_api, build=BUILD, version=VERSION)
        guest = SteamTransport(guest_api, build=BUILD, version=VERSION)
        self.addCleanup(host.close)
        self.addCleanup(guest.close)

        async def cancel_after_callback(transport, api, operation):
            task = asyncio.create_task(operation)
            await asyncio.sleep(0)
            callback, = api.poll_callbacks()
            transport._callback(*callback)
            self.assertTrue(task.cancel())
            with self.assertRaises(asyncio.CancelledError):
                await task
            self.assertIsNone(transport.lobby)
            self.assertNotIn(api.local_id, platform.members)
            self.assertEqual(api.left, [LOBBY])
            return callback

        await cancel_after_callback(host, host_api, host.host(9123, fingerprint=FINGERPRINT, access="public"))
        hosting = asyncio.create_task(host.host(9123, fingerprint=FINGERPRINT, access="public"))
        await asyncio.sleep(0)
        host._callback(*host_api.poll_callbacks()[0])
        self.assertEqual(await hosting, LOBBY)

        late = await cancel_after_callback(guest, guest_api, guest.join(LOBBY))
        self.assertEqual(platform.members, {HOST})
        self.assertEqual(host.lobby, LOBBY)
        joining = asyncio.create_task(guest.join(LOBBY))
        await asyncio.sleep(0)
        guest._callback(*guest_api.poll_callbacks()[0])
        route = await joining
        guest._callback(*late)
        self.assertEqual((route.lobby, route.fingerprint), (LOBBY, FINGERPRINT))
        self.assertEqual(platform.members, {HOST, GUEST})
        self.assertEqual(guest_api.left, [LOBBY])

    async def test_late_success_after_cancel_releases_the_steam_lobby(self):
        platform = Platform()
        api = platform.client(HOST)
        owner = SteamTransport(api, build=BUILD, version=VERSION)
        self.addCleanup(owner.close)
        pending = asyncio.create_task(owner.host(9123, fingerprint=FINGERPRINT))
        await asyncio.sleep(0)
        owner.leave()
        with self.assertRaisesRegex(SteamTransportError, "cancelled"):
            await pending
        task = asyncio.create_task(owner.run())
        async with asyncio.timeout(1):
            while not api.left:
                await asyncio.sleep(.01)
        owner.close()
        await task
        self.assertEqual(api.left, [LOBBY])


class SteamLaunchTests(unittest.TestCase):
    def test_accepts_one_steam_lobby_argument(self):
        self.assertEqual(parse_launch_lobby(["game.exe", "+connect_lobby", str(LOBBY)]), LOBBY)
        self.assertIsNone(parse_launch_lobby(["game.exe", f"+connect_lobby {LOBBY}"]))
        self.assertIsNone(parse_launch_lobby(["+connect_lobby", str(LOBBY), "+connect_lobby", str(LOBBY)]))
        self.assertIsNone(parse_launch_lobby(["+connect_lobby", str(2**64)]))

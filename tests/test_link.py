import asyncio
import os
import secrets
import time
import unittest
import zlib
from contextlib import asynccontextmanager, suppress
from pathlib import Path
from random import Random
from string import ascii_letters, digits
from tempfile import TemporaryDirectory
from types import SimpleNamespace
from unittest.mock import AsyncMock, Mock, patch

from aioquic.quic.events import ConnectionTerminated, DatagramFrameReceived, StreamDataReceived
from cryptography.hazmat.primitives import serialization

from tools.silverfish import interaction_timing, link, native_resident_inventory_drop, party
from tools.silverfish.campaign import CampaignStore
from tools.silverfish.link import (
    LinkError,
    load_server_identity,
    make_server_identity,
    start_client,
    start_host,
)
from tools.silverfish.runtime import Bridge, MAP
from tools.silverfish.service import Client, Host
from tools.silverfish.udp_ownership import verify_loopback_socket


class ActionDeadlineTests(unittest.TestCase):
    def test_visit_and_merchant_keep_the_native_settlement_budget(self):
        trade = {"action": "native-finite-shop-buy", "operation_id": "b" * 32, "target": "A" * 32 + "@40"}
        scoped = {**trade, "zone_epoch": "a" * 32, "merchant": "Shop_BP_C Observatory.Counter"}
        self.assertEqual(link.checkpoint_action_timeout(trade), 15.0)
        self.assertEqual(link.checkpoint_action_timeout(scoped), 15.0)
        self.assertEqual(link.checkpoint_action_timeout({
            "action": "native-quest-turnin", "operation_id": "b" * 32,
            "target": "Clt_DrillHead", "zone_epoch": "a" * 32,
        }), 28.0)
        self.assertIsNone(link.checkpoint_action_timeout({**scoped, "action": "snapshot"}))
        self.assertIsNone(link.checkpoint_action_timeout({**scoped, "unrelated": True}))


class NetworkTickTests(unittest.IsolatedAsyncioTestCase):
    async def test_early_work_keeps_the_periodic_deadline(self):
        now = 0.
        deadline = 0.
        wake = asyncio.Event()

        @asynccontextmanager
        async def timeout(delay):
            nonlocal deadline
            deadline = now + delay
            yield

        async def wait():
            nonlocal now
            if now == 0.:
                now = .012
                wake.set()
            else:
                now = deadline
                raise TimeoutError

        loop = SimpleNamespace(time=lambda: now)
        ticks = link.network_ticks(wake=wake)
        try:
            with (patch.object(link, "asyncio", SimpleNamespace(get_running_loop=lambda: loop, timeout=timeout)),
                  patch.object(wake, "wait", wait)):
                await anext(ticks)
                self.assertAlmostEqual(now, .012)
                self.assertFalse(wake.is_set())
                await anext(ticks)
                self.assertAlmostEqual(now, .05)
                await anext(ticks)
                self.assertAlmostEqual(now, .10)
        finally:
            await ticks.aclose()

    async def test_monotonic_slots_skip_worker_stalls_without_replaying_ticks(self):
        now = 0.0

        async def sleep(delay):
            nonlocal now
            now += delay
            if abs(now - .15) < .001:
                now += .18

        loop = SimpleNamespace(time=lambda: now)
        ticks = link.network_ticks()
        try:
            with patch.object(link, "asyncio", SimpleNamespace(get_running_loop=lambda: loop, sleep=sleep)):
                await anext(ticks)
                self.assertAlmostEqual(now, .05)
                now += .012
                await anext(ticks)
                self.assertAlmostEqual(now, .10)
                await anext(ticks)
                self.assertAlmostEqual(now, .33)
                await anext(ticks)
                self.assertAlmostEqual(now, .38)
                now += .105
                await anext(ticks)
                self.assertAlmostEqual(now, .53)
        finally:
            await ticks.aclose()


class DatagramInbox(asyncio.DatagramProtocol):
    def __init__(self):
        self.messages = asyncio.Queue()

    def datagram_received(self, data, address):
        self.messages.put_nowait((data, address))

    async def next(self):
        return await asyncio.wait_for(self.messages.get(), 3)


class PacketBlackhole(asyncio.DatagramProtocol):
    def __init__(self, remote):
        self.remote = remote
        self.peer = None
        self.blocked = False
        self.discarded = 0

    def connection_made(self, transport):
        self.transport = transport

    def datagram_received(self, data, addr):
        if addr != self.remote:
            self.peer = addr
        destination = self.peer if addr == self.remote else self.remote
        if self.blocked:
            self.discarded += 1
        elif destination is not None:
            self.transport.sendto(data, destination)


class LinkTests(unittest.IsolatedAsyncioTestCase):
    async def udp(self):
        loop = asyncio.get_running_loop()
        transport, inbox = await loop.create_datagram_endpoint(
            DatagramInbox, local_addr=("127.0.0.1", 0),
        )
        self.addCleanup(transport.close)
        return transport, inbox

    async def asyncSetUp(self):
        self.game_host, self.host_inbox = await self.udp()
        self.game_client, self.client_inbox = await self.udp()
        self.identity = make_server_identity()
        self.request = {
            "guest_id": "guest",
            "credential": secrets.token_urlsafe(24),
            "character_id": "guest-character",
            "protocol_version": 1,
            "game_build": "test-build",
        }
        self.disconnected = asyncio.Queue()
        self.application_handler = None

        async def on_request(guest_id, payload):
            if self.application_handler is None:
                raise ValueError("No handler installed for this test")
            return await self.application_handler(guest_id, payload)

        def admit(request):
            if request == self.request:
                return {"accepted": True, "character_id": request["character_id"]}
            if request == dict(self.request, catalog=True):
                return {"accepted": True, "game_access": False, "catalog_version": 1}
            return {"accepted": False, "reason": "unexpected_guest"}

        self.host = await start_host(
            "127.0.0.1", 0, *self.game_host.get_extra_info("sockname"),
            self.identity, admit, self.disconnected.put_nowait, on_request=on_request,
        )
        self.addAsyncCleanup(self.host.close)
        self.client = await start_client()
        self.addAsyncCleanup(self.client.close)

    async def connect_guest(self, request=None, identity=None, client=None):
        return await (client or self.client).connect(
            *self.host.address,
            (identity or self.identity).certificate_pem,
            request or self.request,
        )

    async def wait_for_host_release(self):
        async with asyncio.timeout(3):
            while (self.request["guest_id"] in self.host._protocols
                   or self.request["guest_id"] in self.host._catalog_protocols):
                await asyncio.sleep(0.01)

    async def exchange(self, size):
        # Random data exposes fragment ordering and truncation in both directions.
        original = secrets.token_bytes(size)
        self.game_client.sendto(original, self.client.address)
        forwarded, endpoint = await self.host_inbox.next()
        self.assertEqual(forwarded, original)
        self.assertEqual(endpoint, self.host.guest_endpoint(self.request["guest_id"]))
        reply = secrets.token_bytes(size)
        self.game_host.sendto(reply, endpoint)
        returned, endpoint = await self.client_inbox.next()
        self.assertEqual(returned, reply)
        self.assertEqual(endpoint, self.client.address)

    async def test_guest_wire_timing_groups_encoded_requests_and_replies(self):
        self.assertTrue((await self.connect_guest())["accepted"])
        padding = Random(45).randbytes(2100).hex()
        blocked = asyncio.Event()

        async def respond(_guest, payload):
            if payload["action"] == "timeout":
                await blocked.wait()
            return {"ok": True, "extra": padding if payload.get("large_reply") else ""}

        self.application_handler = respond
        with interaction_timing.capture() as capture:
            try:
                for large_request, large_reply in ((False, False), (True, False), (False, True), (True, True)):
                    self.assertTrue((await self.client.request({
                        "action": "interact", "extra": padding if large_request else "", "large_reply": large_reply,
                    }))["ok"])
                self.assertTrue((await self.client.request({"action": "snapshot"}))["ok"])
                with self.assertRaises(link.ActionTimeout):
                    await self.client.request({"action": "timeout"}, timeout=.05)
            finally:
                blocked.set()

        result = capture.result()
        rows = result["guest_wire_round_trip"]
        self.assertEqual(set(rows), {"small_interaction", "large_request", "large_reply", "large_request_and_reply",
                                    "snapshot", "incomplete_interaction"})
        for name, request_large, reply_large in (("small_interaction", False, False), ("large_request", True, False),
                                                ("large_reply", False, True), ("large_request_and_reply", True, True)):
            row = rows[name]
            self.assertEqual(row["accepted"], 1)
            self.assertEqual(row["request_bytes"] > 1024, request_large)
            self.assertEqual(row["reply_bytes"] > 1024, reply_large)
        self.assertEqual(rows["snapshot"]["accepted"], 1)
        self.assertEqual(rows["incomplete_interaction"]["incomplete"], 1)
        self.assertEqual(rows["incomplete_interaction"]["reply_bytes"], 0)
        self.assertNotIn(padding, repr(result))
        await self.client.request({"action": "interact"})
        self.assertEqual(capture.result(), result)

    async def test_quic_packet_mix_is_opt_in_and_classifies_both_directions(self):
        self.assertIsNone(link._configuration(is_client=True).quic_logger)
        with link.measure_quic_packet_mix() as packet_mix:
            await self.host_for_guests(self.request)
            self.assertTrue((await self.connect_guest())["accepted"])
            await self.exchange(48)
            drops = asyncio.Queue()
            self.host.set_drop_pose_handler(lambda guest, payload: drops.put_nowait(payload))
            self.assertTrue(self.client.send_drop_pose(b"drop" * 12))
            self.assertEqual(await asyncio.wait_for(drops.get(), 2), b"drop" * 12)

            guest_id = self.request["guest_id"]
            for action in ("snapshot", "open-door"):
                self.assertEqual(await self.client.request({"action": action, "guest_id": guest_id}),
                                 {"authenticated_guest": guest_id, "claimed_guest": guest_id})
            counts = packet_mix()
            reliable = [counts[f"sent_{kind}_stream_frame_bytes"] for kind in ("snapshot", "interaction", "session")]
            self.assertTrue(all(reliable))
            self.assertEqual(counts["sent_stream_frame_bytes"], sum(reliable))
            self.assertEqual(counts["received_stream_frame_bytes"], sum(reliable))
            for stage in ("queued", "decoded"):
                self.assertEqual(counts[f"{stage}_unreal_payload_1_to_63_packets"], 2)
            for direction in ("sent", "received"):
                self.assertGreaterEqual(counts[f"{direction}_datagram_packets"], 2)
                self.assertGreater(counts[f"{direction}_datagram_bytes"], 96)
                self.assertEqual(sum(counts.get(f"{packing}_{direction}_packets", 0)
                                     for packing in ("single_datagram", "bundled_datagrams")),
                                 counts[f"{direction}_datagram_packets"])
                self.assertGreater(counts[f"{direction}_stream_packets"], 0)
                self.assertEqual(counts[f"{direction}_unreal_compact_frames"], 2)
                self.assertEqual(counts[f"{direction}_unreal_compact_frame_bytes"], 98)
                self.assertEqual(counts[f"{direction}_drop_pose_frames"], 1)
                self.assertEqual(counts[f"{direction}_drop_pose_frame_bytes"], 56)

            payload = b"replicated state" * 100
            self.game_client.sendto(payload, self.client.address)
            forwarded, _ = await self.host_inbox.next()
            self.assertEqual(forwarded, payload)
            await self.exchange(1450)
            counts = packet_mix()
            for stage in ("queued", "decoded"):
                self.assertEqual(counts[f"{stage}_unreal_payload_1_to_63_packets"], 2)
                self.assertEqual(counts[f"{stage}_unreal_payload_over_1024_packets"], 3)
            for direction in ("sent", "received"):
                self.assertEqual(counts[f"{direction}_unreal_fragment_frames"], 5)
        self.assertIsNone(link._configuration(is_client=True).quic_logger)
        await self.exchange(48)
        self.assertEqual(packet_mix(), counts)

    def test_quic_packet_mix_classifies_control_and_combined_frames(self):
        with link.measure_quic_packet_mix() as packet_mix:
            logger = link._configuration(is_client=True).quic_logger
            trace = logger.start_trace(is_client=True, odcid=b"test-cid")
            for frames, length in ((["ack", "padding"], 32), (["ack", "ping"], 44),
                                   (["ack", "stream", "datagram"], 56)):
                trace.log_event(category="transport", event="packet_sent",
                                data={"frames": [{"frame_type": kind} for kind in frames],
                                      "raw": {"length": length}, "header": {"packet_number": "9"}})
            self.assertEqual(packet_mix(), {
                "sent_ack_only_packets": 1, "sent_ack_only_bytes": 32,
                "sent_control_only_packets": 1, "sent_control_only_bytes": 44,
                "sent_mixed_packets": 1, "sent_mixed_bytes": 56,
            })
            single = [{"frame_type": "ack"}, {"frame_type": "datagram", "length": 27}]
            bundled = [{"frame_type": "datagram", "length": 31}, {"frame_type": "datagram", "length": 56}]
            for event, direction in (("packet_sent", "sent"), ("packet_received", "received")):
                for frames, length in ((single, 61), (bundled, 119)):
                    trace.log_event(category="transport", event=event,
                                    data={"frames": frames, "raw": {"length": length}})
                trace.finish_receive()
                counts = packet_mix()
                self.assertEqual(counts[f"{direction}_datagram_bytes"], 180)
                self.assertEqual(counts[f"single_datagram_{direction}_packets"], 1)
                self.assertEqual(counts[f"single_datagram_{direction}_packet_bytes"], 61)
                self.assertEqual(counts[f"single_datagram_{direction}_payload_bytes"], 27)
                self.assertEqual(counts[f"bundled_datagrams_{direction}_packets"], 1)
                self.assertEqual(counts[f"bundled_datagrams_{direction}_packet_bytes"], 119)
                self.assertEqual(counts[f"bundled_datagrams_{direction}_payload_bytes"], 87)
            stream = SimpleNamespace(sender=SimpleNamespace(is_finished=False))
            trace.track_send(4, True, {4: stream})
            for offset, size in ((0, 11), (8, 10)):
                trace.log_event(category="transport", event="packet_sent",
                                data={"frames": [{"frame_type": "stream", "stream_id": 4,
                                                  "length": size, "offset": offset}],
                                      "raw": {"length": size + 12}})
            self.assertEqual(packet_mix()["sent_snapshot_stream_frame_bytes"], 21)
            self.assertEqual(packet_mix()["sent_snapshot_stream_retransmit_bytes"], 3)
            stream.sender.is_finished = True
            trace.track_send(8, False, {4: stream})
            self.assertEqual(set(trace.sent_streams), {8})
            self.assertEqual(trace.to_dict()["events"], [])

    async def test_link_exchanges_unreal_sized_and_fragmented_packets(self):
        self.assertTrue((await self.connect_guest())["accepted"])
        self.assertTrue(self.client.connected)
        self.assertTrue(self.host.connected(self.request["guest_id"]))
        if os.name == "nt":
            address = self.client._protocol._transport.get_extra_info("sockname")
            verify_loopback_socket(os.getpid(), address[1])
        sizes = (1, 1024, 1200, 4097, 16_384)
        for size in sizes:
            await self.exchange(size)
        fragments = sum((size + link._FRAGMENT_SIZE - 1) // link._FRAGMENT_SIZE for size in sizes)
        for relay in (self.host, self.client):
            stats = relay.statistics()
            self.assertEqual(stats["schema_version"], 1)
            self.assertEqual(stats["game_packets_queued"], len(sizes))
            self.assertEqual(stats["game_packets_reassembled"], len(sizes))
            self.assertEqual(stats["game_packets_delivered"], len(sizes))
            self.assertEqual(stats["game_payload_bytes_queued"], sum(sizes))
            self.assertEqual(stats["game_payload_bytes_delivered"], sum(sizes))
            self.assertEqual(stats["game_wire_payload_bytes_received"], sum(sizes))
            self.assertEqual(stats["game_fragments_queued"], fragments)
            self.assertEqual(stats["game_fragments_received"], fragments)
            self.assertGreater(stats["quic_datagrams_sent"], 0)
            self.assertGreater(stats["quic_datagrams_received"], 0)
            self.assertGreater(stats["quic_payload_bytes_sent"], sum(sizes))
            self.assertGreater(stats["quic_payload_bytes_received"], sum(sizes))
            self.assertGreaterEqual(stats["relay_queue_departed_frames"], fragments)
            self.assertGreaterEqual(stats["relay_queue_wait_total_ns"], stats["relay_queue_wait_max_ns"])
            self.assertEqual(stats["relay_queue_expired_frames"], 0)
            stats["game_packets_queued"] = 0
            self.assertEqual(relay.statistics()["game_packets_queued"], len(sizes))

    async def test_ack_pacing_applies_only_to_admitted_gameplay_links(self):
        catalog = await start_client()
        self.addAsyncCleanup(catalog.close)
        self.assertTrue((await self.connect_guest(request=dict(self.request, catalog=True), client=catalog))["accepted"])
        catalog_host = self.host._catalog_protocols[self.request["guest_id"]]
        catalog_delay = catalog._protocol._quic._ack_delay
        self.assertLess(catalog_delay, link._GAME_ACK_DELAY)
        self.assertEqual(catalog_host._quic._ack_delay, catalog_delay)
        await catalog.close()
        await self.wait_for_host_release()

        self.assertTrue((await self.connect_guest())["accepted"])
        self.assertEqual(self.client._protocol._quic._ack_delay, link._GAME_ACK_DELAY)
        self.assertEqual(self.host._protocols[self.request["guest_id"]]._quic._ack_delay, link._GAME_ACK_DELAY)
        await self.exchange(128)

    async def test_admitted_idle_link_has_a_20_hz_worker_heartbeat_without_unreal_frames(self):
        self.assertTrue((await self.connect_guest())["accepted"])
        client_before = self.client.statistics()
        host_before = self.host.statistics()
        await asyncio.sleep(.62)
        client_after = self.client.statistics()
        host_after = self.host.statistics()
        queued = client_after["keepalive_probes_queued"] - client_before["keepalive_probes_queued"]
        acked = client_after["keepalive_probes_acked"] - client_before["keepalive_probes_acked"]
        self.assertGreaterEqual(queued, 10)
        self.assertLessEqual(queued, 14)
        self.assertGreaterEqual(acked, queued - 2)
        self.assertEqual(client_after["keepalive_ticks_congested"], 0)
        self.assertGreaterEqual(host_after["quic_datagrams_received"] - host_before["quic_datagrams_received"], acked)
        self.assertGreater(client_after["keepalive_rtt_us"], 0)
        self.assertEqual(client_after["game_packets_queued"], 0)
        self.assertEqual(host_after["game_packets_queued"], 0)

    async def test_heartbeat_timing_matches_admitted_echoes_and_detaches(self):
        with self.assertRaisesRegex(LinkError, "requires one admitted gameplay seat"):
            with link.measure_heartbeat_timing(self.client):
                pass

        self.assertTrue((await self.connect_guest())["accepted"])
        client = self.client._protocol
        host = self.host._protocols[self.request["guest_id"]]
        transports = client._transport, host._transport
        proactor = getattr(asyncio.get_running_loop(), "_proactor", None)
        iocp_methods = (proactor._register, proactor.send, proactor.sendto) if proactor is not None else None

        with (link.measure_heartbeat_timing(self.client) as guest_frame,
              link.measure_heartbeat_timing(self.host) as host_frame):
            with self.assertRaisesRegex(LinkError, "already being measured"):
                with link.measure_heartbeat_timing(self.host):
                    pass
            async with asyncio.timeout(2):
                while not any(row["queued_ns"] and row["received_ns"] for row in guest_frame()):
                    await asyncio.sleep(.01)
            guest = next(row for row in guest_frame() if row["queued_ns"] and row["received_ns"])
            peer = next(row for row in host_frame() if row["sequence"] == guest["sequence"])
            times = [
                guest["queued_ns"], guest["udp_handoff_first_ns"], guest["udp_handoff_last_ns"],
                peer["udp_received_ns"], peer["received_ns"], peer["queued_ns"],
                peer["udp_handoff_first_ns"], peer["udp_handoff_last_ns"],
                guest["udp_received_ns"], guest["received_ns"],
            ]
            self.assertEqual(times, sorted(times))
            self.assertGreaterEqual(guest["udp_handoff_count"], 1)
            self.assertGreaterEqual(peer["udp_handoff_count"], 1)
            if proactor is not None:
                fields = ("udp_send_iocp_submit_ns", "udp_send_iocp_result_ns", "udp_receive_iocp_result_ns")
                async with asyncio.timeout(2):
                    while True:
                        peers = {row["sequence"]: row for row in host_frame()}
                        pair = next(((row, host_row) for row in guest_frame()
                                     if (host_row := peers.get(row["sequence"])) is not None
                                     and all(seat[field] is not None for seat in (row, host_row) for field in fields)),
                                    None)
                        if pair is not None:
                            break
                        await asyncio.sleep(.01)
                for row in pair:
                    self.assertLessEqual(row["udp_handoff_first_ns"], row["udp_send_iocp_submit_ns"])
                    self.assertLessEqual(row["udp_send_iocp_submit_ns"], row["udp_send_iocp_result_ns"])
                    self.assertLessEqual(row["udp_receive_iocp_result_ns"], row["udp_received_ns"])

        captured_guest, captured_host = guest_frame(), host_frame()
        self.assertIsNone(client._heartbeat_timing)
        self.assertIsNone(host._heartbeat_timing)
        self.assertEqual((client._transport, host._transport), transports)
        if proactor is not None:
            self.assertEqual((proactor._register, proactor.send, proactor.sendto), iocp_methods)
            self.assertNotIn(proactor, link._HEARTBEAT_IOCP_HOOKS)
        acks = self.client.statistics()["keepalive_probes_acked"]
        async with asyncio.timeout(2):
            while self.client.statistics()["keepalive_probes_acked"] <= acks:
                await asyncio.sleep(.01)
        self.assertEqual(guest_frame(), captured_guest)
        self.assertEqual(host_frame(), captured_host)

    def test_heartbeat_timing_retains_only_the_recent_rows(self):
        trace = link._HeartbeatTimingTrace()
        limit = link._HEARTBEAT_TIMING_HISTORY
        for sequence in range(limit + 3):
            trace.row(sequence).queued_ns = 1
        self.assertEqual([row["sequence"] for row in trace.frame()], list(range(3, limit + 3)))

    def test_heartbeat_iocp_matches_receives_by_identity_across_inline_completion(self):
        proactor = SimpleNamespace(_register=lambda _ov, _sock, finish: finish(), send=Mock(), sendto=Mock())
        hooks = link._HeartbeatIocpHooks(proactor)
        self.addCleanup(hooks.restore)
        sock = object()
        trace = hooks.traces[sock] = link._HeartbeatIocpTrace()
        first = bytes(bytearray(b"same payload"))
        second = bytes(bytearray(b"same payload"))
        self.assertIsNot(first, second)

        # The next result can be harvested before the previous datagram is dispatched.
        with patch.object(link, "perf_counter_ns", side_effect=(10, 20)):
            proactor._register(None, sock, lambda: (first, ("127.0.0.1", 10000)))
            proactor._register(None, sock, lambda: (second, ("127.0.0.1", 10000)))
        self.assertEqual(trace.take_receive_ns(first), 10)
        self.assertEqual(trace.take_receive_ns(second), 20)
        self.assertIsNone(trace.take_receive_ns(first))

        limit = link._HEARTBEAT_IOCP_RECEIVE_HISTORY
        packets = [index.to_bytes(2) for index in range(limit + 1)]
        for index, packet in enumerate(packets):
            trace.record_receive(packet, index)
        self.assertEqual(len(trace.received), limit)
        self.assertIsNone(trace.take_receive_ns(packets[0]))
        self.assertEqual(trace.take_receive_ns(packets[-1]), limit)

    async def test_heartbeat_continues_after_eight_missing_echoes(self):
        self.assertTrue((await self.connect_guest())["accepted"])
        host = self.host._protocols[self.request["guest_id"]]
        enqueue = host._queue_presentation

        def drop_echo(header, payload):
            if header == link._HEARTBEAT_HEADER:
                return False
            return enqueue(header, payload)

        with patch.object(host, "_queue_presentation", side_effect=drop_echo):
            before = self.client.statistics()
            await asyncio.sleep(.63)
            after = self.client.statistics()
            self.assertGreaterEqual(after["keepalive_probes_queued"] - before["keepalive_probes_queued"], 10)
            self.assertEqual(after["keepalive_probes_acked"], before["keepalive_probes_acked"])
        async with asyncio.timeout(1):
            while self.client.statistics()["keepalive_probes_acked"] == after["keepalive_probes_acked"]:
                await asyncio.sleep(.01)
        self.assertGreater(self.client.statistics()["keepalive_rtt_us"], 0)

    async def test_game_udp_burst_reuses_the_next_turn_flush_and_keeps_order(self):
        self.assertTrue((await self.connect_guest())["accepted"])
        protocol = self.client._protocol
        before = self.client.statistics()
        packets = [bytes([index + 1]) + bytes(47) for index in range(24)]
        first = None
        for packet in packets:
            protocol.forward_game_packet(packet)
            if first is None:
                first = protocol._transmit_task
            self.assertIs(protocol._transmit_task, first)
        self.assertIsNotNone(first)
        self.assertEqual(self.client.statistics()["quic_datagrams_sent"], before["quic_datagrams_sent"])

        await asyncio.sleep(0)
        self.assertIsNone(protocol._transmit_task)
        self.assertGreater(self.client.statistics()["quic_datagrams_sent"], before["quic_datagrams_sent"])
        self.assertEqual([(await self.host_inbox.next())[0] for _ in packets], packets)
        self.assertLess(self.client.statistics()["quic_datagrams_sent"] - before["quic_datagrams_sent"], len(packets))

        for packet in packets:
            self.game_client.sendto(packet[::-1], self.client.address)
        self.assertEqual([(await self.host_inbox.next())[0] for _ in packets], [packet[::-1] for packet in packets])
        after = self.client.statistics()
        self.assertEqual(after["relay_queue_evicted_frames"], before["relay_queue_evicted_frames"])
        self.assertEqual(after["relay_queue_expired_frames"], before["relay_queue_expired_frames"])

        protocol.forward_game_packet(b"first queued packet")
        scheduled = protocol._transmit_task
        self.assertIsNotNone(scheduled)
        protocol.transmit()
        self.assertTrue(scheduled.cancelled())
        protocol.forward_game_packet(b"packet queued after immediate send")
        self.assertIsNotNone(protocol._transmit_task)
        self.assertIsNot(protocol._transmit_task, scheduled)
        self.assertEqual((await self.host_inbox.next())[0], b"first queued packet")
        self.assertEqual((await self.host_inbox.next())[0], b"packet queued after immediate send")

    async def test_relay_statistics_count_overflow_and_expiry(self):
        self.assertTrue((await self.connect_guest())["accepted"])
        protocol = self.client._protocol
        payload = secrets.token_bytes(2 * link._FRAGMENT_SIZE)
        now = protocol._loop.time()
        with patch.object(protocol, "transmit"), patch.object(protocol._loop, "time", return_value=now):
            for _ in range(link._MAX_QUEUED_FRAMES // 2 + 1):
                protocol.forward_game_packet(payload)
            protocol._forward_presentation(link._WEAPON_SHOT_HEADER, b"full queue")
            stats = self.client.statistics()
            self.assertEqual(stats["game_fragments_queued"], link._MAX_QUEUED_FRAMES + 2)
            self.assertEqual(stats["relay_queue_max_frames"], link._MAX_QUEUED_FRAMES)
            self.assertEqual(stats["relay_queue_evicted_frames"], 2)
            self.assertEqual(stats["weapon_cues_rejected_full_queue"], 1)
            protocol._expire_game_queue(now + link._GAME_QUEUE_AGE + .001)
            self.assertEqual(self.client.statistics()["relay_queue_expired_frames"], link._MAX_QUEUED_FRAMES)
            self.assertFalse(protocol._quic._datagrams_pending)

    async def test_compact_packets_evict_one_at_a_time_and_reject_invalid_lengths(self):
        self.assertTrue((await self.connect_guest())["accepted"])
        protocol = self.client._protocol
        pending = protocol._quic._datagrams_pending
        payload = b"same stock packet"
        with patch.object(protocol, "_transmit_soon"):
            for _ in range(link._MAX_QUEUED_FRAMES + 1):
                protocol.forward_game_packet(payload)
            self.assertEqual(list(pending), [link._COMPACT_GAME_HEADER + payload] * link._MAX_QUEUED_FRAMES)
            self.assertEqual(protocol._stats.relay_queue_evicted_frames, 1)
            pending.clear()
            protocol._game_enqueued.clear()
        stats = protocol._stats
        before = stats.game_fragments_rejected
        for size in (0, link._FRAGMENT_SIZE + 1):
            frame = DatagramFrameReceived(link._COMPACT_GAME_HEADER + bytes(size))
            self.assertIsNone(protocol._game_payload(frame))
        self.assertEqual(stats.game_fragments_rejected - before, 2)

    async def test_full_game_queue_keeps_latest_heartbeat_and_evicts_only_oldest_presentation(self):
        self.assertTrue((await self.connect_guest())["accepted"])
        protocol = self.client._protocol
        pending = protocol._quic._datagrams_pending
        now = protocol._loop.time()
        pose = link._PROP_POSE_HEADER + b"prop"
        avatar = link._AVATAR_POSE_HEADER + b"avatar"
        hammer = link._WEAPON_SHOT_HEADER + b"hammer"
        pulse = link._HEARTBEAT_SEQUENCE.pack
        with (patch.object(protocol, "_transmit_soon"),
              patch.object(protocol._loop, "time", return_value=now) as clock):
            for header, payload in ((link._PROP_POSE_HEADER, b"prop"), (link._AVATAR_POSE_HEADER, b"avatar"),
                                    (link._WEAPON_SHOT_HEADER, b"hammer")):
                self.assertTrue(protocol._queue_presentation(header, payload))
            for index in range(link._MAX_QUEUED_FRAMES - 3):
                protocol.forward_game_packet(bytes([index]))
            before = list(pending)
            self.assertEqual(before[:3], [pose, avatar, hammer])
            self.assertTrue(protocol._queue_presentation(link._HEARTBEAT_HEADER, pulse(10)))
            self.assertEqual(len(pending), link._MAX_QUEUED_FRAMES + 1)
            self.assertEqual(list(pending)[1:], before)

            protocol.forward_game_packet(b"next Unreal packet")
            self.assertEqual(list(pending)[1:3], [avatar, hammer])
            self.assertEqual(protocol._stats.relay_queue_evicted_frames, 1)
            self.assertEqual(len(pending), len(protocol._game_enqueued))

            clock.return_value += link.STATE_INTERVAL
            self.assertTrue(protocol._queue_presentation(link._HEARTBEAT_HEADER, pulse(11)))
            self.assertEqual(pending[0], link._HEARTBEAT_HEADER + pulse(11))
            self.assertEqual(protocol._stats.heartbeat_frames_replaced, 1)
            protocol._expire_game_queue(now + link._GAME_QUEUE_AGE + .001)
            self.assertEqual(list(pending), [link._HEARTBEAT_HEADER + pulse(11)])
            self.assertEqual(list(protocol._game_enqueued), [clock.return_value])

    async def test_heartbeat_uses_a_send_budget_too_small_for_the_queued_game_fragments(self):
        self.assertTrue((await self.connect_guest())["accepted"])
        protocol = self.client._protocol
        quic = protocol._quic
        pending = quic._datagrams_pending
        packet = secrets.token_bytes(link._FRAGMENT_SIZE)
        now = protocol._loop.time()
        with (patch.object(protocol._loop, "time", return_value=now),
              patch.object(quic._loss._pacer, "next_send_time", return_value=None),
              patch.object(quic, "_write_ack_frame"),
              patch.object(quic, "_write_connection_limits"),
              patch.object(protocol, "_transmit_soon"),
              patch.object(protocol._transport, "sendto") as send):
            protocol.forward_game_packet(packet)
            game_pending = list(pending)
            self.assertTrue(protocol._queue_presentation(link._HEARTBEAT_HEADER, link._HEARTBEAT_SEQUENCE.pack(10)))
            with patch.object(quic._loss._cc, "congestion_window", quic._loss.bytes_in_flight + 160):
                protocol.transmit()
            self.assertEqual(list(pending), game_pending)
            self.assertEqual(list(protocol._game_enqueued), [now])
            self.assertEqual(send.call_count, 1)
            self.assertLess(len(send.call_args.args[0]), 160)

    async def test_heartbeat_leaves_with_a_bulk_stream_under_a_tight_budget(self):
        self.assertTrue((await self.connect_guest())["accepted"])
        protocol = self.host._protocols[self.request["guest_id"]]
        quic = protocol._quic
        pending = quic._datagrams_pending
        game = Random(7).randbytes(link._FRAGMENT_SIZE)
        bulk = bytes(2 * link._STREAM_RESERVATION_BYTES)
        now = protocol._loop.time()
        original_departed = protocol._stats.relay_queue_departed_frames
        with (patch.object(protocol._loop, "time", return_value=now) as clock,
              patch.object(quic._loss._pacer, "next_send_time", return_value=None),
              patch.object(quic, "_write_ack_frame"),
              patch.object(quic, "_write_connection_limits"),
              patch.object(protocol, "_transmit_soon"),
              patch.object(protocol._transport, "sendto") as send):
            protocol.forward_game_packet(game)
            game_pending = list(pending)
            clock.return_value += .01
            self.assertTrue(protocol._queue_presentation(link._HEARTBEAT_HEADER, link._HEARTBEAT_SEQUENCE.pack(10)))
            stream_id = quic.get_next_available_stream_id()
            with patch.object(protocol, "transmit"):
                protocol._send_action_stream(stream_id, bulk)
            with patch.object(quic._loss._cc, "congestion_window", quic._loss.bytes_in_flight + 160):
                protocol.transmit()
            self.assertEqual(list(pending), game_pending)
            self.assertEqual(list(protocol._game_enqueued), [now])
            self.assertEqual(protocol._next_game_expiry, now + link._GAME_QUEUE_AGE)
            self.assertEqual(protocol._stats.relay_queue_departed_frames, original_departed + 1)
            self.assertGreater(quic._streams[stream_id].sender.highest_offset, 0)
            self.assertEqual(protocol._stats.large_interaction_priority_passes, 1)
            self.assertEqual(send.call_count, 1)

    async def test_prop_pose_replaces_pending_pose_without_growing_the_queue(self):
        self.assertTrue((await self.connect_guest())["accepted"])
        protocol = self.client._protocol
        pending = protocol._quic._datagrams_pending
        now = protocol._loop.time()
        with patch.object(protocol, "transmit"), patch.object(protocol._loop, "time", return_value=now):
            self.assertTrue(self.client.send_prop_pose(b"old"))
            for _ in range(link._MAX_QUEUED_FRAMES - 1):
                protocol.forward_game_packet(b"Unreal")
            unreal_frames = list(pending)[1:]
            self.assertTrue(self.client.send_prop_pose(b"latest"))
            self.assertEqual(list(pending), [link._PROP_POSE_HEADER + b"latest", *unreal_frames])
            protocol._expire_game_queue(now + link._GAME_QUEUE_AGE + .001)
            self.assertFalse(pending)
            for _ in range(link._MAX_QUEUED_FRAMES):
                protocol.forward_game_packet(b"Unreal")
            self.assertFalse(self.client.send_prop_pose(b"full queue"))
            self.assertEqual(len(pending), link._MAX_QUEUED_FRAMES)
            stats = self.client.statistics()
            self.assertEqual(stats["prop_pose_datagrams_queued"], 1)
            self.assertEqual(stats["prop_pose_datagrams_replaced"], 1)

    async def test_stock_drop_motion_coalesces_per_item_without_replacing_a_prop_grip(self):
        guest = self.request["guest_id"]
        self.assertTrue((await self.connect_guest())["accepted"])
        protocol = self.client._protocol
        now = protocol._loop.time()
        pack = native_resident_inventory_drop.pack_pose
        epoch, first, second = "a" * 32, "b" * 32, "c" * 32
        transform = {"position": [14, 165, -321], "rotation": [15, 25, 35], "scale": [1, 1, 1]}
        old = pack(epoch, first, 1, True, transform)
        other = pack(epoch, second, 2, True, transform)
        new = pack(epoch, first, 3, False, transform)
        with patch.object(protocol, "transmit"), patch.object(protocol._loop, "time", return_value=now):
            self.assertTrue(self.client.send_prop_pose(b"held prop"))
            self.assertTrue(self.client.send_drop_pose(old))
            self.assertTrue(self.client.send_drop_pose(other))
            self.assertTrue(self.client.send_drop_pose(new))
            self.assertEqual(list(protocol._quic._datagrams_pending), [
                link._PROP_POSE_HEADER + b"held prop",
                link._DROP_POSE_HEADER + new,
                link._DROP_POSE_HEADER + other,
            ])
        received = asyncio.Queue()
        self.host.set_drop_pose_handler(lambda owner, payload: received.put_nowait((owner, payload)))
        protocol.transmit()
        self.assertEqual(await asyncio.wait_for(received.get(), 1), (guest, new))
        self.assertEqual(await asyncio.wait_for(received.get(), 1), (guest, other))

        woke = asyncio.Event()
        self.client.set_drop_pose_handler(woke.set)
        self.host.send_drop_poses(lambda _: (new,), lambda owner: owner == guest)
        await asyncio.wait_for(woke.wait(), 1)
        self.assertEqual([packet for _, packet in self.client.take_drop_poses()], [new])

    async def test_guest_retains_distinct_drop_poses_and_discards_older_samples(self):
        self.assertTrue((await self.connect_guest())["accepted"])
        protocol = self.client._protocol
        epoch = "a" * 32
        pack = native_resident_inventory_drop.pack_pose
        transform = {"position": [14, 165, -321], "rotation": [15, 25, 35], "scale": [1, 1, 1]}
        poses = [pack(epoch, f"{index:032x}", 2, True, transform) for index in range(48)]
        old = pack(epoch, f"{0:032x}", 1, False, transform)
        refreshed = pack(epoch, f"{1:032x}", 3, False, transform)
        other_visit = pack("b" * 32, f"{1:032x}", 1, False, transform)
        invalid = pack(epoch, f"{2:032x}", 3, 4, transform)
        # Drive the receive callback in wire arrival order while world projection is busy.
        for payload in (*poses, old, refreshed, other_visit, invalid, poses[2][:-1]):
            protocol.quic_event_received(DatagramFrameReceived(link._DROP_POSE_HEADER + payload))
        expected = {poses[0], *poses[2:], refreshed, other_visit}
        batch = self.client.take_drop_poses()
        self.assertEqual(len(batch), len(expected))
        self.assertEqual({packet for _, packet in batch}, expected)
        self.assertEqual(self.client.take_drop_poses(), [])

    async def test_guest_drop_pose_batch_flushes_once_and_delivers_each_stock_pose(self):
        guest = self.request["guest_id"]
        self.assertTrue((await self.connect_guest())["accepted"])
        protocol = self.client._protocol
        received = asyncio.Queue()
        self.host.set_drop_pose_handler(lambda owner, payload: received.put_nowait((owner, payload)))
        epoch = "a" * 32
        poses = tuple(
            native_resident_inventory_drop.pack_pose(epoch, f"{index:032x}", index, index != 8, {
                "position": [14 + index, 165, -321], "rotation": [15, 25, 35], "scale": [1, 1, 1],
            })
            for index in range(1, 9)
        )
        for batch in ((poses[0],), poses):
            before = self.client.statistics()["quic_datagrams_sent"]
            self.client.send_drop_poses(batch)
            self.assertIsNotNone(protocol._transmit_task)
            self.assertEqual(self.client.statistics()["quic_datagrams_sent"], before)
            await asyncio.sleep(0)
            self.assertIsNone(protocol._transmit_task)
            self.assertEqual(self.client.statistics()["quic_datagrams_sent"], before + 1)
            for pose in batch:
                self.assertEqual(await asyncio.wait_for(received.get(), 1), (guest, pose))
            self.assertTrue(received.empty())

    async def test_relay_expiry_keeps_new_packets_and_replacement_poses(self):
        self.assertTrue((await self.connect_guest())["accepted"])
        protocol = self.client._protocol
        pending = protocol._quic._datagrams_pending
        now = protocol._loop.time()
        with patch.object(protocol, "transmit"), patch.object(protocol._loop, "time", return_value=now) as clock:
            self.assertTrue(self.client.send_prop_pose(b"old"))
            protocol.forward_game_packet(secrets.token_bytes(link._FRAGMENT_SIZE + 1))
            clock.return_value = now + link._GAME_QUEUE_AGE / 2
            self.assertTrue(self.client.send_prop_pose(b"fresh"))
            update = b"new Unreal packet"
            protocol.forward_game_packet(update)

            protocol._expire_game_queue(now + link._GAME_QUEUE_AGE + .001)
            self.assertEqual(list(pending), [
                link._PROP_POSE_HEADER + b"fresh",
                link._COMPACT_GAME_HEADER + update,
            ])
            self.assertEqual(self.client.statistics()["relay_queue_expired_frames"], 2)
            protocol._expire_game_queue(clock.return_value + link._GAME_QUEUE_AGE + .001)
            self.assertFalse(pending)
            self.assertEqual(self.client.statistics()["relay_queue_expired_frames"], 4)

    async def test_relay_wait_tracks_frames_that_depart_in_separate_batches(self):
        self.assertTrue((await self.connect_guest())["accepted"])
        protocol = self.client._protocol
        pending = protocol._quic._datagrams_pending
        now = protocol._loop.time()
        with patch.object(protocol, "transmit"), patch.object(protocol._loop, "time", return_value=now):
            protocol.forward_game_packet(b"old")
            protocol.forward_game_packet(b"new")

        with patch.object(link.QuicConnectionProtocol, "transmit", side_effect=pending.popleft), \
                patch.object(protocol._loop, "time", side_effect=(now + .03, now + .07)):
            protocol.transmit()
            self.assertEqual(len(pending), 1)
            protocol.transmit()

        stats = self.client.statistics()
        self.assertFalse(pending)
        self.assertEqual(stats["relay_queue_departed_frames"], 2)
        self.assertAlmostEqual(stats["relay_queue_wait_total_ns"], 100_000_000, delta=10)
        self.assertAlmostEqual(stats["relay_queue_wait_max_ns"], 70_000_000, delta=10)
        self.assertEqual(stats["relay_queue_wait_over_20ms_frames"], 2)
        self.assertEqual(stats["relay_queue_wait_over_50ms_frames"], 1)

    async def test_avatar_poses_coalesce_independently_from_prop_and_unreal_frames(self):
        self.assertTrue((await self.connect_guest())["accepted"])
        guest_id = self.request["guest_id"]
        upstream, downstream = self.client._protocol, self.host._protocols[guest_id]
        peers = ((upstream, self.client.send_avatar_pose),
                 (downstream, lambda packet: downstream._forward_presentation(link._AVATAR_POSE_HEADER, packet)))
        with patch.object(upstream._loop, "time", return_value=upstream._loop.time()):
            for protocol, send in peers:
                with self.subTest(seat=type(protocol).__name__), patch.object(protocol, "transmit") as transmit:
                    send(b"old body pose")
                    protocol._forward_presentation(link._PROP_POSE_HEADER, b"grip pose")
                    for _ in range(link._MAX_QUEUED_FRAMES - 2):
                        protocol.forward_game_packet(b"Unreal")
                    pending = protocol._quic._datagrams_pending
                    unrelated = list(pending)[1:]
                    send(b"latest body pose")
                    self.assertEqual(list(pending), [link._AVATAR_POSE_HEADER + b"latest body pose", *unrelated])
                    transmit.assert_not_called()
                    self.assertIsNotNone(protocol._transmit_task)
        for seat in (self.client, self.host):
            stats = seat.statistics()
            self.assertEqual(stats["avatar_pose_datagrams_queued"], 1)
            self.assertEqual(stats["avatar_pose_datagrams_replaced"], 1)

    def test_reassembly_expires_older_partial_packet_and_preserves_live_packet(self):
        stats = link._TransportStatistics()
        assembler = link._Reassembler(stats)
        head = b"x" * link._FRAGMENT_SIZE
        size = len(head) + 1
        self.assertIsNone(assembler.receive(link._FRAGMENT_HEADER.pack(10, size, 0) + head, 0.0))
        self.assertIsNone(assembler.receive(link._FRAGMENT_HEADER.pack(11, size, 0) + head, 0.5))
        self.assertEqual(assembler.receive(link._FRAGMENT_HEADER.pack(11, size, 1) + b"y", 1.25), head + b"y")
        self.assertIsNone(assembler.receive(link._FRAGMENT_HEADER.pack(12, size, 1) + b"yz", 1.25))
        self.assertEqual(stats.reassembly_expired_packets, 1)
        self.assertEqual(stats.reassembly_max_pending_packets, 2)
        self.assertEqual(stats.game_packets_reassembled, 1)
        self.assertEqual(stats.game_fragments_received, 4)
        self.assertEqual(stats.game_fragments_rejected, 1)

    async def test_compressible_unreal_datagrams_cross_the_relay_without_changing_payload(self):
        self.assertTrue((await self.connect_guest())["accepted"])
        payload = b"repeated Unreal actor state" * 100 + secrets.token_bytes(1300)
        self.game_client.sendto(payload, self.client.address)
        received, address = await self.host_inbox.next()
        self.assertEqual(received, payload)
        self.game_host.sendto(payload, address)
        self.assertEqual((await self.client_inbox.next())[0], payload)
        for relay in (self.host, self.client):
            stats = relay.statistics()
            self.assertEqual(stats["game_packets_compressed"], 1)
            self.assertEqual(stats["game_payload_bytes_queued"], len(payload))
            self.assertLess(stats["game_wire_payload_bytes_queued"], len(payload) // 2)
            self.assertEqual(stats["game_wire_payload_bytes_received"], stats["game_wire_payload_bytes_queued"])

    async def test_modest_compression_can_remove_a_whole_unreal_fragment(self):
        self.assertTrue((await self.connect_guest())["accepted"])
        noise = Random(57).randbytes(940)
        # The two updates compress to a similar size. Only the larger one
        # otherwise needs a second relay fragment.
        for size, should_compress in ((1068, True), (1020, False)):
            with self.subTest(size=size):
                payload = noise.ljust(size, b"\0")
                encoded_size = len(zlib.compress(payload, level=1))
                self.assertLessEqual(encoded_size, link._FRAGMENT_SIZE)
                self.assertGreater(encoded_size, size - size // 8)
                before = [relay.statistics() for relay in (self.host, self.client)]
                self.game_client.sendto(payload, self.client.address)
                received, address = await self.host_inbox.next()
                self.assertEqual(received, payload)
                self.game_host.sendto(received, address)
                self.assertEqual((await self.client_inbox.next())[0], payload)
                for relay, previous in zip((self.host, self.client), before, strict=True):
                    stats = relay.statistics()
                    self.assertEqual(stats["game_fragments_queued"] - previous["game_fragments_queued"], 1)
                    self.assertEqual(stats["game_fragments_received"] - previous["game_fragments_received"], 1)
                    self.assertEqual(stats["game_packets_compressed"] - previous["game_packets_compressed"],
                                     int(should_compress))
                    self.assertEqual(stats["game_fragments_saved_by_compression"]
                                     - previous["game_fragments_saved_by_compression"], int(should_compress))
                    self.assertEqual(stats["game_wire_payload_bytes_queued"] - previous["game_wire_payload_bytes_queued"],
                                     encoded_size if should_compress else size)

    def test_compressed_game_datagrams_require_one_bounded_complete_stream(self):
        stats = link._TransportStatistics()
        receiver = link._Reassembler(stats)
        compressed = zlib.compress(b"a" * (link._MAX_GAME_PACKET + 1))
        for data in (compressed, zlib.compress(b"valid") + b"extra", b"not compressed"):
            frame = link._FRAGMENT_HEADER.pack(1, len(data), link._COMPRESSED_FRAGMENT) + data
            self.assertIsNone(receiver.receive(frame, time.monotonic()))
        self.assertEqual(stats.game_packets_reassembled, 0)
        self.assertEqual(stats.game_fragments_rejected, 3)

    @unittest.skipUnless(os.name == "nt", "Windows UDP ownership tables are required")
    async def test_resident_client_refuses_wildcard_game_socket_before_pinning_peer(self):
        client = await start_client(game_pid=os.getpid())
        self.addAsyncCleanup(client.close)
        self.assertTrue((await self.connect_guest(client=client))["accepted"])
        wildcard, _ = await asyncio.get_running_loop().create_datagram_endpoint(
            DatagramInbox, local_addr=("0.0.0.0", 0))
        self.addCleanup(wildcard.close)
        wildcard.sendto(b"wildcard socket", client.address)
        async with asyncio.timeout(3):
            while client.game_local_datagrams == 0:
                await asyncio.sleep(.01)
        self.assertIsNone(client.unreal_local_port)
        self.assertEqual(client.game_packets_sent, 0)

        self.game_client.sendto(b"qualified socket", client.address)
        received, _ = await self.host_inbox.next()
        self.assertEqual(received, b"qualified socket")
        self.assertEqual(client.unreal_local_port, self.game_client.get_extra_info("sockname")[1])

    async def test_reconnect_preserves_both_unreal_facing_endpoints(self):
        guest = self.request["guest_id"]
        self.request["runtime_id"] = self.client.runtime_id
        self.assertTrue((await self.connect_guest())["accepted"])
        host_endpoint = self.host.guest_endpoint(guest)
        client_endpoint = self.client.address
        await self.exchange(1200)

        await self.client.disconnect()
        self.assertEqual(await asyncio.wait_for(self.disconnected.get(), 3), guest)
        self.assertFalse(self.client.connected)
        self.assertFalse(self.host.connected(guest))
        self.game_client.sendto(b"detached", self.client.address)
        with self.assertRaises(TimeoutError):
            await asyncio.wait_for(self.host_inbox.messages.get(), 0.15)

        self.assertTrue((await self.connect_guest())["accepted"])
        self.assertEqual(self.host.guest_endpoint(guest), host_endpoint)
        self.assertEqual(self.host.guest_runtime_id(guest), self.client.runtime_id)
        self.assertEqual(self.client.address, client_endpoint)
        self.assertTrue(self.disconnected.empty())
        await self.exchange(1200)

    async def test_replacing_game_relays_closes_sockets_with_pending_windows_writes(self):
        loop = asyncio.get_running_loop()
        proactor = getattr(loop, "_proactor", None)
        if proactor is None:
            self.skipTest("This regression uses the Windows Proactor datagram transport")
        self.assertTrue((await self.connect_guest())["accepted"])
        guest = self.request["guest_id"]
        original_control = self.client._protocol
        replacements = (
            ("host", self.host._guest_routes[guest].transport, "send", None,
             lambda: self.host.refresh_guest_game_route(guest)),
            ("guest", self.client._transport, "sendto", self.game_client.get_extra_info("sockname"),
             self.client.renew_game_endpoint),
        )
        for side, endpoint, write_method, destination, replace in replacements:
            with self.subTest(side=side):
                self.addCleanup(endpoint.abort)
                sock = endpoint.get_extra_info("socket")
                write = loop.create_future()
                with patch.object(proactor, write_method, return_value=write):
                    endpoint.sendto(b"old game packet", destination)
                self.assertIs(endpoint._write_fut, write)
                await replace()
                self.assertTrue(write.cancelled())
                await asyncio.sleep(0)
                self.assertEqual(sock.fileno(), -1)
        self.assertIs(self.client._protocol, original_control)
        self.assertTrue(self.host.connected(guest))
        await self.exchange(1200)

    async def test_closing_the_session_cancels_pending_windows_game_writes(self):
        loop = asyncio.get_running_loop()
        proactor = getattr(loop, "_proactor", None)
        if proactor is None:
            self.skipTest("This regression uses the Windows Proactor datagram transport")
        self.assertTrue((await self.connect_guest())["accepted"])
        host = self.host._guest_routes[self.request["guest_id"]].transport
        guest = self.client._transport
        sockets = host.get_extra_info("socket"), guest.get_extra_info("socket")
        host_write, guest_write = loop.create_future(), loop.create_future()
        self.addCleanup(host.abort)
        self.addCleanup(guest.abort)
        with (patch.object(proactor, "send", return_value=host_write),
              patch.object(proactor, "sendto", return_value=guest_write)):
            host.sendto(b"old host packet")
            guest.sendto(b"old guest packet", self.game_client.get_extra_info("sockname"))
        self.assertIs(host._write_fut, host_write)
        self.assertIs(guest._write_fut, guest_write)
        await asyncio.gather(self.host.close(), self.client.close())
        await asyncio.sleep(0)
        self.assertTrue(host_write.cancelled())
        self.assertTrue(guest_write.cancelled())
        self.assertEqual([sock.fileno() for sock in sockets], [-1, -1])

    async def test_fresh_runtime_cannot_use_old_relay_and_rotates_only_on_explicit_admission(self):
        guest = self.request["guest_id"]
        original_request = dict(self.request, runtime_id=self.client.runtime_id)
        fresh = await start_client()
        self.addAsyncCleanup(fresh.close)
        fresh_request = dict(self.request, runtime_id=fresh.runtime_id)
        self.assertNotEqual(fresh.runtime_id, self.client.runtime_id)
        retired = False

        def admit(request):
            if request == original_request:
                return {"accepted": True}
            if request == fresh_request:
                return {"accepted": True, "rotate_game_route": retired}
            return {"accepted": False, "reason": "unexpected_guest"}

        with patch.object(self.host, "_admit_callback", admit):
            self.assertTrue((await self.connect_guest(original_request))["accepted"])
            old_endpoint = self.host.guest_endpoint(guest)
            await self.exchange(1200)
            await self.client.disconnect()
            self.assertEqual(await asyncio.wait_for(self.disconnected.get(), 3), guest)

            self.assertEqual(await self.connect_guest(fresh_request, client=fresh), {
                "accepted": False, "reason": "native_runtime_retiring",
            })
            self.assertFalse(fresh.connected)
            self.assertFalse(self.host.connected(guest))
            self.assertEqual(self.host.guest_endpoint(guest), old_endpoint)
            self.assertEqual(self.host.guest_runtime_id(guest), self.client.runtime_id)
            self.game_client.sendto(b"parked guest packet", fresh.address)
            self.game_host.sendto(b"parked host packet", old_endpoint)
            for inbox in (self.host_inbox, self.client_inbox):
                with self.assertRaises(TimeoutError):
                    await asyncio.wait_for(inbox.messages.get(), 0.15)

            retired = True
            self.assertEqual(await self.connect_guest(fresh_request, client=fresh), {"accepted": True})
            new_endpoint = self.host.guest_endpoint(guest)
            self.assertNotEqual(new_endpoint, old_endpoint)
            self.assertEqual(self.host.guest_runtime_id(guest), fresh.runtime_id)
            self.game_client.sendto(b"new runtime packet", fresh.address)
            self.assertEqual(await self.host_inbox.next(), (b"new runtime packet", new_endpoint))
            self.game_host.sendto(b"stale old route packet", old_endpoint)
            self.game_host.sendto(b"new route reply", new_endpoint)
            self.assertEqual(await self.client_inbox.next(), (b"new route reply", fresh.address))
            with self.assertRaises(TimeoutError):
                await asyncio.wait_for(self.client_inbox.messages.get(), 0.15)

    async def test_failed_authorized_rotation_retires_old_route_and_allows_retry(self):
        guest = self.request["guest_id"]
        original_request = dict(self.request, runtime_id=self.client.runtime_id)
        fresh = await start_client()
        self.addAsyncCleanup(fresh.close)
        fresh_request = dict(self.request, runtime_id=fresh.runtime_id)

        def admit(request):
            if request == original_request:
                return {"accepted": True}
            if request == fresh_request:
                return {"accepted": True, "rotate_game_route": True}
            return {"accepted": False, "reason": "unexpected_guest"}

        with patch.object(self.host, "_admit_callback", admit):
            self.assertTrue((await self.connect_guest(original_request))["accepted"])
            prior = self.host._guest_routes[guest]
            await self.client.disconnect()
            self.assertEqual(await asyncio.wait_for(self.disconnected.get(), 3), guest)
            self.assertFalse(prior.transport.is_closing())

            with (patch.object(self.host, "_create_game_route", side_effect=OSError("relay bind failed")) as opener,
                  self.assertLogs(link.__name__, level="WARNING")):
                self.assertEqual(await self.connect_guest(fresh_request, client=fresh), {
                    "accepted": False, "reason": "admission_failed",
                })
            opener.assert_awaited_once_with(guest)
            self.assertEqual(await asyncio.wait_for(self.disconnected.get(), 3), guest)
            self.assertFalse(fresh.connected)
            self.assertFalse(self.host.connected(guest))
            self.assertTrue(prior.transport.is_closing())
            self.assertIsNone(self.host.guest_endpoint(guest))
            self.assertIsNone(self.host.guest_runtime_id(guest))

            self.assertEqual(await self.connect_guest(fresh_request, client=fresh), {"accepted": True})
            self.assertEqual(self.host.guest_runtime_id(guest), fresh.runtime_id)
            self.game_client.sendto(b"retry after relay bind failure", fresh.address)
            self.assertEqual(await self.host_inbox.next(), (
                b"retry after relay bind failure", self.host.guest_endpoint(guest),
            ))

    async def test_travel_hold_drops_game_packets_keeps_control_and_releases_same_route(self):
        self.assertTrue((await self.connect_guest())["accepted"])
        guest = self.request["guest_id"]
        await self.exchange(1024)
        host_endpoint, client_endpoint = self.host.guest_endpoint(guest), self.client.address
        self.host.restrict_game_routes({guest})

        async def identify(guest_id, payload):
            return {"guest": guest_id, "echo": payload["echo"]}

        self.application_handler = identify
        with self.host.hold_game_routes():
            self.game_client.sendto(b"old client world", client_endpoint)
            self.game_host.sendto(b"old host world", host_endpoint)
            self.assertEqual(await self.client.request({"echo": "travelling"}), {"guest": guest, "echo": "travelling"})
            for inbox in (self.host_inbox, self.client_inbox):
                with self.assertRaises(TimeoutError):
                    await asyncio.wait_for(inbox.messages.get(), .15)
        self.assertTrue(self.host.connected(guest))
        self.assertEqual((self.host.guest_endpoint(guest), self.client.address), (host_endpoint, client_endpoint))
        await self.exchange(4097)

    async def test_travel_retires_congested_game_frames_and_partial_packets_preserving_control(self):
        self.assertTrue((await self.connect_guest())["accepted"])
        await self.exchange(48)
        guest = self.request["guest_id"]
        protocol = self.host._protocols[guest]
        size = link._FRAGMENT_SIZE
        data = Random(25).randbytes(2 * size)
        head = DatagramFrameReceived(link._FRAGMENT_HEADER.pack(70, len(data), 0) + data[:size])
        tail = DatagramFrameReceived(link._FRAGMENT_HEADER.pack(70, len(data), 1) + data[size:])
        protocol.quic_event_received(head)
        before = self.host.statistics()["relay_queue_route_discarded_frames"]
        heartbeat = link._HEARTBEAT_SEQUENCE.pack(90)
        with patch.object(protocol._quic, "datagrams_to_send", return_value=[]):
            self.host._from_game(guest, data)
            self.assertTrue(protocol._queue_presentation(link._HEARTBEAT_HEADER, heartbeat))
            self.assertEqual(len(protocol._quic._datagrams_pending), 3)
            with self.host.hold_game_routes():
                self.assertEqual(list(protocol._quic._datagrams_pending), [link._HEARTBEAT_HEADER + heartbeat])
                protocol.quic_event_received(head)
                self.assertIsNone(protocol._reassembler)
        self.assertEqual(self.host.statistics()["relay_queue_route_discarded_frames"] - before, 2)

        protocol.quic_event_received(tail)
        protocol.transmit()

        async def response(guest_id, request):
            return {"guest": guest_id, "echo": request["echo"]}

        self.application_handler = response
        self.assertEqual(await self.client.request({"echo": "new map"}), {"guest": guest, "echo": "new map"})
        await self.exchange(48)

    async def test_relay_socket_replacement_drops_only_old_game_data_on_both_seats(self):
        self.assertTrue((await self.connect_guest())["accepted"])
        await self.exchange(48)
        guest = self.request["guest_id"]
        server, client = self.host._protocols[guest], self.client._protocol
        block = b"pending game datagram"
        heartbeat = link._HEARTBEAT_SEQUENCE.pack(90)
        size = link._FRAGMENT_SIZE
        partial = DatagramFrameReceived(link._FRAGMENT_HEADER.pack(71, 2 * size, 0) + b"p" * size)
        for protocol, replace, statistics in ((server, lambda: self.host.refresh_guest_game_route(guest), self.host.statistics),
                                              (client, self.client.renew_game_endpoint, self.client.statistics)):
            with self.subTest(protocol=type(protocol).__name__):
                before = statistics()["relay_queue_route_discarded_frames"]
                with patch.object(protocol._quic, "datagrams_to_send", return_value=[]):
                    protocol.quic_event_received(partial)
                    self.assertIsNotNone(protocol._reassembler)
                    protocol.forward_game_packet(block)
                    self.assertTrue(protocol._queue_presentation(link._HEARTBEAT_HEADER, heartbeat))
                    await replace()
                    pending = protocol._quic._datagrams_pending
                    self.assertEqual(len(pending), 1)
                    self.assertTrue(pending[0].startswith(link._HEARTBEAT_HEADER))
                    self.assertIsNone(protocol._reassembler)
                self.assertEqual(statistics()["relay_queue_route_discarded_frames"] - before, 1)
        self.assertIs(self.client._protocol, client)
        self.assertIs(self.host._protocols[guest], server)
        await self.exchange(48)

    async def test_client_pins_game_socket_until_explicit_reset(self):
        alternate, alternate_inbox = await self.udp()
        self.assertTrue((await self.connect_guest())["accepted"])
        await self.exchange(1200)
        alternate.sendto(b"wrong sender", self.client.address)
        with self.assertRaises(TimeoutError):
            await asyncio.wait_for(self.host_inbox.messages.get(), 0.15)

        self.client.reset_game_endpoint()
        alternate.sendto(b"new socket", self.client.address)
        packet, endpoint = await self.host_inbox.next()
        self.assertEqual(packet, b"new socket")
        self.game_host.sendto(b"reply", endpoint)
        self.assertEqual(await alternate_inbox.next(), (b"reply", self.client.address))

    async def test_host_releases_only_disconnected_guest_endpoint(self):
        guest = self.request["guest_id"]
        self.assertTrue((await self.connect_guest())["accepted"])
        endpoint = self.host.guest_endpoint(guest)
        self.assertFalse(await self.host.release_guest(guest))
        self.assertEqual(self.host.guest_endpoint(guest), endpoint)

        await self.client.disconnect()
        self.assertEqual(await asyncio.wait_for(self.disconnected.get(), 3), guest)
        self.assertFalse(await self.host.release_guest(guest, runtime_id="f" * 32))
        self.assertEqual(self.host.guest_endpoint(guest), endpoint)
        self.assertTrue(await self.host.release_guest(guest))
        self.assertIsNone(self.host.guest_endpoint(guest))
        self.assertFalse(await self.host.release_guest(guest))
        self.assertTrue((await self.connect_guest())["accepted"])
        await self.exchange(1200)

    async def test_denied_guest_cannot_relay_and_does_not_take_slot(self):
        denied = dict(self.request, credential=secrets.token_urlsafe(24))
        self.assertEqual(await self.connect_guest(denied), {
            "accepted": False, "reason": "unexpected_guest",
        })
        self.assertFalse(self.client.connected)
        self.assertIsNone(self.host.guest_endpoint(self.request["guest_id"]))
        self.game_client.sendto(b"unadmitted", self.client.address)
        with self.assertRaises(TimeoutError):
            await asyncio.wait_for(self.host_inbox.messages.get(), 0.15)
        self.assertTrue((await self.connect_guest())["accepted"])

    async def test_second_link_cannot_replace_a_live_guest(self):
        self.assertTrue((await self.connect_guest())["accepted"])
        duplicate = await start_client()
        self.addAsyncCleanup(duplicate.close)
        self.assertEqual(await self.connect_guest(client=duplicate), {
            "accepted": False, "reason": "guest_already_connected",
        })
        self.assertFalse(duplicate.connected)
        self.assertTrue(self.client.connected)
        self.assertTrue(self.disconnected.empty())

    async def host_for_guests(self, *requests, max_game_guests=2):
        credentials = {request["guest_id"]: request for request in requests}

        def admit(request):
            expected = credentials.get(request["guest_id"])
            if request == expected:
                return {"accepted": True, "character_id": request["character_id"]}
            if expected and request == dict(expected, catalog=True):
                return {"accepted": True, "game_access": False, "catalog_version": 1}
            return {"accepted": False, "reason": "unexpected_guest"}

        async def identify(guest_id, payload):
            return {"authenticated_guest": guest_id, "claimed_guest": payload["guest_id"]}

        self.host = await start_host(
            "127.0.0.1", 0, *self.game_host.get_extra_info("sockname"),
            self.identity, admit, self.disconnected.put_nowait, on_request=identify,
            max_game_guests=max_game_guests,
        )
        self.addAsyncCleanup(self.host.close)

    def guest_request(self, guest_id):
        return dict(self.request, guest_id=guest_id, character_id=f"{guest_id}-character",
                    credential=secrets.token_urlsafe(24))

    async def test_opt_in_guests_have_independent_routes_actions_and_reconnect(self):
        second_request, third_request = self.guest_request("second"), self.guest_request("third")
        first, second, third = (request["guest_id"] for request in (self.request, second_request, third_request))
        await self.host_for_guests(self.request, second_request, third_request)
        second_client, third_client = await start_client(), await start_client()
        self.addAsyncCleanup(second_client.close)
        self.addAsyncCleanup(third_client.close)
        second_socket, second_inbox = await self.udp()

        responses = await asyncio.gather(self.connect_guest(), self.connect_guest(second_request, client=second_client))
        self.assertTrue(all(response["accepted"] for response in responses))
        self.assertEqual(await self.connect_guest(client=third_client), {
            "accepted": False, "reason": "guest_already_connected",
        })
        self.assertEqual(await self.connect_guest(third_request, client=third_client), {
            "accepted": False, "reason": "party_full",
        })
        self.assertIsNone(self.host.guest_endpoint(third))

        async def exchange_both():
            self.game_client.sendto(b"first-to-host", self.client.address)
            second_socket.sendto(b"second-to-host", second_client.address)
            self.assertEqual(dict([await self.host_inbox.next(), await self.host_inbox.next()]), {
                b"first-to-host": self.host.guest_endpoint(first),
                b"second-to-host": self.host.guest_endpoint(second),
            })
            self.game_host.sendto(b"host-to-first", self.host.guest_endpoint(first))
            self.game_host.sendto(b"host-to-second", self.host.guest_endpoint(second))
            self.assertEqual(await self.client_inbox.next(), (b"host-to-first", self.client.address))
            self.assertEqual(await second_inbox.next(), (b"host-to-second", second_client.address))

        await exchange_both()
        self.assertNotEqual(self.host.guest_endpoint(first), self.host.guest_endpoint(second))
        self.assertEqual(await asyncio.gather(self.client.request({"guest_id": second}),
                                              second_client.request({"guest_id": first})), [
            {"authenticated_guest": first, "claimed_guest": second},
            {"authenticated_guest": second, "claimed_guest": first},
        ])

        previous_routes = {guest: self.host.guest_endpoint(guest) for guest in (first, second)}
        create_route = self.host._create_game_route

        async def fail_second(guest):
            if guest == second:
                raise OSError("fixture could not allocate a second relay")
            return await create_route(guest)

        with patch.object(self.host, "_create_game_route", new=fail_second), self.assertLogs("tools.silverfish.link"):
            await self.host.refresh_game_routes()
        self.assertEqual(await asyncio.wait_for(self.disconnected.get(), 3), second)
        self.assertTrue(self.host.connected(first))
        self.assertNotIn(self.host.guest_endpoint(first), previous_routes.values())
        self.assertFalse(self.host.connected(second))
        self.assertIsNone(self.host.guest_endpoint(second))
        self.assertEqual(await self.client.request({"guest_id": second}), {
            "authenticated_guest": first, "claimed_guest": second,
        })
        await second_client.disconnect()
        self.assertTrue((await self.connect_guest(second_request, client=second_client))["accepted"])
        refreshed_routes = {guest: self.host.guest_endpoint(guest) for guest in (first, second)}
        await exchange_both()
        await self.client.disconnect()
        self.assertEqual(await asyncio.wait_for(self.disconnected.get(), 3), first)
        self.assertTrue(self.host.connected(second))
        self.assertTrue((await self.connect_guest())["accepted"])
        self.assertEqual(self.host.guest_endpoint(first), refreshed_routes[first])
        await exchange_both()

        await self.client.disconnect()
        self.assertEqual(await asyncio.wait_for(self.disconnected.get(), 3), first)
        self.assertTrue(await self.host.release_guest(first))
        self.assertTrue((await self.connect_guest(third_request, client=third_client))["accepted"])
        self.assertTrue(self.host.connected(second))
        self.assertTrue(self.host.connected(third))
        self.assertEqual(self.host.guest_endpoint(second), refreshed_routes[second])
        self.assertTrue(self.disconnected.empty())

    async def test_catalog_capacity_is_separate_from_default_game_capacity(self):
        second_request, third_request = self.guest_request("second"), self.guest_request("third")
        await self.host_for_guests(self.request, second_request, third_request, max_game_guests=1)
        second_client, third_client = await start_client(), await start_client()
        self.addAsyncCleanup(second_client.close)
        self.addAsyncCleanup(third_client.close)
        self.assertTrue((await self.connect_guest())["accepted"])
        self.assertEqual(await self.connect_guest(second_request, client=second_client), {
            "accepted": False, "reason": "guest_already_connected",
        })

        with patch("tools.silverfish.link._MAX_CATALOG_LINKS", 1):
            self.assertEqual(await self.connect_guest(dict(second_request, catalog=True), client=second_client), {
                "accepted": True, "game_access": False, "catalog_version": 1,
            })
            self.assertEqual(await self.connect_guest(dict(third_request, catalog=True), client=third_client), {
                "accepted": False, "reason": "catalog_capacity",
            })
        self.assertIsNone(self.host.guest_endpoint(second_request["guest_id"]))
        self.assertIsNone(self.host.guest_endpoint(third_request["guest_id"]))
        await self.exchange(1200)
        self.assertTrue(self.disconnected.empty())

    async def test_shared_listener_still_admits_guests_after_a_game_socket_disappears(self):
        new_request = self.guest_request("new-guest")
        await self.host_for_guests(self.request, new_request)
        self.assertTrue((await self.connect_guest())["accepted"])
        await self.exchange(128)
        vanished = self.request["guest_id"]
        old_route = self.host.guest_endpoint(vanished)
        # Simulate a process exit without sending a QUIC close to the shared server.
        self.client._protocol._transport.abort()
        for _ in range(3):
            self.game_host.sendto(b"game update for the lost guest", old_route)
            await asyncio.sleep(.03)

        self.assertTrue(self.host.connected(vanished))
        self.assertEqual(await link.direct_request(*self.host.address, {"direct": "discover"}, certificate=None),
                         {"accepted": False, "reason": "direct_join_disabled"})
        newcomer = await start_client()
        self.addAsyncCleanup(newcomer.close)
        self.assertTrue((await self.connect_guest(new_request, client=newcomer))["accepted"])
        self.assertEqual(await newcomer.request({"guest_id": "claimed"}),
                         {"authenticated_guest": new_request["guest_id"], "claimed_guest": "claimed"})

    async def test_wrong_certificate_blocks_admission(self):
        with self.assertRaisesRegex(LinkError, "handshake failed"):
            await self.connect_guest(identity=make_server_identity())
        self.assertFalse(self.client.connected)
        self.assertIsNone(self.host.guest_endpoint(self.request["guest_id"]))

    async def test_application_requests_use_admitted_identity_and_preserve_datagrams(self):
        guest_id = self.request["guest_id"]
        actions = []

        async def on_request(admitted_id, payload):
            actions.append((admitted_id, payload))
            return {"ok": True, "body": payload["body"]}

        self.application_handler = on_request
        with self.assertRaisesRegex(LinkError, "not admitted"):
            await self.client.request({"body": "pre-admission"})
        self.assertEqual(actions, [])
        self.assertTrue((await self.connect_guest())["accepted"])

        payload = {"guest_id": "misreported", "body": "x" * 30_000}
        response, _ = await asyncio.gather(self.client.request(payload), self.exchange(1200))
        self.assertEqual(response, {"ok": True, "body": payload["body"]})
        self.assertEqual(actions, [(guest_id, payload)])

        await self.client.disconnect()
        self.assertEqual(await asyncio.wait_for(self.disconnected.get(), 3), guest_id)
        self.assertTrue((await self.connect_guest())["accepted"])
        self.assertEqual(await self.client.request({"body": "rejoined"}), {
            "ok": True, "body": "rejoined",
        })

    async def test_a_busy_host_refuses_only_the_new_request_on_another_guest_link(self):
        other_request = self.guest_request("other")
        await self.host_for_guests(self.request, other_request)
        other = await start_client()
        self.addAsyncCleanup(other.close)
        self.assertTrue((await self.connect_guest())["accepted"])
        self.assertTrue((await self.connect_guest(other_request, client=other))["accepted"])
        other_protocol = other._protocol
        entered, finish = asyncio.Event(), asyncio.Event()
        handled = []

        async def handler(guest_id, payload):
            handled.append((guest_id, payload))
            if guest_id == self.request["guest_id"]:
                entered.set()
                await finish.wait()
            return {"ok": True}

        self.enterContext(patch.object(self.host, "_request_callback", handler))
        original = asyncio.create_task(self.client.request({"action": "open-trader"}))
        try:
            await asyncio.wait_for(entered.wait(), 2)
            with patch.object(link, "_MAX_HOST_TASKS", 1):
                busy = await other.request({"action": "open-door"}, timeout=2)
                self.assertEqual(busy, {"ok": False, "error": "native_actions_busy"})
            self.assertIs(other._protocol, other_protocol)
            self.assertTrue(other.connected)
            self.assertEqual(handled, [(self.request["guest_id"], {"action": "open-trader"})])
        finally:
            finish.set()
            self.assertEqual(await original, {"ok": True})
        self.assertEqual(await other.request({"action": "open-door"}), {"ok": True})
        self.assertEqual(handled[1:], [(other_request["guest_id"], {"action": "open-door"})])
        self.assertTrue(self.disconnected.empty())

    async def test_an_incomplete_action_expires_without_disconnecting_the_guest(self):
        self.assertTrue((await self.connect_guest())["accepted"])
        guest = self.client._protocol
        host = self.host._protocols[self.request["guest_id"]]
        stream_id = guest._quic.get_next_available_stream_id()
        self.application_handler = AsyncMock(return_value={"ok": True})

        with patch.object(link, "_ACTION_TIMEOUT", .15):
            guest._quic.send_stream_data(stream_id, b'{"action":"open-door"')
            guest.transmit()
            async with asyncio.timeout(2):
                while stream_id not in host._actions:
                    await asyncio.sleep(.01)
                while stream_id in host._actions:
                    await asyncio.sleep(.01)

        self.application_handler.assert_not_awaited()
        self.assertIs(self.client._protocol, guest)
        self.assertTrue(self.client.connected)
        self.assertIs(self.host._protocols[self.request["guest_id"]], host)
        self.assertEqual(await self.client.request({"action": "open-door"}), {"ok": True})
        self.application_handler.assert_awaited_once_with(self.request["guest_id"], {"action": "open-door"})
        await self.exchange(64)

    async def test_small_interaction_prioritizes_both_directions_and_drains_queued_game_packets(self):
        self.assertTrue((await self.connect_guest())["accepted"])
        await self.exchange(64)
        guest_protocol = self.client._protocol
        host_protocol = self.host._protocols[self.request["guest_id"]]
        guest_packets = [secrets.token_bytes(link._FRAGMENT_SIZE) for _ in range(4)]
        host_packets = [secrets.token_bytes(link._FRAGMENT_SIZE) for _ in range(4)]

        def queue_without_sending(protocol, packets):
            with patch.object(protocol, "transmit"):
                for packet in packets:
                    protocol.forward_game_packet(packet)

        async def open_door(_, payload):
            self.assertEqual(payload, {"action": "open-door"})
            queue_without_sending(host_protocol, host_packets)
            return {"ok": True, "opened": True}

        self.application_handler = open_door
        queue_without_sending(guest_protocol, guest_packets)

        def immediate_send(protocol):
            send = protocol._send_action_stream

            def assert_immediate(*args, **kwargs):
                sent = protocol._stats.quic_datagrams_sent
                send(*args, **kwargs)
                self.assertGreater(protocol._stats.quic_datagrams_sent, sent)

            return assert_immediate

        with (patch.object(guest_protocol, "_send_action_stream", side_effect=immediate_send(guest_protocol)),
              patch.object(host_protocol, "_send_action_stream", side_effect=immediate_send(host_protocol))):
            self.assertEqual(await self.client.request({"action": "open-door"}), {"ok": True, "opened": True})
        self.assertGreater(self.client.statistics()["interaction_priority_passes"], 0)
        self.assertGreater(self.host.statistics()["interaction_priority_passes"], 0)
        self.assertCountEqual([(await self.host_inbox.next())[0] for _ in guest_packets], guest_packets)
        self.assertCountEqual([(await self.client_inbox.next())[0] for _ in host_packets], host_packets)
        for protocol in (guest_protocol, host_protocol):
            self.assertFalse(protocol._quic._datagrams_pending)
            self.assertFalse(protocol._game_enqueued)
            self.assertEqual(protocol._stats.relay_queue_expired_frames, 0)
            self.assertEqual(protocol._stats.relay_queue_evicted_frames, 0)

    async def test_small_interaction_leaves_congestion_budget_for_queued_game_packet(self):
        self.assertTrue((await self.connect_guest())["accepted"])
        await self.exchange(64)
        protocol = self.host._protocols[self.request["guest_id"]]
        quic = protocol._quic
        game_packet = secrets.token_bytes(link._FRAGMENT_SIZE)
        reply = link._encode_action({"ok": True, "opened": True})
        snapshot = bytes(link._STREAM_RESERVATION_BYTES * 2)
        pending = quic._datagrams_pending
        now = protocol._loop.time()
        # Leave enough room for the small reply and one encrypted game packet.
        budget = len(game_packet) + link._FRAGMENT_HEADER.size + len(reply) + 110

        with (patch.object(protocol._loop, "time", return_value=now),
              patch.object(quic._loss._pacer, "next_send_time", return_value=None),
              patch.object(quic, "_write_ack_frame"),
              patch.object(quic, "_write_connection_limits"),
              patch.object(protocol._transport, "sendto"),
              patch.object(protocol, "_transmit_soon") as reschedule,
              patch.object(quic._loss._cc, "congestion_window", quic._loss.bytes_in_flight + budget)):
            with patch.object(protocol, "transmit"):
                snapshot_id = quic.get_next_available_stream_id()
                protocol._send_action_stream(snapshot_id, snapshot, snapshot=True)
                reply_id = quic.get_next_available_stream_id()
                protocol._send_action_stream(reply_id, reply)
                protocol.forward_game_packet(game_packet)
            snapshot_sender = quic._streams[snapshot_id].sender
            reply_sender = quic._streams[reply_id].sender
            reschedule.reset_mock()

            protocol.transmit()
            self.assertEqual(reply_sender.highest_offset, len(reply))
            self.assertEqual(snapshot_sender.highest_offset, 0)
            self.assertEqual(len(pending), 1)
            reschedule.assert_called_once_with()

            # The deferred pass sends the game packet without any new ACK or
            # change to the congestion allowance.
            protocol.transmit()
            self.assertFalse(pending)
            self.assertFalse(protocol._game_enqueued)

        with patch.object(quic._loss._pacer, "next_send_time", return_value=None):
            protocol.transmit()
        self.assertGreater(snapshot_sender.highest_offset, 0)

    async def test_small_snapshot_responses_leave_queued_game_packets_eligible(self):
        self.assertTrue((await self.connect_guest())["accepted"])
        await self.exchange(64)
        host_protocol = self.host._protocols[self.request["guest_id"]]
        packets = [b"Unreal movement " + bytes([index]) for index in range(4)]

        small_delta = {"ok": True, "gameplay_delta": {"changed": {}, "removed": [], "fields": {
            "native_world_view": {"changed": {"weather_source": "nearby weather scene " * 18}, "removed": []}
        }}}
        self.assertLess(len(link._encode_action(small_delta)), link._COMPRESS_SNAPSHOT_MINIMUM)
        for result, compressed in (
            ({"ok": True, "gameplay": {"world": "short"}}, False),
            (small_delta, True),
            ({"ok": True, "gameplay": {"world": "repeated world snapshot state " * 150}}, True),
        ):
            with self.subTest(compressed=compressed):
                wire = link._encode_response(result, snapshot=True)
                self.assertLessEqual(len(wire), link._FRAGMENT_SIZE)
                self.assertEqual(wire.startswith(link._COMPRESSED_SNAPSHOT), compressed)

                async def reply(_, request):
                    self.assertEqual(request, {"action": "snapshot"})
                    for packet in packets:
                        host_protocol.forward_game_packet(packet)
                    return result

                self.application_handler = reply
                before = self.host.statistics()["interaction_priority_passes"]
                snapshot_passes = self.host.statistics()["snapshot_priority_passes"]
                self.assertEqual(await self.client.request({"action": "snapshot"}), result)
                self.assertCountEqual([(await self.client_inbox.next())[0] for _ in packets], packets)
                self.assertEqual(self.host.statistics()["interaction_priority_passes"], before)
                self.assertEqual(self.host.statistics()["snapshot_priority_passes"], snapshot_passes)
                self.assertFalse(host_protocol._quic._datagrams_pending)

    async def test_overdue_snapshots_get_a_bounded_turn_ahead_of_game_packets(self):
        self.assertTrue((await self.connect_guest())["accepted"])
        await self.exchange(64)
        await asyncio.sleep(.05)
        guest = self.client._protocol
        host = self.host._protocols[self.request["guest_id"]]
        random = Random(7)
        game_packet = random.randbytes(link._FRAGMENT_SIZE)
        game_only_budget = len(game_packet) + len(link._COMPACT_GAME_HEADER) + 32
        request = link._encode_action({"action": "snapshot", "zone_epoch": "9" * 32})
        reply = random.randbytes(2 * link._STREAM_RESERVATION_BYTES)

        for protocol, payload, budget in ((guest, request, 1200), (host, reply, 12_000)):
            with self.subTest(payload_size=len(payload)):
                quic = protocol._quic
                stream_id = quic.get_next_available_stream_id()
                pending = quic._datagrams_pending
                now = protocol._loop.time()

                def send_with_budget(byte_count):
                    with patch.object(quic._loss._cc, "congestion_window", quic._loss.bytes_in_flight + byte_count):
                        protocol.transmit()

                # This allowance fits the encrypted game packet with two bytes to spare.
                # Keep background ACKs and flow-limit advertisements out of the fixture.
                with (patch.object(protocol._loop, "time", return_value=now) as clock,
                      patch.object(quic._loss._pacer, "next_send_time", return_value=None),
                      patch.object(quic, "_write_ack_frame"),
                      patch.object(quic, "_write_connection_limits"),
                      patch.object(protocol._transport, "sendto"),
                      patch.object(protocol, "_transmit_soon") as reschedule):
                    protocol.forward_game_packet(game_packet)
                    with patch.object(quic._loss._cc, "congestion_window", quic._loss.bytes_in_flight + game_only_budget):
                        protocol._send_action_stream(stream_id, payload, snapshot=True)
                    stream = quic._streams[stream_id]
                    remote_limit = stream.max_stream_data_remote
                    self.assertEqual(stream.sender.highest_offset, 0)
                    self.assertFalse(pending)
                    self.assertEqual(protocol._stats.snapshot_priority_passes, 0)

                    clock.return_value += link.STATE_INTERVAL
                    protocol.forward_game_packet(game_packet)
                    with patch.object(quic, "_remote_max_data", quic._remote_max_data_used):
                        send_with_budget(game_only_budget)
                    self.assertEqual(stream.sender.highest_offset, 0)
                    self.assertFalse(pending)
                    self.assertEqual(protocol._stats.snapshot_priority_passes, 0)

                    protocol.forward_game_packet(game_packet)
                    actual_transmit = link.QuicConnectionProtocol.transmit

                    def control_only_reservation(sender):
                        if quic._datagrams_pending:
                            actual_transmit(sender)

                    with patch.object(link.QuicConnectionProtocol, "transmit", autospec=True,
                                      side_effect=control_only_reservation) as transmit:
                        send_with_budget(game_only_budget)
                    self.assertEqual(transmit.call_count, 2)
                    self.assertEqual(stream.sender.highest_offset, 0)
                    self.assertFalse(pending)
                    self.assertEqual(protocol._stats.snapshot_priority_passes, 0)

                    protocol.forward_game_packet(game_packet)
                    reschedule.reset_mock()
                    send_with_budget(budget)
                    self.assertEqual(stream.sender.highest_offset, min(len(payload), link._STREAM_RESERVATION_BYTES))
                    self.assertEqual(stream.max_stream_data_remote, remote_limit)
                    self.assertEqual(len(pending), 1)
                    self.assertEqual(protocol._stats.snapshot_priority_passes, 1)
                    reschedule.assert_called_once_with()

                    send_with_budget(1200)
                    self.assertFalse(pending)
                    self.assertFalse(protocol._game_enqueued)
                    self.assertEqual(protocol._stats.snapshot_priority_passes, 1)

    async def test_large_interaction_makes_progress_before_game_queue_and_shares_snapshot_budget(self):
        self.assertTrue((await self.connect_guest())["accepted"])
        protocol = self.host._protocols[self.request["guest_id"]]
        quic = protocol._quic
        game_packet = secrets.token_bytes(link._FRAGMENT_SIZE)
        reply = link._encode_action({"ok": True, "result": {"inventory_row": "x" * 1300}})
        snapshot = bytes(link._STREAM_RESERVATION_BYTES * 2)
        self.assertGreater(len(reply), link._FRAGMENT_SIZE)
        pending = quic._datagrams_pending
        now = protocol._loop.time()

        def send_with_budget(byte_count):
            with patch.object(quic._loss._cc, "congestion_window", quic._loss.bytes_in_flight + byte_count):
                protocol.transmit()

        with (patch.object(protocol._loop, "time", return_value=now) as clock,
              patch.object(quic._loss._pacer, "next_send_time", return_value=None),
              patch.object(quic, "_write_ack_frame"),
              patch.object(quic, "_write_connection_limits"),
              patch.object(protocol._transport, "sendto"),
              patch.object(protocol, "_transmit_soon")):
            snapshot_id = quic.get_next_available_stream_id()
            action_budget = len(game_packet) + len(link._COMPACT_GAME_HEADER) + 33
            with patch.object(protocol, "transmit"):
                protocol._send_action_stream(snapshot_id, snapshot, snapshot=True)
                action_id = quic.get_next_available_stream_id()
                protocol._send_action_stream(action_id, reply)
            protocol.forward_game_packet(game_packet)
            initial = list(pending)
            action = quic._streams[action_id].sender
            snapshot_sender = quic._streams[snapshot_id].sender

            send_with_budget(action_budget)
            self.assertGreater(action.highest_offset, 0)
            self.assertEqual(snapshot_sender.highest_offset, 0)
            self.assertEqual(list(pending), initial)
            self.assertEqual(protocol._stats.large_interaction_priority_passes, 1)

            # The same wall-clock interval keeps game datagrams eligible even
            # with a pending tail on the reliable reply.
            send_with_budget(action_budget)
            self.assertFalse(pending)
            self.assertEqual(protocol._stats.large_interaction_priority_passes, 1)
            held_offset = action.highest_offset

            # The next slot goes to the older eligible snapshot and remains bounded.
            clock.return_value += link.STATE_INTERVAL + .001
            protocol.forward_game_packet(game_packet)
            send_with_budget(12_000)
            self.assertEqual(snapshot_sender.highest_offset, link._STREAM_RESERVATION_BYTES)
            self.assertEqual(action.highest_offset, held_offset)
            self.assertEqual(protocol._stats.snapshot_priority_passes, 1)
            self.assertEqual(len(pending), 1)

            send_with_budget(action_budget)
            self.assertFalse(pending)
            self.assertFalse(protocol._game_enqueued)

    async def test_flow_blocked_interaction_leaves_relay_datagrams_eligible(self):
        self.assertTrue((await self.connect_guest())["accepted"])
        protocol = self.client._protocol
        quic = protocol._quic
        stream_id = quic.get_next_available_stream_id()
        with patch.object(protocol, "transmit"):
            protocol.forward_game_packet(b"pending game packet")
            protocol._send_action_stream(stream_id, b"pending interaction")

        pending = quic._datagrams_pending
        self.assertEqual(protocol._ready_streams(protocol._interaction_streams, protocol._loop.time()), {stream_id})
        with patch.object(quic, "_remote_max_data", quic._remote_max_data_used), \
                patch.object(link.QuicConnectionProtocol, "transmit", side_effect=pending.popleft):
            protocol.transmit()
        self.assertFalse(pending)
        self.assertFalse(protocol._game_enqueued)
        self.assertEqual(protocol._stats.interaction_priority_passes, 0)

    def test_snapshot_dictionary_saves_bytes_on_a_short_world_delta(self):
        area = "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P"
        door = f"Door_Wood_04_BP_C {area}.CrossRoads_P:PersistentLevel.Door_Wood_04_BP_C_1719"
        result = {
            "ok": True, "zone_epoch": "f1" * 16, "zone": area, "viewer_role": "guest", "travel_in_progress": False,
            "gameplay_base": "a1" * 16, "gameplay_revision": "b2" * 16,
            "gameplay_delta": {"changed": {}, "removed": [], "rows": {
                "native_stock_doors": {"changed": {door: {"locked": False, "observed_at": 61, "angles": [0, 40, 0]}},
                                       "removed": []},
            }},
        }
        plain = b'{"result":' + link._encode_action(result) + b"}"
        previous_size = len(link._COMPRESSED_SNAPSHOT) + len(zlib.compress(plain, level=1))
        wire = link._encode_response(result, snapshot=True)
        self.assertLess(len(wire), previous_size)
        self.assertEqual(link._decode_response(wire)["result"], result)
        with self.assertRaises(LinkError):
            link._decode_response(wire + b"trailing")

    async def test_large_gameplay_receipt_uses_existing_compression_and_prioritizes_small_wire_reply(self):
        self.assertTrue((await self.connect_guest())["accepted"])
        await self.exchange(64)
        host_protocol = self.host._protocols[self.request["guest_id"]]
        stock_receipt = {"ok": True, "items": [
            {"guid": f"{index:032x}", "class_path": "/Game/Classes/Items/ItemBandage", "quantity": index + 1}
            for index in range(24)
        ]}

        async def receipt(_, __):
            for index in range(4):
                host_protocol.forward_game_packet(b"pending world packet " + bytes((index,)))
            return stock_receipt

        self.application_handler = receipt
        plain = link._encode_response(stock_receipt, snapshot=False)
        self.assertGreater(len(plain), link._FRAGMENT_SIZE)
        self.assertEqual(await self.client.request({"action": "transfer"}), stock_receipt)
        stats = self.host.statistics()
        self.assertEqual(stats["interaction_replies_compressed"], 1)
        self.assertGreater(stats["interaction_reply_bytes_saved"], len(plain) - link._FRAGMENT_SIZE)
        self.assertEqual(stats["large_interaction_streams_queued"], 0)
        self.assertGreater(stats["interaction_priority_passes"], 0)
        self.assertCountEqual([(await self.client_inbox.next())[0] for _ in range(4)],
                              [b"pending world packet " + bytes((index,)) for index in range(4)])

    def test_compressed_gameplay_receipt_preserves_size_limit_and_skips_small_replies(self):
        tiny = {"ok": True}
        self.assertEqual(link._encode_response(tiny, snapshot=False, compress_interaction=True),
                         link._encode_response(tiny, snapshot=False))
        too_large = {"ok": True, "payload": "x" * link._MAX_ACTION_FRAME}
        with self.assertRaises(LinkError):
            link._encode_response(too_large, snapshot=False, compress_interaction=True)
        wire = link._encode_response(too_large, snapshot=True)
        self.assertEqual(link._decode_response(wire, snapshot=True)["result"], too_large)
        with self.assertRaises(LinkError):
            link._decode_response(wire, snapshot=False)

    async def test_large_gameplay_request_uses_compression_and_leaves_unreal_packets_eligible(self):
        self.assertTrue((await self.connect_guest())["accepted"])
        await self.exchange(64)
        protocol = self.client._protocol
        self.assertTrue(protocol.compressed_requests)
        self.assertTrue(self.host._protocols[self.request["guest_id"]].compressed_requests)
        payload = {"action": "transfer", "target": "stock-item:" + Random(17).randbytes(640).hex()}
        seen = []

        async def received(_, request):
            seen.append(request)
            return {"ok": True}

        self.application_handler = received
        for index in range(4):
            protocol.forward_game_packet(b"queued guest game packet " + bytes((index,)))
        self.assertEqual(await self.client.request(payload), {"ok": True})
        self.assertEqual(seen, [payload])
        stats = self.client.statistics()
        self.assertEqual(stats["interaction_requests_compressed"], 1)
        self.assertGreater(stats["interaction_request_bytes_saved"], len(link._encode_action(payload)) - link._FRAGMENT_SIZE)
        self.assertEqual(stats["large_interaction_streams_queued"], 0)
        self.assertGreater(stats["interaction_priority_passes"], 0)
        self.assertCountEqual([(await self.host_inbox.next())[0] for _ in range(4)],
                              [b"queued guest game packet " + bytes((index,)) for index in range(4)])

    async def test_legacy_alpn_keeps_gameplay_requests_plain(self):
        configure = link._configuration

        def legacy_client(*, is_client):
            configuration = configure(is_client=is_client)
            if is_client:
                configuration.alpn_protocols = [link._ALPN]
            return configuration

        with patch.object(link, "_configuration", legacy_client):
            self.assertTrue((await self.connect_guest())["accepted"])
        self.assertFalse(self.client._protocol.compressed_requests)
        self.assertFalse(self.host._protocols[self.request["guest_id"]].compressed_requests)
        self.application_handler = AsyncMock(side_effect=lambda _, data: {"target": data["target"]})
        target = "AD12" * 500
        self.assertEqual((await self.client.request({"action": "transfer", "target": target}))["target"], target)
        self.assertEqual(self.client.statistics()["interaction_requests_compressed"], 0)
        await self.exchange(48)
        self.assertEqual(self.client.statistics()["game_compact_packets_received"], 0)

    async def test_previous_alpn_preserves_fragment_headers_and_request_compression(self):
        configure = link._configuration

        def previous_client(*, is_client):
            configuration = configure(is_client=is_client)
            if is_client:
                configuration.alpn_protocols = [link._COMPRESSED_REQUEST_ALPN]
            return configuration

        with link.measure_quic_packet_mix() as packet_mix, patch.object(link, "_configuration", previous_client):
            await self.host_for_guests(self.request)
            self.assertTrue((await self.connect_guest())["accepted"])
            self.assertTrue(self.client._protocol.compressed_requests)
            self.assertFalse(self.client._protocol.compact_game)
            await self.exchange(48)
            counts = packet_mix()
            self.assertEqual(counts["sent_unreal_fragment_frame_bytes"], 112)
            self.assertEqual(counts["received_unreal_fragment_frame_bytes"], 112)
            self.assertNotIn("sent_unreal_compact_frames", counts)

    def test_compressed_gameplay_requests_preserve_plain_limits_and_allow_one_frame(self):
        stats = link._TransportStatistics()
        payload = {"action": "transfer", "target": "AE69" * 500}
        plain = link._encode_action(payload)
        wire = link._encode_request(payload, compress=True, stats=stats)
        self.assertEqual(link._decode_request(wire, compressed_requests=True), payload)
        self.assertEqual(link._decode_request(plain, compressed_requests=False), payload)
        self.assertEqual(link._encode_request({"action": "ping"}, compress=True, stats=stats), b'{"action":"ping"}')
        oversize = {"target": "A" * link._MAX_ACTION_BODY}
        with self.assertRaises(LinkError):
            link._encode_request(oversize, compress=True, stats=stats)
        for malformed in (wire + b"trailing", wire[:-1],
                          link._compress_frame(b'{"target":"' + b"0" * link._MAX_ACTION_BODY + b'"}'),
                          link._compress_frame(b'{"target":"A","target":"B"}')):
            with self.subTest(prefix=malformed[:16]), self.assertRaises(LinkError):
                link._decode_request(malformed, compressed_requests=True)
        with self.assertRaises(LinkError):
            link._decode_request(wire, compressed_requests=False)
        self.assertEqual(stats.interaction_requests_compressed, 1)

    async def test_large_world_snapshot_is_compressed_and_game_datagrams_stay_independent(self):
        world = {"ok": True, "gameplay": {"loot_sources": [
            f"/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P:PersistentLevel.LootCrate_Small_BP_C_{index}"
            for index in range(700)
        ]}}

        async def snapshot(_, request):
            self.assertEqual(request, {"action": "snapshot"})
            return world

        self.application_handler = snapshot
        self.assertGreater(len(link._encode_action(world, limit=100_000)), link._MAX_ACTION_BODY)
        self.assertLess(len(link._encode_response(world, snapshot=True)), 4_096)
        self.assertTrue((await self.connect_guest())["accepted"])
        response, _ = await asyncio.gather(self.client.request({"action": "snapshot"}), self.exchange(1200))
        self.assertEqual(response, world)
        host_stats = self.host.statistics()
        client_stats = self.client.statistics()
        self.assertEqual(client_stats["snapshot_requests_issued"], 1)
        self.assertEqual(host_stats["snapshot_requests_received"], 1)
        self.assertEqual(host_stats["snapshot_replies_queued"], 1)
        self.assertEqual(host_stats["snapshot_responses_encoded"], 1)
        self.assertEqual(host_stats["snapshot_responses_compressed"], 1)
        self.assertGreater(host_stats["snapshot_plaintext_bytes"], link._MAX_ACTION_BODY)
        self.assertLess(host_stats["snapshot_encoded_bytes"], 4_096)
        self.assertEqual(client_stats["snapshot_responses_decoded"], 1)
        self.assertEqual(client_stats["snapshot_received_bytes"], host_stats["snapshot_encoded_bytes"])
        self.assertGreater(host_stats["snapshot_encode_total_ns"], 0)
        self.assertGreater(client_stats["snapshot_decode_total_ns"], 0)

    async def test_large_mounted_world_baseline_uses_the_guest_window_and_keeps_other_actions_working(self):
        older_request = self.guest_request("older")
        await self.host_for_guests(self.request, older_request)
        self.assertTrue((await self.connect_guest())["accepted"])
        older = await start_client()
        self.addAsyncCleanup(older.close)
        configuration = link._configuration

        def legacy_window(is_client):
            options = configuration(is_client)
            if is_client:
                options.max_stream_data = link._MAX_ACTION_FRAME
                options.max_data = link._MAX_ADMISSION + link._MAX_ACTION_FRAME * link._MAX_ACTIONS
            return options

        with patch.object(link, "_configuration", legacy_window):
            self.assertTrue((await self.connect_guest(older_request, client=older))["accepted"])

        rng = Random(80)

        def slug(length):
            return "".join(rng.choices(ascii_letters + digits, k=length))

        items = {}
        for index in range(96):
            asset = "Item_" + slug(31)
            actor = "/Game/Maps/Depot_P.Depot_P:PersistentLevel.Placed_" + slug(113) + f"_C_{index}"
            items[actor] = {"quest": "Quest_" + slug(88), "class_path": f"/Mounted/{slug(78)}/{slug(80)}/{asset}.{asset}_C",
                            "transform": {"position": [rng.uniform(-25000, 25000) for _ in range(3)],
                                          "rotation": [0, index * 11 % 360, 0], "scale": [1, 1, 1]}}
        world = {"ok": True, "gameplay": {"native_authored_quest_placements": {"items": items}}}
        size = len(link._encode_response(world, snapshot=True))
        self.assertGreater(size, link._MAX_ACTION_FRAME)
        self.assertLess(size, link._MAX_SNAPSHOT_FRAME)

        self.host._request_callback = lambda guest, payload: (
            world if payload["action"] == "snapshot" else {"ok": True, "guest": guest})
        replies = await asyncio.gather(
            self.client.request({"action": "snapshot"}),
            older.request({"action": "snapshot"}),
            self.client.request({"action": "interact"}),
            older.request({"action": "interact"}),
            self.exchange(1200),
            return_exceptions=True,
        )
        self.assertEqual(replies[0], world)
        self.assertIsInstance(replies[1], LinkError)
        self.assertEqual(replies[2:5], [{"ok": True, "guest": self.request["guest_id"]},
                                        {"ok": True, "guest": older_request["guest_id"]}, None])
        self.assertEqual(self.client.statistics()["snapshot_received_bytes"], size)
        self.assertEqual(self.host.statistics()["snapshot_responses_oversized"], 1)
        self.assertTrue(self.client.connected and older.connected)

    async def test_repeated_empty_fin_does_not_redispatch_a_completed_stream(self):
        self.application_handler = AsyncMock(return_value={"ok": True})
        self.assertTrue((await self.connect_guest())["accepted"])
        server = self.host._protocols[self.request["guest_id"]]
        client = self.client._protocol
        stream = client._quic.get_next_available_stream_id()
        self.assertEqual(await self.client.request({"action": "snapshot"}), {"ok": True})
        self.assertNotIn(stream, server._actions)

        repeat = StreamDataReceived(data=b"", end_stream=True, stream_id=stream)
        with patch.object(self.host, "_spawn", wraps=self.host._spawn) as spawn:
            server.quic_event_received(repeat)
            spawn.assert_not_called()
        self.application_handler.assert_awaited_once_with(self.request["guest_id"], {"action": "snapshot"})

    async def test_cancelled_and_timed_out_snapshots_stop_their_response_streams(self):
        snapshots = asyncio.Queue()
        world = {"gameplay": {"rows": [f"actor-{index}" for index in range(3500)]}}

        async def reply(_, payload):
            if payload == {"action": "snapshot"}:
                release = asyncio.Event()
                snapshots.put_nowait(release)
                await release.wait()
                return world
            return {"ok": True}

        self.application_handler = reply
        self.assertTrue((await self.connect_guest())["accepted"])
        server = self.host._protocols[self.request["guest_id"]]
        client = self.client._protocol
        for cancel in (True, False):
            with self.subTest(cancel=cancel), self.assertNoLogs("tools.silverfish.link", level="WARNING"):
                stream = client._quic.get_next_available_stream_id()
                request = asyncio.create_task(self.client.request({"action": "snapshot"}, timeout=.25))
                release = await asyncio.wait_for(snapshots.get(), 1)
                try:
                    if cancel:
                        request.cancel()
                        with self.assertRaises(asyncio.CancelledError):
                            await request
                    else:
                        with self.assertRaisesRegex(LinkError, "application request timed out"):
                            await request
                    async with asyncio.timeout(1):
                        while not server._actions[stream].abandoned:
                            await asyncio.sleep(.01)
                finally:
                    release.set()
                async with asyncio.timeout(1):
                    while stream in server._actions:
                        await asyncio.sleep(.01)
                self.assertEqual(self.host.statistics()["snapshot_responses_encoded"], 0)
                self.assertEqual(await self.client.request({"action": "interact"}), {"ok": True})
                await self.exchange(1200)

        # Another receive callback can flush an unsent request after its reply
        # is cancelled and before the request coroutine resumes.
        self.assertEqual(self.client.statistics()["snapshot_requests_issued"], 2)
        self.assertEqual(self.client.statistics()["snapshot_client_timeouts"], 1)
        self.assertEqual(self.host.statistics()["snapshot_requests_received"], 2)
        self.assertEqual(self.host.statistics()["snapshot_replies_queued"], 0)
        stream_id = client._quic.get_next_available_stream_id()
        with patch.object(client._quic, "datagrams_to_send", return_value=[]):
            request = asyncio.create_task(self.client.request({"action": "snapshot"}, timeout=1))
            await asyncio.sleep(0)
            stream = client._quic._streams[stream_id]
            self.assertEqual(stream.sender.highest_offset, 0)
            request.cancel()
            self.assertTrue(client._actions[stream_id].response.cancelled())
        client.transmit()
        self.assertEqual(stream.sender._reset_error_code, link._SNAPSHOT_CANCELLED)
        self.assertEqual(stream.sender.highest_offset, 0)
        with self.assertRaises(asyncio.CancelledError):
            await request
        self.assertEqual(await self.client.request({"action": "interact"}), {"ok": True})
        self.assertEqual(self.host.statistics()["snapshot_responses_encoded"], 0)
        self.assertTrue(snapshots.empty())

    async def test_pending_action_connection_guard_expires_on_same_character_rejoin(self):
        received, finished = asyncio.Queue(), asyncio.Queue()
        release = asyncio.Event()

        async def handler(guest_id, request):
            current = link.host_action_current.get()
            if request["action"] == "hold":
                received.put_nowait((guest_id, current))
                await release.wait()
                finished.put_nowait(current())
            return {"ok": True, "current": current()}

        self.application_handler = handler
        self.assertTrue((await self.connect_guest())["accepted"])
        request = asyncio.create_task(self.client.request({"action": "hold"}))
        async def collect():
            await asyncio.gather(request, return_exceptions=True)

        self.addAsyncCleanup(collect)
        try:
            guest, current = await asyncio.wait_for(received.get(), 3)
            self.assertEqual(guest, self.request["guest_id"])
            self.assertTrue(current())
            await self.client.disconnect()
            await asyncio.wait_for(self.disconnected.get(), 3)
            self.assertTrue((await self.connect_guest())["accepted"])
            self.assertFalse(current())
            self.assertEqual(await self.client.request({"action": "new"}), {"ok": True, "current": True})
        finally:
            release.set()
        self.assertFalse(await asyncio.wait_for(finished.get(), 3))
        self.assertIsNone(link.host_action_current.get())

    async def test_repeated_admission_fin_leaves_both_seats_connected(self):
        self.assertTrue((await self.connect_guest())["accepted"])
        server = self.host._protocols[self.request["guest_id"]]
        client = self.client._protocol
        repeat = StreamDataReceived(data=b"", end_stream=True, stream_id=link._ADMISSION_STREAM)
        for protocol in (server, client):
            with patch.object(protocol, "close", wraps=protocol.close) as close:
                protocol.quic_event_received(repeat)
                close.assert_not_called()
        await self.exchange(1200)

    async def test_gameplay_change_notice_follows_the_authorized_route_and_current_visit(self):
        guest_id = self.request["guest_id"]
        self.assertTrue((await self.connect_guest())["accepted"])
        visit = "a" * 32
        arrived = asyncio.Event()
        notify = Mock(side_effect=arrived.set)
        self.client.set_gameplay_change_handler(notify)
        protocol = self.host._protocols[guest_id]
        self.host.send_gameplay_change("c" * 32)
        with self.host.hold_game_routes():
            self.host.send_gameplay_change(visit)
            protocol.transmit()
        self.assertFalse(self.client.gameplay_changed(visit))
        self.assertFalse(arrived.is_set())

        self.host.restrict_game_routes({guest_id})
        with patch.object(protocol, "transmit", wraps=protocol.transmit) as send:
            self.host.send_gameplay_change("b" * 32)
            self.host.send_gameplay_change(visit)
            send.assert_not_called()
            await asyncio.wait_for(arrived.wait(), 1)
        notify.assert_called_once_with()
        self.assertFalse(self.client.gameplay_changed("b" * 32))
        self.assertTrue(self.client.gameplay_changed(visit))
        self.client.consume_gameplay_change()
        self.assertFalse(self.client.gameplay_changed(visit))
        await self.exchange(1200)

    async def test_guest_retries_one_fresh_notice_after_a_busy_snapshot(self):
        self.assertTrue((await self.connect_guest())["accepted"])
        visit = "a" * 32
        notice = asyncio.Event()

        worker = Client(Mock(), self.client, {"character_id": "guest"}, Mock())
        self.addAsyncCleanup(worker.cancel_gameplay_snapshot)
        def wake_on_notice():
            notice.set()
            worker.wake_for_gameplay_change()

        self.client.set_gameplay_change_handler(wake_on_notice)
        worker.host_session, worker.zone_epoch, worker.expected_zone = "b" * 32, visit, MAP
        worker.last_game = {"state": "connected", "map": MAP}
        worker.last_snapshot_started, worker.next_snapshot = 100., 100.5
        busy = {"ok": False, "error": "native_actions_busy"}
        success = {"ok": True, "zone": MAP, "zone_epoch": visit, "gameplay": {"switch": "on"}}
        self.application_handler = AsyncMock(side_effect=(busy, busy, success))

        self.host.send_gameplay_change(visit)
        await asyncio.wait_for(notice.wait(), 1)
        now = 100.06
        with patch("tools.silverfish.service.time", SimpleNamespace(monotonic=lambda: now)):
            await worker.refresh_gameplay(project=False)
            self.assertTrue(self.client.gameplay_changed(visit), "the busy snapshot discarded its host notice")
            self.assertIsNotNone(worker.gameplay_change_wakeup)
            self.assertEqual(self.application_handler.await_count, 1)

            now = 100.08
            await worker.refresh_gameplay(project=False)
            self.assertEqual(self.application_handler.await_count, 1)

            now = 100.12
            await worker.refresh_gameplay(project=False)
            self.assertEqual(self.application_handler.await_count, 2)
            self.assertFalse(self.client.gameplay_changed(visit))
            now = 100.2
            await worker.refresh_gameplay(project=False)
            self.assertEqual(self.application_handler.await_count, 2)

            notice.clear()
            self.host.send_gameplay_change(visit)
            await asyncio.wait_for(notice.wait(), 1)
            await worker.refresh_gameplay(project=False)
            self.assertEqual(self.application_handler.await_count, 3)
            self.assertEqual(worker.gameplay["switch"], "on")
            self.assertFalse(self.client.gameplay_changed(visit))

    async def test_gameplay_change_notice_can_target_one_of_three_guests(self):
        requests = (self.request, self.guest_request("second"), self.guest_request("third"))
        await self.host_for_guests(*requests, max_game_guests=3)
        second_client, third_client = await start_client(), await start_client()
        self.addAsyncCleanup(second_client.close)
        self.addAsyncCleanup(third_client.close)
        clients = (self.client, second_client, third_client)
        arrivals = [asyncio.Event() for _ in clients]
        for request, client, arrived in zip(requests, clients, arrivals):
            self.assertTrue((await self.connect_guest(request, client=client))["accepted"])
            client.set_gameplay_change_handler(arrived.set)

        guest_id = requests[1]["guest_id"]
        private_visit, shared_visit = "a" * 32, "b" * 32
        self.host.send_gameplay_change(private_visit, allowed=lambda peer: peer == guest_id)
        await asyncio.wait_for(arrivals[1].wait(), 1)
        self.assertEqual([client.gameplay_changed(private_visit) for client in clients], [False, True, False])
        for client, arrived in zip(clients, arrivals):
            client.consume_gameplay_change()
            arrived.clear()

        self.host.send_gameplay_change(shared_visit)
        await asyncio.wait_for(asyncio.gather(*(arrived.wait() for arrived in arrivals)), 1)
        self.assertTrue(all(client.gameplay_changed(shared_visit) for client in clients))

    async def test_snapshot_covers_delayed_notice_but_not_a_change_during_the_read(self):
        self.assertTrue((await self.connect_guest())["accepted"])
        visit = "a" * 32
        entered, release = asyncio.Event(), asyncio.Event()

        async def respond(_guest, _payload):
            entered.set()
            await release.wait()
            return {"ok": True, "zone_epoch": visit, "gameplay": {"switch": "on"}}

        self.application_handler = respond
        server = self.host._protocols[self.request["guest_id"]]
        delayed = []

        def hold(header, frames, _allowed):
            self.assertEqual(header, link._GAMEPLAY_CHANGE_HEADER)
            (body,) = frames
            delayed.append(DatagramFrameReceived(header + body))
            return True

        with patch.object(server, "defer_presentation", side_effect=hold):
            self.host.send_gameplay_change(visit)
            request = asyncio.create_task(self.client.request({"action": "snapshot"}))
            try:
                await asyncio.wait_for(entered.wait(), 1)
                self.host.send_gameplay_change(visit)
            finally:
                release.set()
                reply = await request
        self.assertEqual(reply[link._GAMEPLAY_NOTICE_REPLY], 1)
        protocol = self.client._protocol
        notify = Mock()
        self.client.set_gameplay_change_handler(notify)
        protocol.quic_event_received(delayed[0])
        self.assertTrue(self.client.gameplay_changed(visit))
        self.client.acknowledge_gameplay_snapshot(dict(reply))
        self.assertTrue(self.client.gameplay_changed(visit))
        self.client.acknowledge_gameplay_snapshot(reply)
        self.assertFalse(self.client.gameplay_changed(visit))
        protocol.quic_event_received(delayed[0])
        notify.assert_called_once_with()
        protocol.quic_event_received(delayed[1])
        self.assertTrue(self.client.gameplay_changed(visit))
        protocol.quic_event_received(delayed[0])
        self.assertEqual(notify.call_count, 2)

    async def test_previous_compact_peer_still_gets_unsequenced_gameplay_notices(self):
        configure = link._configuration

        def previous_client(*, is_client):
            configuration = configure(is_client=is_client)
            if is_client:
                configuration.alpn_protocols = [link._COMPACT_GAME_ALPN]
            return configuration

        with patch.object(link, "_configuration", previous_client):
            self.assertTrue((await self.connect_guest())["accepted"])
        visit = "a" * 32
        arrived = asyncio.Event()
        self.client.set_gameplay_change_handler(arrived.set)
        self.host.send_gameplay_change(visit)
        await asyncio.wait_for(arrived.wait(), 1)
        self.application_handler = AsyncMock(return_value={"ok": True, "zone_epoch": visit, "gameplay": {}})
        reply = await self.client.request({"action": "snapshot"})
        self.assertNotIn(link._GAMEPLAY_NOTICE_REPLY, reply)
        self.client.acknowledge_gameplay_snapshot(reply)
        self.assertTrue(self.client.gameplay_changed(visit))

    async def test_prop_pose_reaches_only_the_current_authenticated_game_route(self):
        guest_id = self.request["guest_id"]
        received = asyncio.Queue()
        self.host.set_prop_pose_handler(lambda guest, data: received.put_nowait((guest, data)))
        self.assertFalse(self.client.send_prop_pose(b"pre-admission"))
        self.assertTrue((await self.connect_guest())["accepted"])
        self.assertFalse(self.client.send_prop_pose(b""))
        self.assertFalse(self.client.send_prop_pose(bytes(link._FRAGMENT_SIZE + 1)))
        self.assertFalse(self.client.send_prop_pose("not bytes"))
        self.assertTrue(self.client.send_prop_pose(b"first grip"))
        self.assertEqual(await asyncio.wait_for(received.get(), 3), (guest_id, b"first grip"))
        self.assertTrue(self.host_inbox.messages.empty())

        dispatched = asyncio.Queue()
        route_pose = self.host._receive_prop_pose

        def observe(protocol, data):
            route_pose(protocol, data)
            dispatched.put_nowait(data)

        with patch.object(self.host, "_receive_prop_pose", side_effect=observe):
            with self.host.hold_game_routes():
                self.assertTrue(self.client.send_prop_pose(b"during travel"))
                self.assertEqual(await asyncio.wait_for(dispatched.get(), 3), b"during travel")
            self.host.restrict_game_routes(set())
            self.assertTrue(self.client.send_prop_pose(b"restricted"))
            self.assertEqual(await asyncio.wait_for(dispatched.get(), 3), b"restricted")
            self.host.restrict_game_routes(None)
        self.assertTrue(received.empty())
        self.assertTrue(self.host_inbox.messages.empty())

        old = self.host._protocols[guest_id]
        await self.client.disconnect()
        await asyncio.wait_for(self.disconnected.get(), 3)
        self.assertTrue((await self.connect_guest())["accepted"])
        with (patch.object(old, "authorized", True), patch.object(old, "game_access", True),
              patch.object(old, "terminated", False)):
            old.quic_event_received(DatagramFrameReceived(link._PROP_POSE_HEADER + b"stale connection"))
        current = self.host._protocols[guest_id]
        for bad_data in (b"", bytes(link._FRAGMENT_SIZE + 1)):
            current.quic_event_received(DatagramFrameReceived(link._PROP_POSE_HEADER + bad_data))
        self.assertTrue(received.empty())
        self.assertTrue(self.client.send_prop_pose(b"next grip"))
        self.assertEqual(await asyncio.wait_for(received.get(), 3), (guest_id, b"next grip"))
        self.assertTrue(received.empty())
        self.assertTrue(self.host_inbox.messages.empty())
        self.assertEqual(self.host.statistics()["prop_pose_datagrams_received"], 2)
        await self.exchange(1200)

    async def test_avatar_poses_reach_only_fresh_authenticated_game_connections(self):
        guest_id = self.request["guest_id"]
        inbound = asyncio.Queue()
        self.host.set_avatar_pose_handler(lambda guest, data: inbound.put_nowait((guest, data)))
        self.assertFalse(self.client.send_avatar_pose(b"pre-admission"))
        self.assertTrue((await self.connect_guest())["accepted"])
        self.assertFalse(self.client.send_avatar_pose(b""))
        self.assertFalse(self.client.send_avatar_pose(bytes(link._FRAGMENT_SIZE + 1)))
        self.assertFalse(self.client.send_avatar_pose("not bytes"))
        self.assertTrue(self.client.send_avatar_pose(b"guest pose"))
        self.assertEqual(await asyncio.wait_for(inbound.get(), 3), (guest_id, b"guest pose"))

        with self.host.hold_game_routes():
            with patch.object(self.host, "_receive_avatar_pose", wraps=self.host._receive_avatar_pose) as receive:
                self.assertTrue(self.client.send_avatar_pose(b"travel pose"))
                async with asyncio.timeout(1):
                    while not receive.called:
                        await asyncio.sleep(.01)
            self.host.send_avatar_pose(b"host travel pose", lambda _: True)
            view = Mock(return_value=b"held route")
            self.assertEqual(self.host.send_avatar_views(view), set())
            view.assert_not_called()
        self.assertTrue(inbound.empty())
        self.host.send_avatar_pose(b"wrong guest", lambda _: False)
        self.host.send_avatar_pose(b"", lambda _: True)
        self.host.send_avatar_pose(bytes(link._FRAGMENT_SIZE + 1), lambda _: True)
        async def received_host_poses(count):
            async with asyncio.timeout(1):
                while self.client.statistics()["avatar_pose_datagrams_received"] < count:
                    await asyncio.sleep(.01)

        self.host.send_avatar_pose(b"host previous pose", lambda _: True)
        await received_host_poses(1)
        self.host.send_avatar_pose(b"host latest pose", lambda admitted: admitted == guest_id)
        await received_host_poses(2)
        self.assertEqual(self.client.take_avatar_pose(), b"host latest pose")
        self.assertIsNone(self.client.take_avatar_pose())
        view = Mock(return_value=b"personalized host view")
        self.assertEqual(self.host.send_avatar_views(view), {guest_id})
        view.assert_called_once_with(guest_id)
        await received_host_poses(3)
        self.assertEqual(self.client.take_avatar_pose(), b"personalized host view")
        self.assertTrue(self.host_inbox.messages.empty())
        self.assertTrue(self.client_inbox.messages.empty())

        old_host, old_client = self.host._protocols[guest_id], self.client._protocol

        def avatar_frame(data):
            return DatagramFrameReceived(link._AVATAR_POSE_HEADER + data)

        for data in (b"", bytes(link._FRAGMENT_SIZE + 1)):
            old_host.quic_event_received(avatar_frame(data))
            old_client.quic_event_received(avatar_frame(data))
        self.assertTrue(inbound.empty())
        self.assertIsNone(self.client.take_avatar_pose())
        old_client.quic_event_received(avatar_frame(b"stale pose"))
        later = old_client._loop.time() + link._AVATAR_POSE_MAX_AGE + .01
        with patch.object(old_client._loop, "time", return_value=later):
            self.assertIsNone(self.client.take_avatar_pose())
        old_client.quic_event_received(avatar_frame(b"before reconnect"))
        await self.client.disconnect()
        await asyncio.wait_for(self.disconnected.get(), 3)
        self.assertTrue((await self.connect_guest())["accepted"])
        with (patch.object(old_host, "authorized", True), patch.object(old_host, "game_access", True),
              patch.object(old_host, "terminated", False), patch.object(old_client, "authorized", True),
              patch.object(old_client, "game_access", True), patch.object(old_client, "terminated", False)):
            old_host.quic_event_received(avatar_frame(b"stale client"))
            old_client.quic_event_received(avatar_frame(b"stale host"))
        self.assertTrue(inbound.empty())
        self.assertIsNone(self.client.take_avatar_pose())
        self.assertTrue(self.client.send_avatar_pose(b"rejoined guest"))
        self.assertEqual(await asyncio.wait_for(inbound.get(), 3), (guest_id, b"rejoined guest"))
        self.assertEqual(self.host.statistics()["avatar_pose_datagrams_received"], 2)
        await self.exchange(1200)

    async def test_catalog_admission_cannot_send_latest_poses(self):
        guest_id = self.request["guest_id"]
        recipient = Mock()
        self.host.set_prop_pose_handler(recipient)
        self.host.set_avatar_pose_handler(recipient)
        self.assertTrue((await self.connect_guest(dict(self.request, catalog=True)))["accepted"])
        self.assertFalse(self.client.send_prop_pose(b"catalog grip"))
        self.assertFalse(self.client.send_avatar_pose(b"catalog body"))
        protocol = self.host._catalog_protocols[guest_id]
        protocol.quic_event_received(DatagramFrameReceived(link._PROP_POSE_HEADER + b"catalog grip"))
        protocol.quic_event_received(DatagramFrameReceived(link._AVATAR_POSE_HEADER + b"catalog body"))
        self.host.send_avatar_pose(b"catalog host", lambda _: True)
        self.assertEqual(self.host.send_avatar_views(recipient), set())
        self.assertIsNone(self.client.take_avatar_pose())
        recipient.assert_not_called()

    async def test_footsteps_preserve_queued_cues_on_admitted_game_links(self):
        guest_id = self.request["guest_id"]
        inbound = asyncio.Queue()
        self.host.set_footstep_handler(lambda guest, data: inbound.put_nowait((guest, data)))
        self.assertFalse(self.client.send_footstep(b"pre-admission"))
        self.assertTrue((await self.connect_guest())["accepted"])
        self.assertTrue(self.client.send_footstep(b"guest step"))
        self.assertFalse(self.client.send_footstep(bytes(link._FOOTSTEP_MAX_SIZE + 1)))
        self.assertEqual(await asyncio.wait_for(inbound.get(), 1), (guest_id, b"guest step"))

        self.host.send_footstep(b"excluded", lambda _: False)
        with self.host.hold_game_routes():
            self.host.send_footstep(b"during travel", lambda _: True)
            protocol = self.host._protocols[guest_id]
            protocol.quic_event_received(DatagramFrameReceived(link._FOOTSTEP_HEADER + b"during travel"))
        self.assertTrue(inbound.empty())

        self.host.send_footstep(b"step 1", lambda target: target == guest_id)
        self.host.send_footstep(b"step 2", lambda target: target == guest_id)
        async with asyncio.timeout(1):
            while len(self.client._footsteps) < 2:
                await asyncio.sleep(.005)
        self.assertEqual(self.client.take_footsteps(), [b"step 1", b"step 2"])
        self.assertTrue(self.host_inbox.messages.empty())
        self.assertTrue(self.client_inbox.messages.empty())

        protocol = self.client._protocol
        protocol.quic_event_received(DatagramFrameReceived(link._FOOTSTEP_HEADER + b"expired"))
        later = protocol._loop.time() + link._FOOTSTEP_MAX_AGE + .01
        with patch.object(protocol._loop, "time", return_value=later):
            self.assertEqual(self.client.take_footsteps(), [])

    async def test_deferred_motion_keeps_its_expiry_while_waiting_for_congestion(self):
        self.assertTrue((await self.connect_guest())["accepted"])
        protocol = self.host._protocols[self.request["guest_id"]]
        queued_at = protocol._loop.time()
        with (patch.object(protocol._loop, "time", return_value=queued_at) as clock,
              patch.object(protocol._quic, "datagrams_to_send", return_value=[])):
            self.host.send_loot_motion((b"older loot pose",), lambda _: True)
            clock.return_value += link._GAME_QUEUE_AGE / 2
            protocol.forward_game_packet(b"new Unreal packet")
            protocol.transmit()
            self.assertEqual(len(protocol._quic._datagrams_pending), 2)

            clock.return_value = queued_at + link._GAME_QUEUE_AGE + .001
            protocol.transmit()
            pending = protocol._quic._datagrams_pending
            self.assertEqual(len(pending), 1)
            self.assertTrue(pending[0].endswith(b"new Unreal packet"))
            self.assertEqual(list(protocol._game_enqueued), [queued_at + link._GAME_QUEUE_AGE / 2])

    async def test_weapon_cues_reach_current_game_guest_without_entering_unreal(self):
        guest_id = self.request["guest_id"]
        self.assertTrue((await self.connect_guest())["accepted"])
        self.host.send_weapon_shots((b"wrong guest",), lambda _: False)
        self.host.send_loot_motion((b"wrong guest",), lambda _: False)
        self.host.restrict_game_routes(set())
        self.host.send_weapon_shots((b"during travel",), lambda _: True)
        self.host.send_loot_motion((b"during travel",), lambda _: True)
        self.host.restrict_game_routes(None)
        self.host.send_weapon_shots((b"live cue",), lambda admitted: admitted == guest_id)
        motion = (b"falling item", b"second motion batch")
        self.host.send_loot_motion(motion, lambda admitted: admitted == guest_id)
        await self.exchange(1200)
        self.assertEqual(self.client.take_weapon_shots(), [b"live cue"])
        self.assertEqual(self.client.take_weapon_shots(), [])
        self.assertEqual([packet for _, packet in self.client.take_loot_motion()], list(motion))
        self.assertEqual(self.host.statistics()["loot_motion_datagrams_queued"], 2)
        self.assertEqual(self.client.statistics()["loot_motion_datagrams_received"], 2)
        size = sum(len(link._LOOT_MOTION_HEADER) + len(packet) for packet in motion)
        self.assertEqual(self.host.statistics()["loot_motion_bytes_queued"], size)
        self.assertEqual(self.client.statistics()["loot_motion_bytes_received"], size)

        self.host.send_weapon_shots((b"queued cue",), lambda _: True)
        await asyncio.wait_for(self.client.wait_weapon_shots(), 1)
        await asyncio.sleep(.3)
        self.assertEqual(self.client.take_weapon_shots(), [])

        self.host.send_weapon_shots((b"before disconnect",), lambda _: True)
        self.host.send_loot_motion((b"before disconnect",), lambda _: True)
        async with asyncio.timeout(1):
            while not self.client.weapon_shots_ready() or not self.client.loot_motion_ready():
                await asyncio.sleep(.01)
        await self.client.disconnect()
        self.assertFalse(self.client.weapon_shots_ready())
        self.assertFalse(self.client.loot_motion_ready())
        await asyncio.wait_for(self.disconnected.get(), 3)
        self.assertTrue((await self.connect_guest())["accepted"])
        self.assertEqual(self.client.take_weapon_shots(), [])

    async def test_guest_weapon_cues_require_a_current_game_route(self):
        guest_id = self.request["guest_id"]
        self.assertTrue((await self.connect_guest())["accepted"])
        inbound = asyncio.Queue()
        self.host.set_weapon_shot_handler(lambda guest, data: inbound.put_nowait((guest, data)))
        self.host.restrict_game_routes(set())
        received = asyncio.Event()
        receive = self.host._receive_weapon_shot

        def observed(protocol, data):
            receive(protocol, data)
            received.set()

        with patch.object(self.host, "_receive_weapon_shot", observed):
            self.assertTrue(self.client.send_weapon_shot(b"old visit"))
            await asyncio.wait_for(received.wait(), 1)
            self.assertTrue(inbound.empty())
        self.host.restrict_game_routes(None)
        self.assertTrue(self.client.send_weapon_shot(b"current visit"))
        self.assertEqual(await asyncio.wait_for(inbound.get(), 1), (guest_id, b"current visit"))

    async def test_weapon_cue_burst_shares_quic_packets_without_changing_cue_frames(self):
        self.assertTrue((await self.connect_guest())["accepted"])
        cues = [bytes([index]) * 128 for index in range(1, 5)]

        async def receive_cues():
            async with asyncio.timeout(1):
                while len(self.client._weapon_shots) < len(cues):
                    await asyncio.sleep(.005)
            self.assertEqual(self.client.take_weapon_shots(), cues)

        before = self.host.statistics()
        for cue in cues:
            self.host.send_weapon_shots((cue,), lambda _: True)
        separate = self.host.statistics()
        self.assertEqual(separate["quic_datagrams_sent"] - before["quic_datagrams_sent"], len(cues))
        separate_bytes = separate["quic_payload_bytes_sent"] - before["quic_payload_bytes_sent"]
        await receive_cues()

        before = self.host.statistics()
        self.host.send_weapon_shots(cues, lambda _: True)
        after = self.host.statistics()
        self.assertEqual(after["relay_queue_departed_frames"] - before["relay_queue_departed_frames"], len(cues))
        self.assertEqual(after["quic_datagrams_sent"] - before["quic_datagrams_sent"], 1)
        self.assertLess(after["quic_payload_bytes_sent"] - before["quic_payload_bytes_sent"], separate_bytes)
        await receive_cues()
        self.assertTrue(self.client_inbox.messages.empty())

    async def test_host_loot_motion_packs_with_game_udp_in_the_existing_next_turn_flush(self):
        self.assertTrue((await self.connect_guest())["accepted"])
        await self.exchange(1200)
        protocol = self.host._protocols[self.request["guest_id"]]
        udp = [bytes([index]) * 48 for index in range(4)]
        motion = [bytes([index + 4]) * 128 for index in range(4)]

        async def receive():
            self.assertEqual([(await self.client_inbox.next())[0] for _ in udp], udp)
            self.assertEqual([frame for _, frame in self.client.take_loot_motion()], motion)

        before = self.host.statistics()
        for packet, pose in zip(udp, motion):
            protocol.forward_game_packet(packet)
            self.assertTrue(protocol._queue_presentation(link._LOOT_MOTION_HEADER, pose))
            protocol.transmit()
        legacy = self.host.statistics()
        await receive()

        before_batch = self.host.statistics()
        for packet, pose in zip(udp, motion):
            protocol.forward_game_packet(packet)
            already_scheduled = protocol._transmit_task
            self.host.send_loot_motion((pose,), lambda _: True)
            self.assertIs(protocol._transmit_task, already_scheduled)
        self.assertEqual(self.host.statistics()["quic_datagrams_sent"], before_batch["quic_datagrams_sent"])
        await asyncio.sleep(0)
        self.assertIsNone(protocol._transmit_task)
        batched = self.host.statistics()
        for key in ("quic_datagrams_sent", "quic_payload_bytes_sent"):
            self.assertLess(batched[key] - before_batch[key], legacy[key] - before[key])
        await receive()

    async def test_deferred_loot_and_poses_respect_route_changes_and_keep_cues_immediate(self):
        self.assertTrue((await self.connect_guest())["accepted"])
        guest_id = self.request["guest_id"]
        protocol = self.host._protocols[guest_id]
        self.host.send_loot_motion((b"before a travel hold",), lambda _: True)
        self.assertEqual(self.host.send_avatar_views(lambda _: b"stale avatar"), {guest_id})
        with self.host.hold_game_routes():
            self.host.send_loot_motion((b"during a travel hold",), lambda _: True)
        self.host.send_loot_motion((b"before a route change",), lambda _: True)
        self.host.restrict_game_routes(set())
        self.host.restrict_game_routes(None)
        allowed = True
        self.host.send_loot_motion((b"owner eligibility lost",), lambda _: allowed)
        allowed = False
        self.host.send_loot_motion((b"live motion",), lambda _: True)
        before = self.host.statistics()
        self.host.send_avatar_pose(b"superseded avatar", lambda _: True)
        self.assertEqual(self.host.send_avatar_views(lambda _: b"live avatar"), {guest_id})
        self.host.send_weapon_shots((b"immediate cue",), lambda _: True)
        self.assertGreater(self.host.statistics()["quic_datagrams_sent"], before["quic_datagrams_sent"])
        self.assertEqual(self.host.statistics()["loot_motion_datagrams_queued"], before["loot_motion_datagrams_queued"] + 1)
        self.assertEqual(self.host.statistics()["avatar_pose_datagrams_queued"], before["avatar_pose_datagrams_queued"] + 1)
        self.assertEqual(self.host.statistics()["avatar_pose_datagrams_replaced"],
                         before["avatar_pose_datagrams_replaced"] + 1)
        await asyncio.wait_for(self.client.wait_weapon_shots(), 1)
        self.assertEqual(self.client.take_weapon_shots(), [b"immediate cue"])
        self.assertEqual([frame for _, frame in self.client.take_loot_motion()], [b"live motion"])
        self.assertEqual(self.client.take_avatar_pose(), b"live avatar")

        before = self.host.statistics()
        self.host.send_loot_motion((b"expired motion",) * (link._MAX_QUEUED_FRAMES + 1), lambda _: True)
        self.assertEqual(len(protocol._deferred_presentation), link._MAX_QUEUED_FRAMES)
        with patch.object(protocol._loop, "time", return_value=protocol._loop.time() + link._GAME_QUEUE_AGE + .001):
            protocol.transmit()
        self.assertEqual(self.host.statistics()["loot_motion_datagrams_queued"], before["loot_motion_datagrams_queued"])

    async def test_deferred_pose_burst_delivers_latest_items_and_world_notice_on_next_flush(self):
        self.assertTrue((await self.connect_guest())["accepted"])
        guest = self.request["guest_id"]
        protocol = self.host._protocols[guest]
        epoch = "a" * 32
        pose = native_resident_inventory_drop.pack_pose
        transform = {"position": [14, 165, -321], "rotation": [15, 25, 35], "scale": [1, 1, 1]}
        other = pose(epoch, "c" * 32, 2, True, transform)
        maximum = link._MAX_QUEUED_FRAMES
        arrived = asyncio.Event()
        self.client.set_gameplay_change_handler(arrived.set)
        before = self.host.statistics()
        for sequence in range(1, maximum + 2):
            avatar = f"avatar sample {sequence}".encode()
            latest = pose(epoch, "b" * 32, sequence, sequence <= maximum, transform)
            self.host.send_avatar_pose(avatar, lambda _: True)
            self.host.send_drop_poses(lambda _: (latest, other), lambda _: True)
        self.host.send_gameplay_change(epoch)
        self.assertEqual(len(protocol._deferred_presentation), 4)
        await asyncio.wait_for(arrived.wait(), 1)
        self.assertEqual(self.client.take_avatar_pose(), avatar)
        self.assertEqual([frame for _, frame in self.client.take_drop_poses()], [latest, other])
        self.assertTrue(self.client.gameplay_changed(epoch))
        after = self.host.statistics()
        self.assertEqual(after["avatar_pose_datagrams_queued"] - before["avatar_pose_datagrams_queued"], 1)
        self.assertEqual(after["avatar_pose_datagrams_replaced"] - before["avatar_pose_datagrams_replaced"], maximum)

    async def test_fresh_notice_displaces_one_queued_presentation_and_reclaims_retired_route_space(self):
        self.assertTrue((await self.connect_guest())["accepted"])
        protocol = self.host._protocols[self.request["guest_id"]]
        epoch = "a" * 32
        maximum = link._MAX_QUEUED_FRAMES
        motion = tuple(f"loot batch {index}".encode() for index in range(maximum))
        self.host.send_loot_motion((b"old route",) * maximum, lambda _: True)
        self.host.restrict_game_routes(set())
        self.host.restrict_game_routes(None)
        self.host.send_loot_motion(motion, lambda _: True)
        self.host.send_gameplay_change(epoch)
        self.assertEqual(len(protocol._deferred_presentation), maximum)
        with patch.object(protocol, "_queue_presentation", wraps=protocol._queue_presentation) as queue:
            protocol.transmit()
        staged = [entry.args[:2] for entry in queue.call_args_list]
        self.assertEqual(staged[0][0], link._GAMEPLAY_CHANGE_HEADER)
        self.assertEqual(staged[1:], [(link._LOOT_MOTION_HEADER, frame) for frame in motion[1:]])

    async def test_latest_world_notice_survives_a_full_quic_queue_and_unreal_eviction(self):
        self.assertTrue((await self.connect_guest())["accepted"])
        protocol = self.host._protocols[self.request["guest_id"]]
        pending = protocol._quic._datagrams_pending
        original = Random(90).randbytes(link._FRAGMENT_SIZE + 40)
        epoch = "a" * 32
        pulse = link._HEARTBEAT_SEQUENCE.pack(31)
        arrived = asyncio.Event()
        self.client.set_gameplay_change_handler(arrived.set)
        with patch.object(link.QuicConnectionProtocol, "transmit"), patch.object(protocol, "_transmit_soon"):
            protocol.forward_game_packet(original)
            old_group = tuple(pending)
            self.assertEqual(len(old_group), 2)
            for _ in range(link._MAX_QUEUED_FRAMES - len(old_group)):
                protocol.forward_game_packet(b"old Unreal update")
            game = list(pending)

            self.host.send_gameplay_change(epoch)
            protocol.transmit()
            first = link._GAMEPLAY_CHANGE_HEADER + link._GAMEPLAY_NOTICE.pack(bytes.fromhex(epoch), 1)
            self.assertEqual(list(pending), [first, *game])
            self.assertTrue(protocol._queue_presentation(link._HEARTBEAT_HEADER, pulse))

            protocol.forward_game_packet(b"fresh Unreal update")
            self.assertFalse(any(fragment in pending for fragment in old_group))
            self.assertTrue(protocol._queue_presentation(link._FOOTSTEP_HEADER, b"step"))
            self.host.send_gameplay_change(epoch)
            protocol.transmit()
            latest = link._GAMEPLAY_CHANGE_HEADER + link._GAMEPLAY_NOTICE.pack(bytes.fromhex(epoch), 2)
            self.assertEqual(list(pending)[:2], [link._HEARTBEAT_HEADER + pulse, latest])
            self.assertEqual(len(pending), link._MAX_QUEUED_FRAMES + 2)
            self.assertEqual(len(pending), len(protocol._game_enqueued))
            self.assertEqual(self.host.statistics()["relay_queue_evicted_frames"], len(old_group))
        quic = protocol._quic
        with (patch.object(quic._loss._pacer, "next_send_time", return_value=None),
              patch.object(quic, "_write_ack_frame"),
              patch.object(quic, "_write_connection_limits"),
              patch.object(quic._loss._cc, "congestion_window", quic._loss.bytes_in_flight + 160)):
            protocol.transmit()
            self.assertGreater(len(pending), 0)
            self.assertNotIn(latest, pending)
        await asyncio.wait_for(arrived.wait(), 1)
        self.assertTrue(self.client.gameplay_changed(epoch))

    async def test_application_invalid_body_and_handler_error_keep_link_usable(self):
        async def on_request(_, payload):
            if payload.get("fail"):
                raise ValueError("private diagnostic")
            if payload.get("oversized"):
                return {"body": "x" * 32_768}
            return {"ok": True}

        self.application_handler = on_request
        self.assertTrue((await self.connect_guest())["accepted"])
        with self.assertRaisesRegex(LinkError, "message too large"):
            await self.client.request({"body": "x" * 32_768})
        with self.assertRaisesRegex(LinkError, "invalid application message"):
            await self.client.request({"body": float("nan")})
        with self.assertRaisesRegex(LinkError, "object"):
            await self.client.request(["not", "an", "object"])
        with self.assertLogs("tools.silverfish.link", level="WARNING") as log:
            with self.assertRaisesRegex(LinkError, "^host application request failed$"):
                await self.client.request({"fail": True})
            with self.assertRaisesRegex(LinkError, "^host application request failed$"):
                await self.client.request({"oversized": True})
        self.assertNotIn("private diagnostic", " ".join(log.output))
        self.assertEqual(await self.client.request({}), {"ok": True})

    async def test_application_timeout_keeps_link_usable_and_does_not_claim_rollback(self):
        finished = asyncio.Event()

        async def on_request(_, payload):
            if payload.get("slow"):
                await asyncio.sleep(0.3)
                finished.set()
            return {"ok": True}

        self.application_handler = on_request
        self.assertTrue((await self.connect_guest())["accepted"])
        with self.assertRaisesRegex(link.ActionTimeout, "^application request timed out$"):
            await self.client.request({"slow": True}, timeout=0.05)
        self.assertTrue(self.client.connected)
        self.assertEqual(await self.client.request({}), {"ok": True})
        await asyncio.wait_for(finished.wait(), 3)

    async def test_stock_purchase_preserves_the_slow_receipt_and_ordinary_deadline(self):
        native_started = asyncio.Event()
        finish_checkout = asyncio.Event()
        queued = asyncio.get_running_loop().create_future()
        receipts = {}
        fingerprint = {"action": "native-finite-shop-buy", "operation_id": "a" * 32, "target": "B" * 32 + "@100"}

        async def on_request(guest_id, payload):
            if payload == {"action": "ordinary"}:
                return await queued
            self.assertEqual(payload, fingerprint)
            transaction = (guest_id, payload["operation_id"])
            if transaction not in receipts:
                native_started.set()
                await finish_checkout.wait()
                receipts[transaction] = {"ok": True, "revision": 1, "wallet_after": 900}
            return receipts[transaction]

        self.application_handler = on_request
        self.assertTrue((await self.connect_guest())["accepted"])
        with patch("tools.silverfish.link._ACTION_TIMEOUT", 0.06):
            checkout = asyncio.create_task(self.client.request(fingerprint, timeout=2))
            try:
                await asyncio.wait_for(native_started.wait(), 2)
                with self.assertRaisesRegex(link.ActionTimeout, "^host application request timed out$"):
                    await self.client.request({"action": "ordinary"}, timeout=2)
                self.assertTrue(queued.cancelled())
            finally:
                finish_checkout.set()
            settled = await checkout

        self.assertEqual(settled, {"ok": True, "revision": 1, "wallet_after": 900})
        await self.client.disconnect()
        self.assertEqual(await asyncio.wait_for(self.disconnected.get(), 3), self.request["guest_id"])
        self.assertTrue((await self.connect_guest())["accepted"])
        self.assertEqual(await self.client.request(fingerprint), settled)
        self.assertEqual(len(receipts), 1)

    async def test_application_requests_have_a_bounded_flight_count(self):
        opened = asyncio.Queue()
        release = asyncio.Event()

        async def on_request(_, payload):
            opened.put_nowait(payload["index"])
            await release.wait()
            return payload

        self.application_handler = on_request
        self.assertTrue((await self.connect_guest())["accepted"])
        running = [asyncio.create_task(self.client.request({"index": i})) for i in range(8)]
        try:
            for _ in running:
                await asyncio.wait_for(opened.get(), 3)
            with self.assertRaisesRegex(LinkError, "too many application requests"):
                await self.client.request({"index": len(running)})
        finally:
            release.set()
            results = await asyncio.gather(*running)
        self.assertEqual(results, [{"index": i} for i in range(8)])

    async def test_hard_travel_refreshes_raw_route_without_interrupting_application(self):
        async def on_request(guest_id, payload):
            return {"guest": guest_id, **payload}

        self.application_handler = on_request
        guest_id = self.request["guest_id"]
        self.assertTrue((await self.connect_guest())["accepted"])
        await self.exchange(1200)
        old_host_route = self.host.guest_endpoint(guest_id)
        client_route = self.client.address

        await self.host.refresh_game_routes()

        self.assertTrue(self.host.connected(guest_id))
        self.assertEqual(self.client.address, client_route)
        self.assertNotEqual(self.host.guest_endpoint(guest_id), old_host_route)
        self.assertEqual(await self.client.request({"zone": "destination"}), {
            "guest": guest_id, "zone": "destination",
        })
        self.assertTrue(self.disconnected.empty())
        self.game_host.sendto(b"stale old world reply", old_host_route)
        with self.assertRaises(TimeoutError):
            await asyncio.wait_for(self.client_inbox.messages.get(), 0.1)
        await self.exchange(1200)

        await self.client.disconnect()
        self.assertEqual(await asyncio.wait_for(self.disconnected.get(), 3), guest_id)
        await self.host.refresh_game_routes()
        self.assertIsNone(self.host.guest_endpoint(guest_id))
        self.assertTrue((await self.connect_guest())["accepted"])
        await self.exchange(1200)

    async def test_native_return_retry_refreshes_only_the_selected_guest(self):
        first = self.request["guest_id"]
        second_request = self.guest_request("second")
        second = second_request["guest_id"]
        await self.host_for_guests(self.request, second_request)
        second_client = await start_client()
        self.addAsyncCleanup(second_client.close)
        self.assertTrue((await self.connect_guest())["accepted"])
        self.assertTrue((await self.connect_guest(second_request, client=second_client))["accepted"])
        await self.exchange(1200)
        prior_host = self.host.guest_endpoint(first)
        prior_local = self.client.address
        untouched_host = self.host.guest_endpoint(second)

        self.host.restrict_game_routes({second})
        with self.assertRaises(LinkError):
            await self.host.refresh_guest_game_route(first)
        self.assertEqual(self.host.guest_endpoint(first), prior_host)
        self.host.restrict_game_routes({first, second})
        await self.host.refresh_guest_game_route(first)
        await self.client.renew_game_endpoint()
        self.assertNotEqual(self.host.guest_endpoint(first), prior_host)
        self.assertNotEqual(self.client.address, prior_local)
        self.assertEqual(self.host.guest_endpoint(second), untouched_host)
        self.assertEqual((self.client.game_packets_sent, self.client.game_packets_received), (0, 0))

        self.game_client.sendto(b"stale client packet", prior_local)
        self.game_host.sendto(b"stale server packet", prior_host)
        with self.assertRaises(TimeoutError):
            await asyncio.wait_for(self.host_inbox.next(), 0.1)
        with self.assertRaises(TimeoutError):
            await asyncio.wait_for(self.client_inbox.next(), 0.1)
        await self.exchange(1200)
        self.assertEqual((self.client.game_packets_sent, self.client.game_packets_received), (1, 1))
        self.assertEqual(await self.client.request({"guest_id": second}), {
            "authenticated_guest": first, "claimed_guest": second,
        })
        self.assertTrue(second_client.connected)
        self.assertTrue(self.disconnected.empty())

    async def test_catalog_only_admission_opens_no_game_endpoint_and_serves_requests(self):
        async def on_catalog(guest_id, payload):
            return {"guest": guest_id, "action": payload["action"]}

        self.application_handler = on_catalog
        catalog = await start_client(catalog_only=True)
        self.addAsyncCleanup(catalog.close)
        guest_id = self.request["guest_id"]
        with self.assertRaisesRegex(LinkError, "no local Unreal endpoint"):
            _ = catalog.address
        with self.assertRaisesRegex(LinkError, "requires catalog"):
            await self.connect_guest(client=catalog)
        response = await self.connect_guest(dict(self.request, catalog=True), client=catalog)
        self.assertEqual(response, {"accepted": True, "game_access": False, "catalog_version": 1})
        self.assertTrue(catalog.connected)
        self.assertFalse(catalog.game_access)
        self.assertIsNone(self.host.guest_endpoint(guest_id))
        self.assertFalse(self.host.connected(guest_id))
        self.assertEqual(await catalog.request({"action": "characters"}), {"guest": guest_id, "action": "characters"})
        self.assertTrue((await self.connect_guest())["accepted"])
        self.assertTrue(self.client.game_access)
        with self.assertRaisesRegex(LinkError, "catalog links only serve character requests"):
            await catalog.request({"action": "snapshot"})

        await catalog.disconnect()
        self.assertTrue(self.disconnected.empty())
        await self.exchange(1200)

    async def test_catalog_admission_drops_datagrams_with_preexisting_game_endpoints(self):
        guest_id = self.request["guest_id"]
        self.assertTrue((await self.connect_guest())["accepted"])
        await self.exchange(1024)
        game_endpoint = self.host.guest_endpoint(guest_id)
        await self.client.disconnect()
        self.assertEqual(await asyncio.wait_for(self.disconnected.get(), 3), guest_id)

        reply = await self.connect_guest(dict(self.request, catalog=True))
        self.assertFalse(reply["game_access"])
        self.assertFalse(self.client.game_access)
        self.assertFalse(self.host.connected(guest_id))
        self.assertEqual(self.host.guest_endpoint(guest_id), game_endpoint)
        self.game_client.sendto(b"no request to game", self.client.address)
        self.game_host.sendto(b"no reply from game", game_endpoint)
        for inbox in (self.host_inbox, self.client_inbox):
            with self.assertRaises(TimeoutError):
                await asyncio.wait_for(inbox.messages.get(), 0.1)

        await self.client.disconnect()
        await self.wait_for_host_release()
        self.assertTrue(self.disconnected.empty())
        self.assertTrue((await self.connect_guest())["accepted"])
        self.assertEqual(self.host.guest_endpoint(guest_id), game_endpoint)
        await self.exchange(1024)

    async def test_catalog_flag_requires_a_boolean(self):
        with self.assertRaisesRegex(LinkError, "invalid catalog flag"):
            await self.connect_guest(dict(self.request, catalog="yes"))
        self.assertTrue((await self.connect_guest())["accepted"])

    async def test_delayed_termination_does_not_spawn_work_after_host_close(self):
        guest_id = self.request["guest_id"]
        self.assertTrue((await self.connect_guest())["accepted"])
        protocol = self.host._protocols[guest_id]
        self.assertIsNotNone(protocol)

        await self.host.close()
        self.assertEqual(self.disconnected.get_nowait(), guest_id)
        protocol.quic_event_received(ConnectionTerminated(0, None, ""))

        self.assertFalse(self.host._tasks)
        self.assertTrue(self.disconnected.empty())

    async def test_identity_round_trip_preserves_certificate_pin(self):
        key = self.identity.private_key.private_bytes(
            serialization.Encoding.PEM,
            serialization.PrivateFormat.PKCS8,
            serialization.NoEncryption(),
        )
        restored = load_server_identity(self.identity.certificate_pem, key)
        self.assertEqual(restored.certificate_pem, self.identity.certificate_pem)
        with self.assertRaisesRegex(LinkError, "private key"):
            load_server_identity(make_server_identity().certificate_pem, key)
        self.assertTrue((await self.connect_guest(identity=restored))["accepted"])


class ClientReconnectTests(unittest.IsolatedAsyncioTestCase):
    async def udp(self, protocol_factory):
        transport, protocol = await asyncio.get_running_loop().create_datagram_endpoint(
            protocol_factory, local_addr=("127.0.0.1", 0),
        )
        self.addCleanup(transport.close)
        return transport, protocol

    @staticmethod
    async def wait_until(condition, timeout=8):
        async with asyncio.timeout(timeout):
            while not condition():
                await asyncio.sleep(0.025)

    async def test_production_client_reauthenticates_after_bidirectional_packet_blackhole(self):
        self.enterContext(patch.object(link, "PEER_IDLE_TIMEOUT", 1.5))
        directory = Path(self.enterContext(TemporaryDirectory()))
        store = self.enterContext(CampaignStore(directory))
        game_host, host_inbox = await self.udp(DatagramInbox)
        game_guest, guest_inbox = await self.udp(DatagramInbox)
        identity = make_server_identity()
        host_control = Mock(generation="1" * 32)
        host = Host(store, host_control, "test-build", identity, "127.0.0.1", 0, False, None,
                    native_backend=None, native_events=False, native_guest=False)
        host.last_game = {"state": "hosting", "map": MAP, "pawns": {
            "local": {"name": "host pawn", "health": 100, "location": [0, 0, 0]},
            "guest": {"name": "guest pawn", "health": 100, "location": [50, 0, 0]},
        }}
        host.last_seen = time.monotonic()
        guest = store.issue_invitation("Guest", "Scout")
        guest_id, character_id = guest["guest_id"], guest["character_id"]
        party.add_player(host.party, "host")
        party.add_player(host.party, character_id)
        server = await start_host("127.0.0.1", 0, *game_host.get_extra_info("sockname"), identity,
                                  host.admit, host.disconnected, on_request=host.guest_request)
        self.addAsyncCleanup(server.close)
        proxy_udp, proxy = await self.udp(lambda: PacketBlackhole(server.address))
        transport = await start_client()
        self.addAsyncCleanup(transport.close)
        address, port = proxy_udp.get_extra_info("sockname")
        invite = dict(guest, host=address, port=port, certificate=identity.certificate_pem, game_build=host.game_build)
        client_control = Mock()
        client_control.requests.return_value = ()

        game = {"state": "ready", "map": MAP}
        join_commands = []

        async def command(action, endpoint):
            self.assertEqual(action, "join")
            self.assertEqual(endpoint, f"127.0.0.1:{transport.address[1]}")
            join_commands.append(action)
            game["state"] = "connected"
            return dict(game)

        async def wait_for(predicate, *, timeout):
            snapshot = dict(game)
            self.assertTrue(predicate(snapshot))
            return snapshot

        bridge = Bridge(directory, SimpleNamespace(poll=lambda: None))
        bridge.snapshot = lambda: dict(game)
        bridge.command, bridge.wait_for = command, wait_for
        client = Client(client_control, transport, invite, bridge, auto_delay=0.05)

        async def exchange(payload, host_endpoint, local_endpoint):
            game_guest.sendto(payload, local_endpoint)
            self.assertEqual(await host_inbox.next(), (payload, host_endpoint))
            game_host.sendto(payload, host_endpoint)
            self.assertEqual(await guest_inbox.next(), (payload, local_endpoint))

        initial = await client.connect()
        self.assertEqual((initial["character_id"], initial["resumed"]), (character_id, False))
        host.guest_pawn = "guest pawn"
        lease_id = host.guest["lease_id"]
        await client.open_game_link()
        monitor = asyncio.create_task(client.run())

        async def stop_monitor():
            monitor.cancel()
            with suppress(asyncio.CancelledError):
                await monitor

        self.addAsyncCleanup(stop_monitor)
        host_endpoint, local_endpoint = server.guest_endpoint(guest_id), transport.address
        await self.wait_until(lambda: client.gameplay.get("players", {}).get("guest", {}).get("character_id") == character_id)
        await exchange(b"before the outage", host_endpoint, local_endpoint)
        await self.wait_until(lambda: transport.statistics()["keepalive_rtt_us"] > 0, timeout=1)

        proxy.blocked = True
        try:
            await self.wait_until(lambda: not server.connected(guest_id) and not transport.connected
                                  and host.guest["disconnected"] is not None)
            self.assertEqual(host.guest["lease_id"], lease_id)
            self.assertEqual(transport.statistics()["keepalive_rtt_us"], -1)
            reserved, = store.status()["leases"]
            self.assertEqual((reserved["character_id"], reserved["state"]), (character_id, "reserved"))
            self.assertGreater(proxy.discarded, 0)
            outage = transport.statistics()
            self.assertGreater(outage["keepalive_probes_queued"], outage["keepalive_probes_acked"])
            self.assertFalse(client.suspended)
            last_gameplay_before_resume = client.gameplay_seen
        finally:
            proxy.blocked = False

        await self.wait_until(lambda: transport.connected and host.guest["disconnected"] is None
                              and client.gameplay_seen > last_gameplay_before_resume)
        self.assertTrue(server.connected(guest_id))
        authenticated = [call.kwargs for call in client_control.event.call_args_list
                         if call.args == ("client_link_authenticated",)]
        self.assertEqual(authenticated, [
            {"character_id": character_id, "resumed": False},
            {"character_id": character_id, "resumed": True},
        ])
        active, = store.status()["leases"]
        self.assertEqual((active["character_id"], active["state"], host.guest["lease_id"]),
                         (character_id, "active", lease_id))
        self.assertEqual(host.guest_pawn, "guest pawn")
        self.assertEqual(client.gameplay["players"]["guest"]["character_id"], character_id)
        self.assertEqual((client.host_session, client.zone_epoch), (initial["session_id"], initial["zone_epoch"]))
        self.assertEqual(join_commands, ["join"])
        self.assertEqual((server.guest_endpoint(guest_id), transport.address), (host_endpoint, local_endpoint))
        await exchange(b"after reauthentication", host_endpoint, local_endpoint)


if __name__ == "__main__":
    unittest.main()

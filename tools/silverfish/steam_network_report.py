"""Opt-in, per-session Steam message measurements for playtests."""

import asyncio
from collections import Counter, deque
from contextlib import ExitStack, asynccontextmanager, suppress
from dataclasses import asdict, dataclass, field
from itertools import accumulate
import time

from . import interaction_timing, windows_adapters
from .control import resident_status
from .link import UNREAL_SIZE_COUNTERS, measure_quic_packet_mix
from .local_bridge import FRAME_INTERVAL_UPPER_US, SteamFrameTiming
from .native_map_preflight import valid_campaign_package
from .runtime import SHIPPING, content_root, write_json


ENABLE_FILE = "capture-steam-network"
REPORT_FILE = "steam-network-report.json"
SAMPLE_SECONDS = 1.0
ADAPTER_SAMPLE_BUDGET = .025
MAX_GROUPS = 31
MAX_TIMELINE_INTERVALS = 7_200
_CAPTURE_ERRORS = (OSError, RuntimeError, ValueError)
_SNAPSHOT_TRIGGERS = ("periodic", "local_update", "host_hint")
_DISPATCH_TIMELINE_FIELDS = ("dispatch_us", "title_hook_us", "bridge_command_us", "placed_respawn_probe_us")
_DISPATCH_TIMELINE_TOTALS = ("bridge_command_total_us", "placed_respawn_probe_total_us")
_SNAPSHOT_TIMELINE_BYTES = ("snapshot_encoded_bytes", "snapshot_received_bytes")
_PACKET_TIMELINE_BYTES = (
    "sent_ack_only_bytes", "received_ack_only_bytes",
    "sent_stream_frame_bytes", "received_stream_frame_bytes",
    "sent_snapshot_stream_retransmit_bytes", "sent_interaction_stream_retransmit_bytes",
)
_HEARTBEAT_TIMELINE_COUNTERS = (
    "keepalive_probes_queued", "keepalive_ticks_congested", "heartbeat_frames_replaced",
    "relay_queue_expired_frames",
)
_STEAM_RECEIVE_TIMELINE_COUNTERS = (
    "sdk_receive_filtered_bytes",
    "receive_filtered_size_bytes", "receive_filtered_peer_bytes",
    "receive_filtered_header_bytes", "receive_filtered_lobby_bytes",
    "receive_unforwarded_bytes",
    "sdk_receive_queue_samples", "sdk_receive_queue_over_20ms",
    "receive_drain_budget_hits",
    "relay_lobby_work_ns", "relay_receive_work_ns", "relay_forward_work_ns", "relay_turns_over_5ms",
)
TIMELINE_COLUMNS = (
    "started_unix_ms", "ended_unix_ms", "map", "lobby_members",
    "steam_sent_bytes", "steam_received_bytes", "sdk_received_bytes", "adapter_peak_received_bytes",
    "quic_sent_bytes", "quic_received_bytes", "longest_frame_us", "gameplay_heartbeat_replies",
    "gameplay_heartbeat_max_rtt_us", "engine_bracket_us", "resident_session_us", "avatar_projection_us", "party_hud_us",
    "relay_queue_wait_over_20ms_frames", "quic_timer_late_over_20ms",
    *(f"snapshot_started_{trigger}" for trigger in _SNAPSHOT_TRIGGERS),
    *interaction_timing.INTERACTION_WINDOW_FIELDS,
    *(field for stage in UNREAL_SIZE_COUNTERS
      for field in (f"{stage}_unreal_packets", f"{stage}_unreal_packets_over_1024")),
    *_DISPATCH_TIMELINE_FIELDS,
    *_DISPATCH_TIMELINE_TOTALS,
    *_SNAPSHOT_TIMELINE_BYTES,
    "sent_unreal_frame_bytes", "received_unreal_frame_bytes",
    *_PACKET_TIMELINE_BYTES,
    "gameplay_heartbeat_replies_over_100_ms",
    *_HEARTBEAT_TIMELINE_COUNTERS,
    *_STEAM_RECEIVE_TIMELINE_COUNTERS,
    *interaction_timing.LOCAL_BRIDGE_WINDOW_FIELDS,
    "adapter_wifi_peak_received_bytes", "adapter_ethernet_peak_received_bytes",
)
MESSAGE_FIELDS = ("sent_messages", "sent_bytes", "received_messages", "received_bytes")
EMPTY_MESSAGE_COUNTS = (0, 0, 0, 0)
UNAVAILABLE_MESSAGE_COUNTS = (None, None, None, None)
LINK_COUNTERS = (
    "quic_datagrams_sent",
    "quic_datagrams_received",
    "quic_payload_bytes_sent",
    "quic_payload_bytes_received",
    "game_payload_bytes_queued",
    "game_wire_payload_bytes_queued",
    "game_wire_payload_bytes_received",
    "game_packets_compressed",
    "game_compact_packets_queued",
    "game_compact_packets_received",
    "game_fragments_queued",
    "game_fragments_saved_by_compression",
    "game_fragments_queued_native",
    "game_fragments_received",
    "game_fragments_received_native",
    "game_payload_bytes_delivered",
    "loot_motion_datagrams_queued",
    "loot_motion_datagrams_received",
    "loot_motion_bytes_queued",
    "loot_motion_bytes_received",
    "snapshot_requests_issued",
    "snapshot_requests_received",
    "snapshot_replies_queued",
    "snapshot_client_timeouts",
    "snapshot_priority_passes",
    "large_interaction_streams_queued",
    "large_interaction_priority_passes",
    "interaction_requests_compressed",
    "interaction_request_bytes_saved",
    "interaction_replies_compressed",
    "interaction_reply_bytes_saved",
    "snapshot_plaintext_bytes",
    "snapshot_encoded_bytes",
    "snapshot_received_bytes",
    "snapshot_responses_encoded",
    "snapshot_responses_decoded",
    "snapshot_responses_oversized",
    "snapshot_delta_responses",
    "snapshot_unchanged_responses",
    "snapshot_world_delta_responses",
    "snapshot_field_delta_responses",
    "snapshot_journal_deltas_encoded",
    "snapshot_journal_deltas_decoded",
    "snapshot_journal_delta_encoded_bytes",
    "snapshot_roster_deltas_encoded",
    "snapshot_roster_deltas_decoded",
    "snapshot_roster_delta_encoded_bytes",
    "relay_queue_departed_frames",
    "relay_queue_wait_total_ns",
    "relay_queue_wait_over_20ms_frames",
    "relay_queue_wait_over_50ms_frames",
    "relay_queue_evicted_frames",
    "relay_queue_expired_frames",
    "relay_queue_route_discarded_frames",
    "quic_timer_callbacks",
    "quic_timer_late_over_20ms",
    "quic_timer_late_over_100ms",
    "keepalive_probes_queued",
    "keepalive_probes_acked",
    "keepalive_ticks_congested",
    "heartbeat_frames_replaced",
    "keepalive_rtt_total_us",
    "keepalive_rtt_over_100ms",
)


@dataclass(slots=True)
class _Traffic:
    seconds: float = 0
    steam_covered_seconds: float = 0
    samples: int = 0
    sent_messages: int = 0
    sent_bytes: int = 0
    received_messages: int = 0
    received_bytes: int = 0
    peak_send_bps: int | None = None
    peak_receive_bps: int | None = None
    peak_sdk_receive_bps: int | None = None
    peak_heartbeat_rtt_us: int = 0
    link_activity: dict[str, int] = field(default_factory=dict)
    steam_activity: dict[str, int] = field(default_factory=dict)
    quic_packet_mix: dict[str, int] = field(default_factory=dict)
    by_peer: dict[str, dict[str, int]] = field(default_factory=dict)
    peak_send_interval: dict | None = None
    peak_receive_interval: dict | None = None
    peak_sdk_receive_interval: dict | None = None
    peak_adapter_receive_bps: int | None = None
    peak_adapter_receive_interval: dict | None = None
    frame_timing: dict[str, int | list[int]] = field(default_factory=dict)
    slowest_frame_interval: dict | None = None
    gameplay_heartbeat: dict[str, int] = field(default_factory=dict)
    slowest_gameplay_heartbeat_interval: dict | None = None
    snapshot_triggers: dict[str, int] = field(default_factory=dict)
    slowest_guest_wire_intervals: dict[str, dict] = field(default_factory=dict)

    def add(self, seconds, window_ms, counters, rtt, group, link_activity, steam_activity, peers, packet_mix,
            frame_timing, adapter_activity, heartbeat_window, snapshot_window, wire_window):
        self.seconds += seconds
        self.samples += 1
        sent, send_bytes, received, receive_bytes = counters if counters is not None else UNAVAILABLE_MESSAGE_COUNTS
        if counters is not None:
            self.steam_covered_seconds += seconds
            self.sent_messages += sent
            self.sent_bytes += send_bytes
            self.received_messages += received
            self.received_bytes += receive_bytes
        longest = (frame_timing or {}).get("longest", {}).get("interval_us", 0)
        previous_longest = (self.slowest_frame_interval or {}).get("frame_timing", {}).get("longest", {}).get("interval_us", 0)
        frame_peak = longest > previous_longest
        heartbeat_peak = heartbeat_window and heartbeat_window["max_rtt_us"] > self.gameplay_heartbeat.get("max_rtt_us", -1)
        send_bps = round(send_bytes * 8 / seconds) if send_bytes is not None else None
        receive_bps = round(receive_bytes * 8 / seconds) if receive_bytes is not None else None
        sdk_receive_bytes = steam_activity.get("sdk_receive_bytes", 0)
        sdk_receive_bps = round(sdk_receive_bytes * 8 / seconds)
        # A short final interval can still contain the slowest engine frame.
        send_peak = (seconds >= SAMPLE_SECONDS and send_bps is not None
                     and (self.peak_send_bps is None or send_bps > self.peak_send_bps))
        receive_peak = (seconds >= SAMPLE_SECONDS and receive_bps is not None
                        and (self.peak_receive_bps is None or receive_bps > self.peak_receive_bps))
        sdk_receive_peak = (seconds >= SAMPLE_SECONDS and sdk_receive_bytes > 0
                            and (self.peak_sdk_receive_bps is None or sdk_receive_bps > self.peak_sdk_receive_bps))
        adapter_receive_bps = (round(adapter_activity["busiest_receive_bytes"] * 8 / seconds)
                               if adapter_activity else None)
        adapter_peak = (seconds >= SAMPLE_SECONDS and adapter_receive_bps is not None
                        and (self.peak_adapter_receive_bps is None
                             or adapter_receive_bps > self.peak_adapter_receive_bps))
        wire_peaks = []
        for size, event in wire_window.items():
            prior = self.slowest_guest_wire_intervals.get(size)
            if prior is None or event["rtt_us"] > prior["guest_wire_peaks"][size]["rtt_us"]:
                wire_peaks.append(size)
        if send_peak or receive_peak or sdk_receive_peak or frame_peak or adapter_peak or heartbeat_peak or wire_peaks:
            interval = {"seconds": round(seconds, 3), "started_unix_ms": window_ms[0], "ended_unix_ms": window_ms[1],
                        "map": group[0], "lobby_members": group[1],
                        "sent_bytes": send_bytes, "received_bytes": receive_bytes, "heartbeat_rtt_us": rtt or None,
                        "link_activity": link_activity, "steam_activity": steam_activity, "by_peer": peers}
            if packet_mix:
                interval["quic_packet_mix"] = packet_mix
            if frame_timing:
                interval["frame_timing"] = frame_timing
            if adapter_activity:
                interval["adapter_activity"] = adapter_activity
            if heartbeat_window:
                interval["gameplay_heartbeat"] = heartbeat_window
            if snapshot_window:
                interval["snapshot_triggers"] = snapshot_window
            if wire_window:
                interval["guest_wire_peaks"] = wire_window
            for size in wire_peaks:
                self.slowest_guest_wire_intervals[size] = interval
            if send_peak:
                self.peak_send_bps = send_bps
                self.peak_send_interval = interval
            if receive_peak:
                self.peak_receive_bps = receive_bps
                self.peak_receive_interval = interval
            if sdk_receive_peak:
                self.peak_sdk_receive_bps = sdk_receive_bps
                self.peak_sdk_receive_interval = interval
            if frame_peak:
                self.slowest_frame_interval = interval
            if adapter_peak:
                self.peak_adapter_receive_bps = adapter_receive_bps
                self.peak_adapter_receive_interval = interval
            if heartbeat_peak:
                self.slowest_gameplay_heartbeat_interval = interval
        if heartbeat_window:
            for key in ("replies", "replies_over_100_ms"):
                self.gameplay_heartbeat[key] = self.gameplay_heartbeat.get(key, 0) + heartbeat_window[key]
            self.gameplay_heartbeat["max_rtt_us"] = max(self.gameplay_heartbeat.get("max_rtt_us", 0),
                                                       heartbeat_window["max_rtt_us"])
        for key, amount in (frame_timing or {}).items():
            if key == "interval_counts":
                totals = self.frame_timing.setdefault(key, [0] * (len(FRAME_INTERVAL_UPPER_US) + 1))
                for index, count in enumerate(amount):
                    totals[index] += count
            elif key != "longest":
                self.frame_timing[key] = self.frame_timing.get(key, 0) + amount
        self.peak_heartbeat_rtt_us = max(self.peak_heartbeat_rtt_us, rtt)
        for key, amount in link_activity.items():
            self.link_activity[key] = self.link_activity.get(key, 0) + amount
        for key, amount in (snapshot_window or {}).items():
            self.snapshot_triggers[key] = self.snapshot_triggers.get(key, 0) + amount
        for key, amount in steam_activity.items():
            self.steam_activity[key] = self.steam_activity.get(key, 0) + amount
        for key, amount in packet_mix.items():
            self.quic_packet_mix[key] = self.quic_packet_mix.get(key, 0) + amount
        for peer, amounts in peers.items():
            totals = self.by_peer.setdefault(peer, dict.fromkeys(MESSAGE_FIELDS, 0))
            for key, amount in amounts.items():
                totals[key] += amount

    def result(self):
        departed = self.link_activity.get("relay_queue_departed_frames", 0)
        wait = self.link_activity.get("relay_queue_wait_total_ns", 0)
        acknowledged = self.link_activity.get("keepalive_probes_acked", 0)
        heartbeat_rtt = self.link_activity.get("keepalive_rtt_total_us")
        steam_samples = self.steam_activity.get("sdk_receive_queue_samples", 0)
        steam_wait = self.steam_activity.get("sdk_receive_queue_total_us", 0)
        totals = asdict(self)
        if self.peak_sdk_receive_interval is None:
            del totals["peak_sdk_receive_bps"]
            del totals["peak_sdk_receive_interval"]
        if self.peak_adapter_receive_interval is None:
            del totals["peak_adapter_receive_bps"]
            del totals["peak_adapter_receive_interval"]
        if not self.quic_packet_mix:
            del totals["quic_packet_mix"]
        if not self.slowest_guest_wire_intervals:
            del totals["slowest_guest_wire_intervals"]
        if not self.gameplay_heartbeat:
            del totals["gameplay_heartbeat"]
            del totals["slowest_gameplay_heartbeat_interval"]
        if not self.frame_timing:
            del totals["frame_timing"]
            del totals["slowest_frame_interval"]
        elif counts := self.frame_timing.get("interval_counts"):
            frames = sum(counts)
            if frames:
                cumulative = tuple(accumulate(counts))
                for percentile in (95, 99):
                    # A percentile in the overflow bucket has no reported upper bound.
                    rank = (frames * percentile + 99) // 100
                    totals["frame_timing"][f"p{percentile}_upper_us"] = next(
                        (bound for bound, count in zip(FRAME_INTERVAL_UPPER_US, cumulative) if count >= rank), None)
        return {
            **totals,
            "seconds": round(self.seconds, 3),
            "steam_covered_seconds": round(self.steam_covered_seconds, 3),
            "mean_send_bps": round(self.sent_bytes * 8 / self.steam_covered_seconds) if self.steam_covered_seconds else None,
            "mean_receive_bps": round(self.received_bytes * 8 / self.steam_covered_seconds) if self.steam_covered_seconds else None,
            "peak_heartbeat_rtt_us": self.peak_heartbeat_rtt_us or None,
            "mean_heartbeat_rtt_us": round(heartbeat_rtt / acknowledged)
            if acknowledged and heartbeat_rtt is not None else None,
            "mean_relay_queue_wait_us": round(wait / departed / 1000) if departed else None,
            "mean_steam_receive_queue_us": round(steam_wait / steam_samples) if steam_samples else None,
        }


def _counter_delta(before, after, key):
    old = (before or {}).get(key)
    new = (after or {}).get(key)
    if type(old) is int and type(new) is int and 0 <= old <= new:
        return new - old
    return None


def _adapter_activity(before, after):
    if before is None or after is None:
        return {}
    deltas = []
    busiest_by_type = {}
    for interface in before.keys() & after.keys():
        old, new = before[interface], after[interface]
        if old.kind != new.kind or new.sent < old.sent or new.received < old.received:
            continue
        received = new.received - old.received
        deltas.append((new.sent - old.sent, received))
        busiest_by_type[new.kind] = max(busiest_by_type.get(new.kind, 0), received)
    if not deltas:
        return {}
    sent, received = zip(*deltas, strict=True)
    return {"sampled_interfaces": len(deltas), "sent_bytes": sum(sent), "received_bytes": sum(received),
            "busiest_receive_bytes": max(received), "busiest_receive_by_type": busiest_by_type}


class _Report:
    def __init__(self):
        self.total = _Traffic()
        self.groups = {}
        self.timeline = deque(maxlen=MAX_TIMELINE_INTERVALS)
        self.previous = None
        self.last_steam = None
        self.steam_gap_totals = Counter()
        self.steam_gap_seconds = 0.
        self.epoch_offset = time.time() - time.monotonic()

    def sample(self, now, frame, counters, pressure, peers=None, *, packet_mix=None, frame_timing=None,
               adapter_counters=None, heartbeat_window=None, snapshot_window=None, interaction_window=None,
               live_link=None):
        packets, lobby_members = (counters[:4], counters[4]) if counters is not None else (None, None)
        area = frame.get("game", {}).get("map")
        if (not frame.get("link_connected") or frame.get("state") not in ("hosting", "connected")
                or frame.get("awaiting_zone_guest") or not valid_campaign_package(area)):
            area = None
        group = area, lobby_members
        link_id, link_started, transport = live_link if live_link is not None else (None, None, frame.get("transport", {}))
        observation = frame.get("generation"), frame.get("zone_epoch")
        previous = self.previous
        if previous and now <= previous[0]:
            return
        self.previous = (now, group, observation, (link_id, transport), pressure, peers, packet_mix, adapter_counters)
        last_steam = self.last_steam
        if packets is not None:
            self.last_steam = now, packets
        if not previous:
            return
        (last_time, last_group, last_observation, (last_link_id, last_transport), last_pressure, last_peers,
         last_mix, last_adapters) = previous
        elapsed = now - last_time
        # A counter delta belongs to this window only when both boundaries are known.
        delta = None
        if packets is not None and last_steam is not None:
            steam_time, steam_packets = last_steam
            amounts = tuple(after - before for after, before in zip(packets, steam_packets, strict=True))
            if min(amounts) >= 0:
                if steam_time == last_time:
                    delta = amounts
                else:
                    self.steam_gap_totals.update(dict(zip(MESSAGE_FIELDS, amounts, strict=True)))
                    self.steam_gap_seconds += now - steam_time
        steam_activity = {key: after - before for key, before in (last_pressure or {}).items()
                          if (after := (pressure or {}).get(key, before)) > before}
        mix_available = last_mix is not None and packet_mix is not None
        mix_activity = ({key: after - last_mix.get(key, 0) for key, after in packet_mix.items()
                         if after > last_mix.get(key, 0)} if mix_available else {})
        peer_activity = {}
        if last_peers is not None:
            for peer, totals in (peers or {}).items():
                amounts = tuple(after - before for after, before in zip(
                    totals, last_peers.get(peer, EMPTY_MESSAGE_COUNTS), strict=True))
                if any(amounts) and min(amounts) >= 0:
                    peer_activity[peer] = dict(zip(MESSAGE_FIELDS, amounts, strict=True))
        activity = {}
        rtt = 0
        same_link = link_id is last_link_id and (link_id is not None or
                                                observation[0] and observation[0] == last_observation[0])
        new_link = link_id is not None and last_link_id is None and last_time <= link_started <= now
        if same_link or new_link:
            for key in LINK_COUNTERS:
                before, after = (0 if new_link else last_transport.get(key)), transport.get(key)
                if type(before) is int and type(after) is int and after >= before >= 0:
                    activity[key] = after - before
            if (area and group == last_group and observation == last_observation
                    and transport.get("keepalive_probes_acked", 0) > last_transport.get("keepalive_probes_acked", 0)):
                sample = transport.get("keepalive_rtt_us")
                if type(sample) is int and sample > 0:
                    rtt = sample
        adapters = _adapter_activity(last_adapters, adapter_counters)
        adapter_types = adapters.get("busiest_receive_by_type", {})
        if not (area or lobby_members or last_group[1] or any(delta or ()) or steam_activity or mix_activity
                or frame_timing or heartbeat_window or snapshot_window or interaction_window or activity or adapters):
            return
        if observation != last_observation or group != last_group:
            group = (area, None) if (observation == last_observation and area == last_group[0]
                                     and (lobby_members is None or last_group[1] is None)) else (None, None)
        if group not in self.groups and len(self.groups) >= MAX_GROUPS:
            group = None, None
        if group not in self.groups:
            self.groups[group] = _Traffic()
        window_ms = (round((last_time + self.epoch_offset) * 1000), round((now + self.epoch_offset) * 1000))
        sdk_received = _counter_delta(last_pressure, pressure, "sdk_receive_bytes")
        # Peers can align the same second even when it was only a peak on one PC.
        _, sent_bytes, _, received_bytes = delta if delta is not None else UNAVAILABLE_MESSAGE_COUNTS
        longest = (frame_timing or {}).get("longest", {})
        packet_sizes = []
        for keys in UNREAL_SIZE_COUNTERS.values():
            if mix_available:
                packet_sizes.extend((sum(mix_activity.get(key, 0) for key in keys), mix_activity.get(keys[-1], 0)))
            else:
                packet_sizes.extend((None, None))
        unreal_bytes = (None, None)
        if mix_available:
            unreal_bytes = (
                mix_activity.get("sent_unreal_compact_frame_bytes", 0)
                + mix_activity.get("sent_unreal_fragment_frame_bytes", 0),
                mix_activity.get("received_unreal_compact_frame_bytes", 0)
                + mix_activity.get("received_unreal_fragment_frame_bytes", 0),
            )
        self.timeline.append((
            *window_ms, *group, sent_bytes, received_bytes, sdk_received, adapters.get("busiest_receive_bytes"),
            activity.get("quic_payload_bytes_sent"), activity.get("quic_payload_bytes_received"),
            longest.get("interval_us"),
            (heartbeat_window or {}).get("replies"), (heartbeat_window or {}).get("max_rtt_us"),
            longest.get("engine_bracket_us"), longest.get("resident_session_us"), longest.get("avatar_projection_us"),
            longest.get("party_hud_us"), activity.get("relay_queue_wait_over_20ms_frames"),
            activity.get("quic_timer_late_over_20ms"),
            *((snapshot_window or {}).get(trigger, 0) if snapshot_window is not None else None
              for trigger in _SNAPSHOT_TRIGGERS),
            *((interaction_window or {}).get(field) for field in interaction_timing.INTERACTION_WINDOW_FIELDS),
            *packet_sizes,
            *(longest.get(field) for field in _DISPATCH_TIMELINE_FIELDS),
            *((frame_timing or {}).get(field) for field in _DISPATCH_TIMELINE_TOTALS),
            *(activity.get(field) for field in _SNAPSHOT_TIMELINE_BYTES),
            *unreal_bytes,
            *(mix_activity.get(field, 0) if mix_available else None for field in _PACKET_TIMELINE_BYTES),
            (heartbeat_window or {}).get("replies_over_100_ms"),
            *(activity.get(field) for field in _HEARTBEAT_TIMELINE_COUNTERS),
            *(_counter_delta(last_pressure, pressure, field) for field in _STEAM_RECEIVE_TIMELINE_COUNTERS),
            *((interaction_window or {}).get(field) for field in interaction_timing.LOCAL_BRIDGE_WINDOW_FIELDS),
            adapter_types.get("wifi"), adapter_types.get("ethernet"),
        ))
        wire_window = (interaction_window or {}).get("guest_wire_peaks", {})
        self.groups[group].add(elapsed, window_ms, delta, rtt, group, activity, steam_activity,
                               peer_activity, mix_activity, frame_timing, adapters, heartbeat_window, snapshot_window,
                               wire_window)
        self.total.add(elapsed, window_ms, delta, rtt, group, activity, steam_activity, peer_activity, mix_activity,
                       frame_timing, adapters, heartbeat_window, snapshot_window, wire_window)

    def result(self, role, version):
        report = {
            "schema": 1,
            "role": role,
            "version": version,
            "ended_unix": int(time.time()),
            "measurement": "silverfish_steam_message_bytes",
            "overall": self.total.result(),
            "sample_timeline": {
                "columns": TIMELINE_COLUMNS,
                "intervals": list(self.timeline),
                "omitted_intervals": self.total.samples - len(self.timeline),
            },
            "by_map_and_lobby_size": [{"map": area, "lobby_members": members, **traffic.result()}
                                     for (area, members), traffic in self.groups.items()],
        }
        if time.get_clock_info("monotonic").implementation == "QueryPerformanceCounter()":
            report["qpc_unix_offset_ms"] = round(self.epoch_offset * 1000, 3)
        if "interval_counts" in self.total.frame_timing:
            report["frame_interval_upper_us"] = FRAME_INTERVAL_UPPER_US
        if self.steam_gap_seconds:
            report["steam_traffic_across_gaps"] = {**self.steam_gap_totals, "seconds": round(self.steam_gap_seconds, 3)}
        return report


@asynccontextmanager
async def capture(work, run, transport, role):
    if work is None or run is None or not (work / ENABLE_FILE).is_file():
        yield
        return
    report = _Report()
    errors = {}

    def failed(source):
        errors[source] = errors.get(source, 0) + 1

    def capture_part(source, read, *args, **kwargs):
        try:
            return read(*args, **kwargs)
        except _CAPTURE_ERRORS:
            failed(source)

    frames = capture_part("frame_start", lambda: SteamFrameTiming.start(content_root(work) / SHIPPING))
    adapter_read = None

    async def sample_adapters():
        nonlocal adapter_read
        if adapter_read is not None:
            if not adapter_read.done():
                failed("adapters_timeout")
                return None
            # A late result does not describe the current window boundary.
            capture_part("adapters", adapter_read.result)
        loop = asyncio.get_running_loop()
        started = loop.time()
        adapter_read = capture_part("adapters", loop.run_in_executor, None, windows_adapters.byte_counters)
        if adapter_read is None:
            return None
        done, _ = await asyncio.wait((adapter_read,), timeout=ADAPTER_SAMPLE_BUDGET)
        if not done:
            failed("adapters_timeout")
            return None
        finished, adapter_read = adapter_read, None
        counters = capture_part("adapters", finished.result)
        if loop.time() - started > ADAPTER_SAMPLE_BUDGET:
            failed("adapters_timeout")
            return None
        return counters

    async def sample():
        adapters = await sample_adapters()
        frame = capture_part("status", resident_status, run) or {}
        counters = capture_part("traffic", transport.traffic_counters)
        pressure = capture_part("steam_sdk", transport.pressure_counters)
        peers = capture_part("peers", transport.peer_traffic_counters)
        mix = capture_part("quic", packet_mix) if packet_mix is not None else None
        timing = capture_part("frame_timing", frames.take) if frames is not None else None
        heartbeat = capture_part("heartbeat", interactions.take_heartbeat_window) if interactions is not None else None
        snapshots = capture_part("snapshots", interactions.take_snapshot_window) if interactions is not None else None
        actions = capture_part("action_window", interactions.take_interaction_window) if interactions is not None else None
        live_link = capture_part("link_counters", interactions.link_statistics) if interactions is not None else None
        capture_part("sample", report.sample, time.monotonic(), frame, counters, pressure, peers,
                     packet_mix=mix, frame_timing=timing, adapter_counters=adapters, heartbeat_window=heartbeat,
                     snapshot_window=snapshots, interaction_window=actions, live_link=live_link)

    async def watch():
        while True:
            await asyncio.sleep(SAMPLE_SECONDS)
            await sample()

    collectors = ExitStack()
    try:
        capture_part("peer_start", lambda: collectors.enter_context(transport.measure_peer_traffic()))
        packet_mix = capture_part("quic_start", lambda: collectors.enter_context(measure_quic_packet_mix()))
        interactions = capture_part("interactions_start", lambda: collectors.enter_context(interaction_timing.capture()))
        await sample()
        watcher = asyncio.create_task(watch())
        try:
            yield
        finally:
            watcher.cancel()
            with suppress(asyncio.CancelledError):
                await watcher
            await sample()
    finally:
        if adapter_read is not None:
            if adapter_read.done():
                capture_part("adapters", adapter_read.result)
            else:
                adapter_read.cancel()
        capture_part("collectors_close", collectors.close)
        if frames is not None:
            capture_part("frame_close", frames.close)
        total = report.total
        if total.samples or errors:
            # The opt-in report is written once after the session, outside the engine thread.
            result = capture_part("summary", report.result, role, transport.version)
            if result is not None:
                if interactions is not None:
                    if measured := capture_part("interactions", interactions.result):
                        result["interaction_timing"] = measured
                if errors:
                    result["capture_errors"] = errors
                with suppress(*_CAPTURE_ERRORS):
                    await asyncio.to_thread(write_json, work / REPORT_FILE, result)

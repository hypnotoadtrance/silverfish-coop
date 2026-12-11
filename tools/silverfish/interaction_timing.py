"""Bounded, opt-in timings for shared gameplay requests, local commands, and heartbeats."""

from bisect import bisect_left
from contextlib import contextmanager
from contextvars import ContextVar
from dataclasses import dataclass, field
from time import monotonic, perf_counter_ns, time_ns


_BOUNDS_US = (10_000, 25_000, 50_000, 75_000, 100_000, 150_000, 250_000, 500_000, 1_000_000)
INTERACTION_WINDOW_FIELDS = (
    "guest_interaction_replies", "guest_interactions_over_100_ms", "guest_interaction_round_trip_max_us",
    "host_interaction_queue_max_us", "host_interaction_settlement_max_us",
)
LOCAL_BRIDGE_WINDOW_FIELDS = (
    "local_bridge_queue_max_us", "local_bridge_reply_max_us", "local_bridge_busy",
)

_BRIDGE_CATEGORIES = {
    b"native-loot-roll-local": "container_roll_read",
    b"native-resident-crate-project": "container_projection",
    b"native-world-loot-frame": "world_loot_projection",
    b"native-loot-adopt-outcome": "container_settlement",
    b"native-loot-recover-outcome": "container_settlement",
    b"native-loot-claim": "pickup_settlement",
    b"native-loot-claim-recover": "pickup_settlement",
    b"native-resident-placed-pickup": "pickup_settlement",
    b"native-world-loot-present-claim": "pickup_projection",
    b"native-loose-pickup-present-claim": "pickup_projection",
    b"native-resident-placed-pickup-view": "placed_pickup_view",
    b"native-resident-placed-respawns": "pickup_respawn_scan",
    b"native-guest-ui-read-memory": "inventory_read",
    b"native-guest-ui-project-memory": "inventory_projection",
    b"native-stock-door-guest-interact": "door_settlement",
    b"native-stock-door-project": "door_projection",
    b"native-resident-stock-switch-report": "switch_settlement",
    b"native-resident-stock-switch-project": "switch_projection",
    b"native-resident-lockpick": "lockpick_settlement",
    b"native-resident-lockpick-project": "lockpick_projection",
}


def bridge_category(payload):
    if payload[32:33] != b"\t":
        return None
    header_end = payload.find(b"\n", 33, 97)
    if header_end == -1:
        header_end = 97
    argument = payload.find(b"\t", 33, header_end)
    return _BRIDGE_CATEGORIES.get(payload[33:header_end if argument == -1 else argument])


@dataclass
class _Durations:
    buckets: list[int] = field(default_factory=lambda: [0] * (len(_BOUNDS_US) + 1))
    total_us: int = 0
    max_us: int = 0
    max_ended_unix_ms: int | None = None
    accepted: int = 0
    refused: int = 0
    incomplete: int = 0

    def add(self, started_ns, ended_ns, accepted):
        if accepted is None:
            self.incomplete += 1
            return
        return self.add_elapsed((ended_ns - started_ns) // 1_000, accepted)

    def add_elapsed(self, elapsed_us, accepted):
        self.buckets[bisect_left(_BOUNDS_US, elapsed_us)] += 1
        self.total_us += elapsed_us
        if self.max_ended_unix_ms is None or elapsed_us > self.max_us:
            self.max_us = elapsed_us
            self.max_ended_unix_ms = time_ns() // 1_000_000
        self.accepted += accepted
        self.refused += not accepted
        return elapsed_us

    def result(self):
        count = self.accepted + self.refused
        return {"accepted": self.accepted, "refused": self.refused, "incomplete": self.incomplete,
                "buckets": self.buckets.copy(), "mean_us": round(self.total_us / count) if count else None,
                "max_us": self.max_us if count else None, "max_ended_unix_ms": self.max_ended_unix_ms}


@dataclass
class _Queued:
    category: str
    admitted_ns: int
    started_ns: int | None = None


@dataclass
class _WireDurations:
    durations: _Durations = field(default_factory=_Durations)
    request_bytes: int = 0
    reply_bytes: int = 0


class _Capture:
    def __init__(self):
        self.guest = {}
        self.guest_wire = {}
        self.queue = {}
        self.settlement = {}
        self.busy = {}
        self.pending = {}
        self.bridge_queue = {}
        self.bridge_reply = {}
        self.bridge_busy = {}
        self.heartbeat_window = {}
        self.snapshot_window = {}
        self.interaction_window = {}
        self.live_link = None

    def bind_link(self, statistics):
        self.live_link = object(), monotonic(), statistics

    def link_statistics(self):
        if self.live_link is None:
            return None
        identity, started_at, statistics = self.live_link
        return identity, started_at, statistics()

    def gameplay_heartbeat(self, elapsed_us):
        window = self.heartbeat_window
        if not window:
            window.update(replies=0, replies_over_100_ms=0, max_rtt_us=0)
        window["replies"] += 1
        window["replies_over_100_ms"] += elapsed_us > 100_000
        window["max_rtt_us"] = max(window["max_rtt_us"], elapsed_us)

    def take_heartbeat_window(self):
        window, self.heartbeat_window = self.heartbeat_window, {}
        return window

    def snapshot_started(self, trigger):
        self.snapshot_window[trigger] = self.snapshot_window.get(trigger, 0) + 1

    def take_snapshot_window(self):
        window, self.snapshot_window = self.snapshot_window, {}
        return window

    def take_interaction_window(self):
        window, self.interaction_window = self.interaction_window, {}
        return window

    @staticmethod
    def _record(table, category, started, ended, accepted):
        if category not in table:
            table[category] = _Durations()
        return table[category].add(started, ended, accepted)

    def _note_maximum(self, field, elapsed_us):
        if elapsed_us is not None:
            self.interaction_window[field] = max(self.interaction_window.get(field, 0), elapsed_us)

    async def guest_request(self, category, request):
        started = perf_counter_ns()
        accepted = None
        try:
            reply = await request
            accepted = reply.get("ok") is True
            return reply
        finally:
            elapsed = self._record(self.guest, category, started, perf_counter_ns(), accepted)
            if elapsed is not None:
                window = self.interaction_window
                window["guest_interaction_replies"] = window.get("guest_interaction_replies", 0) + 1
                window["guest_interactions_over_100_ms"] = window.get("guest_interactions_over_100_ms", 0) + (elapsed > 100_000)
                self._note_maximum("guest_interaction_round_trip_max_us", elapsed)

    def guest_wire_request(self, snapshot, request_bytes, reply_bytes, threshold, started, ended, accepted):
        if snapshot:
            size = "snapshot"
        elif accepted is None:
            size = "incomplete_interaction"
        elif request_bytes > threshold:
            size = "large_request_and_reply" if reply_bytes > threshold else "large_request"
        else:
            size = "large_reply" if reply_bytes > threshold else "small_interaction"
        row = self.guest_wire.get(size)
        if row is None:
            row = self.guest_wire[size] = _WireDurations()
        elapsed = row.durations.add(started, ended, accepted)
        row.request_bytes += request_bytes
        row.reply_bytes += reply_bytes
        if elapsed is not None:
            peaks = self.interaction_window.setdefault("guest_wire_peaks", {})
            prior = peaks.get(size)
            if prior is None or elapsed > prior["rtt_us"]:
                peaks[size] = {"rtt_us": elapsed, "request_bytes": request_bytes,
                               "reply_bytes": reply_bytes, "accepted": accepted}

    def host_busy(self, category):
        self.busy[category] = self.busy.get(category, 0) + 1

    def host_admitted(self, future, category):
        self.pending[future] = _Queued(category, perf_counter_ns())

    def host_started(self, future):
        if entry := self.pending.get(future):
            entry.started_ns = perf_counter_ns()
            elapsed = self._record(self.queue, entry.category, entry.admitted_ns, entry.started_ns, True)
            self._note_maximum("host_interaction_queue_max_us", elapsed)

    def host_returned(self, future, accepted):
        entry = self.pending.pop(future, None)
        if not entry:
            return
        if entry.started_ns is None:
            self._record(self.queue, entry.category, 0, 0, None)
            return
        elapsed = self._record(self.settlement, entry.category, entry.started_ns, perf_counter_ns(), accepted)
        self._note_maximum("host_interaction_settlement_max_us", elapsed)

    def local_bridge_deferred(self, category):
        self.bridge_busy[category] = self.bridge_busy.get(category, 0) + 1
        window = self.interaction_window
        window["local_bridge_busy"] = window.get("local_bridge_busy", 0) + 1

    def local_bridge_finished(self, category, elapsed_queue, elapsed_reply, *, submitted):
        for table, field, elapsed in (
            (self.bridge_queue, "local_bridge_queue_max_us", elapsed_queue),
            (self.bridge_reply, "local_bridge_reply_max_us", elapsed_reply),
        ):
            if table is self.bridge_reply and not submitted:
                continue
            duration = table.get(category)
            if duration is None:
                duration = table[category] = _Durations()
            if elapsed is None:
                duration.incomplete += 1
            else:
                duration.add_elapsed(elapsed, True)
                self._note_maximum(field, elapsed)

    def result(self):
        tables = {
            name: {category: duration.result() for category, duration in table.items()}
            for name, table in (("guest_round_trip", self.guest), ("host_queue_wait", self.queue),
                                ("host_settlement", self.settlement)) if table
        }
        if self.busy:
            tables["host_queue_busy"] = self.busy.copy()
        if self.guest_wire:
            tables["guest_wire_round_trip"] = {
                size: {**row.durations.result(), "request_bytes": row.request_bytes, "reply_bytes": row.reply_bytes}
                for size, row in self.guest_wire.items()
            }
        for name, stage in (("local_bridge_queue_wait", self.bridge_queue), ("local_bridge_reply_wait", self.bridge_reply)):
            if not stage:
                continue
            tables[name] = {}
            for category, duration in stage.items():
                row = duration.result()
                row["completed"] = row.pop("accepted")
                del row["refused"]
                tables[name][category] = row
        if self.bridge_busy:
            tables["local_bridge_busy"] = self.bridge_busy.copy()
        return {"bucket_upper_bounds_us": _BOUNDS_US, **tables} if tables else {}


active = ContextVar("interaction_timing", default=None)


@contextmanager
def capture():
    timing = _Capture()
    scope = active.set(timing)
    try:
        yield timing
    finally:
        active.reset(scope)

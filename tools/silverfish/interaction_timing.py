"""Bounded, opt-in timings for shared gameplay requests and heartbeats."""

from bisect import bisect_left
from contextlib import contextmanager
from contextvars import ContextVar
from dataclasses import dataclass, field
from time import perf_counter_ns, time_ns


_BOUNDS_US = (10_000, 25_000, 50_000, 75_000, 100_000, 150_000, 250_000, 500_000, 1_000_000)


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
        elapsed_us = (ended_ns - started_ns) // 1_000
        self.buckets[bisect_left(_BOUNDS_US, elapsed_us)] += 1
        self.total_us += elapsed_us
        if self.max_ended_unix_ms is None or elapsed_us > self.max_us:
            self.max_us = elapsed_us
            self.max_ended_unix_ms = time_ns() // 1_000_000
        self.accepted += accepted
        self.refused += not accepted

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
        self.heartbeat_window = {}
        self.snapshot_window = {}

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

    @staticmethod
    def _record(table, category, started, ended, accepted):
        if category not in table:
            table[category] = _Durations()
        table[category].add(started, ended, accepted)

    async def guest_request(self, category, request):
        started = perf_counter_ns()
        accepted = None
        try:
            reply = await request
            accepted = reply.get("ok") is True
            return reply
        finally:
            self._record(self.guest, category, started, perf_counter_ns(), accepted)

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
        row.durations.add(started, ended, accepted)
        row.request_bytes += request_bytes
        row.reply_bytes += reply_bytes

    def host_busy(self, category):
        self.busy[category] = self.busy.get(category, 0) + 1

    def host_admitted(self, future, category):
        self.pending[future] = _Queued(category, perf_counter_ns())

    def host_started(self, future):
        if entry := self.pending.get(future):
            entry.started_ns = perf_counter_ns()
            self._record(self.queue, entry.category, entry.admitted_ns, entry.started_ns, True)

    def host_returned(self, future, accepted):
        entry = self.pending.pop(future, None)
        if not entry:
            return
        if entry.started_ns is None:
            self._record(self.queue, entry.category, 0, 0, None)
            return
        self._record(self.settlement, entry.category, entry.started_ns, perf_counter_ns(), accepted)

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

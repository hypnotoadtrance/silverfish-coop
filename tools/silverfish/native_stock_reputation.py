"""Project host faction approval into the admitted guest's stock view."""

import asyncio
import contextlib
import re
import time

from .local_bridge import LocalCommandDeferred
from .resident_projection_retry import projection_binding


STATUS = "native-resident-reputation"
PROJECT = STATUS + "-project"
REPLY = STATUS + "-reply"
FRAME = "native_shared_reputation"
MAX_ROWS = 64
MAX_BODY = MAX_ROWS * ((256 + 1 + 11 + 1) + (3 + 1 + 11 + 1))
_FLAG = re.compile(r"Rep_[A-Za-z0-9_-]{1,252}")
_BYTE = re.compile(r"0|[1-9][0-9]{0,2}")
_POINTS = re.compile(r"0|-?[1-9][0-9]{0,9}")


def _valid_rows(encoded, key_pattern, *, faction=False):
    if encoded == "-":
        return True
    keys = set()
    rows = encoded.split(",") if isinstance(encoded, str) and len(encoded) < MAX_BODY else []
    if not 0 < len(rows) <= MAX_ROWS:
        return False
    for entry in rows:
        key, _, points = entry.partition(":")
        identity = key.lower()
        if (not key_pattern.fullmatch(key) or identity in keys or (faction and int(key) > 255)
                or not _POINTS.fullmatch(points) or not -(2**31) <= int(points) < 2**31):
            return False
        keys.add(identity)
    return True


def parse_status(flags, bonuses):
    if _valid_rows(flags, _FLAG) and _valid_rows(bonuses, _BYTE, faction=True):
        return flags, bonuses
    return None


def host_frame(host):
    game = host.last_game
    snapshot = game.get(STATUS)
    if not snapshot or not host.resident_native_host or game.get("state") != "hosting":
        return None
    return {"session": host.control.generation, "visit": host.zone_epoch, "map": game["map"],
            "flags": snapshot[0], "bonuses": snapshot[1]}


def parse_reply(raw, fields):
    row = raw[:-1].split("\t") if raw.endswith("\n") and len(raw) <= 2048 else []
    if len(row) != 10 or tuple(row[:8]) != (REPLY, "1", fields[0], *fields[2:]):
        raise RuntimeError("The native reputation receipt belonged to another visit")
    if row[8:] != ["accepted", "-"]:
        raise RuntimeError(row[9])


class GuestReputation:
    def __init__(self):
        self.scope = None
        self.applied = None
        self.task = None
        self.retry_after = 0

    async def close(self):
        if self.task is not None:
            self.task.cancel()
            with contextlib.suppress(asyncio.CancelledError):
                await self.task
        self.__init__()

    async def sync(self, client, active):
        visit_scope = client.stock_interaction_scope() if active else None
        binding = projection_binding(client, visit_scope)
        if binding is not None and (not isinstance(binding[1], str) or not re.fullmatch(r"[0-9a-f]{32}", binding[1])):
            binding = None
        if self.scope != binding:
            await self.close()
            self.scope = binding
        if self.task is not None:
            if not self.task.done():
                return
            self.applied, delay = await self.task
            self.task = None
            self.retry_after = time.monotonic() + delay
        if (binding is None or projection_binding(client, visit_scope) != binding
                or time.monotonic() < self.retry_after):
            return
        session, visit, area, _ = visit_scope
        frame = client.gameplay.get(FRAME)
        if (not isinstance(frame, dict) or tuple(frame.get(key) for key in ("session", "visit", "map"))
                != (session, visit, area) or time.monotonic() - client.gameplay_seen >= 3):
            return
        values = frame.get("flags"), frame.get("bonuses")
        if values == self.applied or parse_status(*values) is None:
            return
        self.task = asyncio.create_task(self._apply(client, binding, values))

    @staticmethod
    async def _apply(client, binding, values):
        visit, save, _ = binding
        if projection_binding(client, visit) != binding:
            return None, 0
        body = ("\n".join(values) + "\n").encode("ascii")
        try:
            await client.bridge.command(PROJECT, *visit, save, catalog_body=body,
                                        update_status=False, timeout=2, skip_if_busy=True)
        except LocalCommandDeferred:
            return None, .05
        except (OSError, RuntimeError, ValueError):
            return None, .75
        return values, 0

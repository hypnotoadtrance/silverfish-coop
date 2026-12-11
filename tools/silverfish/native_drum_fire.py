"""Carry the current stock drum fire presentation over the authenticated snapshot."""

import re
import time

from .local_bridge import LocalCommandDeferred
from .native_guest_drop_record import valid_id


KEY = "native_drum_fire"
VIEW = "native_drum_fire_view"
MAX_FIELDS = 4
MAX_PARTICLES = 64
MAX_FIELD_BYTES = 6400
MAX_RESIDENT_BYTES = MAX_FIELDS * (MAX_FIELD_BYTES + 1) + 11
RESIDENT = "native-resident-drum-fire-project"
REPLY = "native-resident-drum-fire-reply"
_CHUNK_BYTES = 960
_MAX_REVISION = 2**31 - 1
_NUMBER = re.compile(r"-?[0-9]+(?:\.[0-9]*)?")
_TRANSFORM_LIMITS = ((-1e7, 1e7),) * 3 + ((-360, 360),) * 3 + ((.001, 10),) * 3


def _values(text, limits):
    values = text.split(",")
    return len(values) == len(limits) and all(
        len(value) <= 15 and _NUMBER.fullmatch(value) and low <= float(value) <= high
        for value, (low, high) in zip(values, limits, strict=True)
    )


def _serial(value, maximum):
    return (type(value) is str and len(value) <= 10 and value.isascii() and value.isdecimal()
            and 0 < int(value) <= maximum)


def _fields(fields):
    if type(fields) is not list or len(fields) > MAX_FIELDS:
        return False
    seen_fields = set()
    for encoded in fields:
        if type(encoded) is not str or len(encoded) > MAX_FIELD_BYTES:
            return False
        chunks = encoded.split("|")
        if len(chunks) != 3:
            return False
        identity, center, content = chunks
        if not _serial(identity, _MAX_REVISION) or int(identity) in seen_fields or not _values(center, ((-1e7, 1e7),) * 2):
            return False
        seen_fields.add(int(identity))
        particles = content.split(";")
        if len(particles) > MAX_PARTICLES:
            return False
        seen_particles = set()
        for particle in particles:
            number, separator, transform = particle.partition(",")
            if (not separator or not _serial(number, MAX_PARTICLES) or int(number) in seen_particles
                    or not _values(transform, _TRANSFORM_LIMITS)):
                return False
            seen_particles.add(int(number))
    return True


def parse_host(revision, fields):
    if _serial(revision, _MAX_REVISION) and _fields(fields):
        return {"revision": int(revision), "fields": fields}


def host_frame(game, epoch):
    view = game.get(KEY)
    if game.get("state") == "hosting" and view and valid_id(epoch):
        return {"map": game["map"], "epoch": epoch, **view}


def resident_reply(raw, fields):
    row = raw.removesuffix("\n").split("\t") if raw.endswith("\n") and "\n" not in raw[:-1] else []
    if len(row) != 6 or row[:5] != [REPLY, "1", fields[0], fields[2], fields[4]]:
        raise RuntimeError("The ground fire reply belongs to another visit")
    return {VIEW: {"map": row[3], "epoch": row[4]}} if row[5] == "accepted" else {}


class ResidentPlayback:
    def __init__(self):
        self.applied = None
        self.retry = None

    async def project(self, client, frame, visit):
        if (visit is None or visit != client.stock_interaction_scope() or type(frame) is not dict
                or time.monotonic() - client.gameplay_seen >= 3):
            return
        session, epoch, area, pawn = visit
        revision, fields = frame.get("revision"), frame.get("fields")
        scope = client.last_game.get("save_scope")
        if (not valid_id(scope) or (area, epoch) != (frame.get("map"), frame.get("epoch"))
                or type(revision) is not int or not 0 < revision <= _MAX_REVISION or not _fields(fields)):
            return
        lease = visit, scope
        if self.applied and self.applied[0] == lease and revision <= self.applied[1]:
            return
        key = lease, revision
        if self.retry and self.retry[0] == key and time.monotonic() < self.retry[1]:
            return
        payload = f"{revision}:{'~'.join(fields) or '-'}"
        try:
            result = await client.bridge.command(RESIDENT, area, session, epoch, scope, pawn, payload,
                                                 timeout=.35, update_status=False, skip_if_busy=True)
        except LocalCommandDeferred:
            return
        except (OSError, ValueError, RuntimeError):
            result = {}
        if visit != client.stock_interaction_scope() or scope != client.last_game.get("save_scope"):
            return
        if result.get(VIEW) == {"map": area, "epoch": epoch}:
            self.applied, self.retry = key, None
        else:
            self.retry = key, time.monotonic() + .25


async def project(bridge, game, frame, epoch):
    area = game.get("map")
    if (game.get("state") != "connected" or type(frame) is not dict or not valid_id(epoch)
            or (frame.get("map"), frame.get("epoch")) != (area, epoch)):
        return game
    revision = frame.get("revision")
    if type(revision) is not int or not 0 < revision <= _MAX_REVISION:
        return game
    local = game.get(VIEW, {})
    if local.get("epoch") == epoch and local.get("revision", 0) >= revision:
        return game
    fields = frame.get("fields")
    if not _fields(fields):
        return game
    # Keep each argument within Bridge.command's limit while applying the view as one ticket.
    payload = "~".join(fields)
    chunks = [payload[offset:offset + _CHUNK_BYTES] for offset in range(0, len(payload), _CHUNK_BYTES)]
    return await bridge.command("native-drum-fire-view", area, epoch, str(revision), *chunks, timeout=1.5)

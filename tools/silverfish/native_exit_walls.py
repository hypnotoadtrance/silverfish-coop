"""Project nearby host-created exit blockers into the current guest visit."""

import re
import time

from .native_guest_drop_record import valid_id


KEY = "native-runtime-exit-walls"
PROJECT = "native-runtime-exit-walls-project"
MAX_PAYLOAD = 1536
_COORDINATE = re.compile(r"-?[0-9]{1,10}")
_LIMITS = (
    (-1_000_000_000, 1_000_000_000),
    (100, 1_000_000),
    (-36_000, 36_000),
)


def valid_shapes(payload):
    if payload == "-":
        return True
    if type(payload) is not str or not 0 < len(payload) <= MAX_PAYLOAD:
        return False
    rows = payload.split("|")
    if len(rows) > 12:
        return False
    previous = None
    for row in rows:
        fields = row.split(",")
        if len(fields) != 9 or any(_COORDINATE.fullmatch(value) is None for value in fields):
            return False
        shape = tuple(map(int, fields))
        if any(not _LIMITS[index // 3][0] <= value <= _LIMITS[index // 3][1]
               for index, value in enumerate(shape)) or previous is not None and previous >= shape:
            return False
        previous = shape
    return True


def parse_reply(raw, fields):
    expected = f"native-runtime-exit-walls-reply\t1\t{fields[0]}\t{fields[2]}\t{fields[4]}\taccepted\n"
    if raw != expected:
        raise RuntimeError("The runtime exit wall reply did not confirm the current guest visit")
    return {KEY: True}


class Playback:
    def __init__(self):
        self.attempted_scope = None
        self.applied = None
        self.next_attempt = 0.0

    async def project(self, client, frame, visit):
        now = time.monotonic()
        if (visit is None or client.stock_interaction_scope() != visit or now - client.gameplay_seen >= 1.5
                or not isinstance(frame, dict) or (frame.get("map"), frame.get("epoch")) != (visit[2], visit[1])):
            return
        save_scope = client.last_game.get("save_scope")
        shapes = frame.get("shapes")
        if not valid_id(save_scope):
            return
        scope = (visit, save_scope)
        key = (scope, shapes)
        if self.applied and key == self.applied[0] and (shapes == "-" or now < self.applied[1]):
            return
        if self.attempted_scope == scope and now < self.next_attempt:
            return
        if (shapes == "-" and self.attempted_scope != scope) or not valid_shapes(shapes):
            return
        self.attempted_scope = scope
        self.next_attempt = now + .2
        session, epoch, area, pawn = visit
        try:
            result = await client.bridge.command(PROJECT, area, session, epoch, save_scope, pawn, shapes,
                                                  timeout=.35, update_status=False, skip_if_busy=True)
        except (OSError, RuntimeError, ValueError):
            return
        if (result.get(KEY) is True and client.stock_interaction_scope() == visit
                and client.last_game.get("save_scope") == save_scope):
            self.applied = (key, time.monotonic() + 1.0)

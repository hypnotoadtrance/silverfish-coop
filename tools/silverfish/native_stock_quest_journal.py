"""Relay the canonical stock quest journal for the resident native session."""

import re
import time

from . import native_guest_inventory, native_inventory_layout, party
from .content_paths import actor_package, quest_id


CAPTURE = "native-stock-quest-journal-capture"
PROJECT = "native-stock-quest-journal-project"
REPLY = "native-stock-quest-journal-reply"
HEADER = "native-stock-quest-journal"
ROW = "native-stock-quest-row"
KEY = "native_stock_quest_journal"
MAX_ROWS = 128
PHOTO = "native-resident-stock-photo"
PHOTO_INPUT = PHOTO.encode("ascii") + b"\t"
PHOTO_RESULT = "native_resident_stock_photo"
PHOTO_VISIT = "native_stock_photo_visit"
_PHOTO_BODY_LIMIT = 578
_PHOTO_COMPONENT = re.compile(r"[A-Za-z0-9_][A-Za-z0-9_-]{0,95}")
_PHOTO_REFUSAL = re.compile(r"stock_photo_[a-z_]{1,48}")


class PhotoInput(native_inventory_layout.PersonalInput):
    action = PHOTO
    result_key = PHOTO_RESULT
    body_key = "target"
    affects_quest_journal = True


def _photo_target(body):
    if not isinstance(body, str) or not 0 < len(body) <= _PHOTO_BODY_LIMIT:
        return None
    fields = body.split("|")
    if (len(fields) == 3 and actor_package(fields[0]) and _PHOTO_COMPONENT.fullmatch(fields[1])
            and quest_id(fields[2])):
        return tuple(fields)
    return None


def parse_photo_input(raw):
    args = native_inventory_layout.scoped_input(raw, PHOTO_INPUT)
    return PhotoInput(*args) if args and _photo_target(args[2]) else None


def parse_photo_reply(raw, fields):
    row = raw[:-1].split("\t") if len(raw) <= 2048 and raw.endswith("\n") and raw.isascii() else ()
    if len(row) != 12 or len(fields) != 10 or tuple(row[:-1]) != (PHOTO + "-reply", "1", fields[0], *fields[2:]):
        raise RuntimeError("The stock photo reply did not match its request")
    outcome = row[-1]
    if outcome not in native_inventory_layout.ACCEPTED and not _PHOTO_REFUSAL.fullmatch(outcome):
        raise RuntimeError("The stock photo reply returned an unknown outcome")
    return {PHOTO_RESULT: outcome}


def _rows(records):
    rows = {}
    for record in records:
        if len(record) != 4 or record[0] != ROW or not quest_id(record[1]) or record[1] in rows:
            raise RuntimeError("The stock journal returned an invalid quest row")
        try:
            step, final = map(int, record[2:])
        except ValueError as error:
            raise RuntimeError("The stock journal returned an invalid quest step") from error
        if (record[2:] != [str(step), str(final)] or not -2_147_483_648 <= step <= 2_147_483_647
                or not 0 < final <= 2_147_483_647):
            raise RuntimeError("The stock journal returned an invalid quest step")
        rows[record[1]] = [step, final]
    return rows


def _encode(rows):
    return ",".join(f"{name}|{step}|{final}" for name, (step, final) in sorted(rows.items())) or "-"


def parse_reply(raw, fields):
    lines = [line.split("\t") for line in raw[:-1].split("\n")] if raw.endswith("\n") and len(raw) <= 32768 else []
    if not lines or len(lines[0]) != 9 or lines[0][:3] != [REPLY, "1", fields[0]]:
        raise RuntimeError("The stock journal receipt did not identify the request")
    _, _, _, role, area, visit, result, status, count = lines[0]
    if result != "accepted":
        raise RuntimeError(status or "The stock journal request was refused")
    if not 2 <= len(lines) <= MAX_ROWS + 2:
        raise RuntimeError("The stock journal receipt has an invalid row count")
    if fields[1] == PROJECT:
        wanted = 0 if fields[4] == "-" else len(fields[4].split(","))
        if ((role, area, visit, status, count, len(lines)) != (
                "connected", fields[3], fields[2], "applied", str(wanted), wanted + 2)
                or lines[1] != [HEADER + "-guest", visit, count]):
            raise RuntimeError("The stock guest journal receipt did not match its visit or applied rows")
        rows = _rows(lines[2:])
        if _encode(rows) != fields[4]:
            raise RuntimeError("The stock guest journal readback did not match the host rows")
        return {KEY: {"map": area, "epoch": visit, "rows": rows}}
    if ((role, area, visit, status, count) != ("hosting", fields[2], "-", "captured", "-")
            or lines[1] != [HEADER, str(len(lines) - 2)]):
        raise RuntimeError("The host journal receipt did not verify the requested world")
    return {KEY: {"map": area, "rows": _rows(lines[2:])}}


class HostView:
    def __init__(self):
        self.snapshot = None
        self.scope = None
        self.next_capture = 0.

    async def refresh(self, host, bridge):
        area, epoch = host.last_game.get("map"), host.zone_epoch
        if not area or not epoch or host.transitioning or host.last_game.get("state") != "hosting":
            return
        if self.scope != (area, epoch):
            self.scope, self.snapshot, self.next_capture = (area, epoch), None, 0.
        now = time.monotonic()
        if now < self.next_capture:
            return
        self.next_capture = now + 1
        try:
            reply = await bridge.command(CAPTURE, area, timeout=1)
        except (OSError, RuntimeError) as error:
            host.control.event("native_stock_quest_journal_unavailable", reason=str(error))
            return
        frame = reply[KEY]
        if (area, epoch) == (host.last_game.get("map"), host.zone_epoch) and not host.transitioning:
            self.snapshot = {**frame, "epoch": epoch}

    def frame(self, area, epoch):
        return self.snapshot if self.snapshot and (self.snapshot["map"], self.snapshot["epoch"]) == (area, epoch) else None

    async def record_photo(self, host, bridge, guest_id, character, operation, target):
        parsed = native_inventory_layout.scoped_target(target, _PHOTO_BODY_LIMIT)
        source = _photo_target(parsed[3]) if parsed else None
        if not source or not native_inventory_layout._token(operation):
            raise party.RuleError("stock_photo_invalid_target")
        session, epoch, sequence, body = parsed
        lookup = native_guest_inventory.HostSnapshots.visit
        visit = lookup(host, guest_id, character, session, epoch)
        native_visit = host.last_game.get(PHOTO_VISIT)
        if (visit is None or type(native_visit) is not int or native_visit <= 0
                or not host.resident_native_host or bridge.local_bridge is None
                or host.party.get("wipe") or time.monotonic() - host.last_seen > 3):
            raise party.RuleError("stock_photo_owner_unavailable")
        try:
            reply = await bridge.command(PHOTO, visit.area, operation, *source,
                                         str(native_visit), character, visit.pawn, timeout=2, update_status=False)
            outcome = reply[PHOTO_RESULT]
        except (OSError, RuntimeError, KeyError) as error:
            raise party.RuleError("stock_photo_reply_unavailable") from error
        if lookup(host, guest_id, character, session, epoch) != visit or host.last_game.get(PHOTO_VISIT) != native_visit:
            raise party.RuleError("stock_photo_owner_unavailable")
        self.next_capture = 0.
        if outcome not in native_inventory_layout.ACCEPTED:
            raise party.RuleError(outcome)
        return {PHOTO_RESULT: {"session": session, "visit": epoch, "map": visit.area, "character": character,
                "sequence": sequence, "operation_id": operation, "target": body, "status": outcome}}


class GuestView:
    def __init__(self):
        self.applied = None
        self.scope = None
        self.retry_at = 0.

    async def refresh(self, client):
        scope = client.stock_interaction_scope()
        if scope is None or time.monotonic() - client.gameplay_seen >= 2:
            return
        _, visit, area, _ = scope
        if self.scope != scope:
            self.scope, self.applied, self.retry_at = scope, None, 0.
        frame = client.gameplay.get("host_world", {}).get(KEY)
        if not isinstance(frame, dict) or (frame.get("map"), frame.get("epoch")) != (area, visit):
            return
        rows = frame.get("rows")
        if (not isinstance(rows, dict) or len(rows) > MAX_ROWS
                or any(not quest_id(name) or type(steps) is not list or len(steps) != 2
                       or type(steps[0]) is not int or not -2_147_483_648 <= steps[0] <= 2_147_483_647
                       or type(steps[1]) is not int or not 0 < steps[1] <= 2_147_483_647
                       for name, steps in rows.items())):
            return
        payload = _encode(rows)
        if self.applied == payload or time.monotonic() < self.retry_at:
            return
        try:
            await client.bridge.command(PROJECT, visit, area, payload, timeout=1)
        except (OSError, RuntimeError) as error:
            self.retry_at = time.monotonic() + 1
            client.control.event("native_stock_guest_journal_unavailable", reason=str(error))
            return
        if client.stock_interaction_scope() == scope:
            self.applied = payload

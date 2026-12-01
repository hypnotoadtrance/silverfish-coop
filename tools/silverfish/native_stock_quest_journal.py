"""Relay the canonical stock quest journal for the resident native session."""

import re
import time

from . import native_guest_inventory, native_inventory_layout, party
from .content_paths import TABLE_OBJECT_PATH_LIMIT, actor_package, quest_id, table_object_path


CAPTURE = "native-stock-quest-journal-capture"
PROJECT = "native-stock-quest-journal-project"
REPLY = "native-stock-quest-journal-reply"
HEADER = "native-stock-quest-journal"
ROW = "native-stock-quest-row"
KEY = "native_stock_quest_journal"
FLAG_ROW = "native-stock-dialogue-flag"
MAX_ROWS = 128
MAX_FLAGS = 128
MAX_EFFECTS = 8
_FLAG_NAME = re.compile(r"[A-Za-z0-9_][A-Za-z0-9_.-]{0,95}")
_INTEGER = re.compile(r"0|-?[1-9][0-9]{0,9}")
RUNTIME_ROW_LIMIT = 3 * 1024
RUNTIME_BODY_LIMIT = 16 * 1024
BODY_LIMIT = MAX_ROWS * (129 + TABLE_OBJECT_PATH_LIMIT) + RUNTIME_BODY_LIMIT + MAX_FLAGS * (96 + 15)
_RUNTIME_SOURCE = re.compile(r"~[\x20-\x2b\x2d-\x7b\x7d-\x7e]+")
PHOTO = "native-resident-stock-photo"
PHOTO_INPUT = PHOTO.encode("ascii") + b"\t"
PHOTO_RESULT = "native_resident_stock_photo"
PHOTO_VISIT = "native_stock_photo_visit"
_PHOTO_BODY_LIMIT = 578
_PHOTO_COMPONENT = re.compile(r"[A-Za-z0-9_][A-Za-z0-9_-]{0,95}")
_PHOTO_REFUSAL = re.compile(r"stock_photo_[a-z_]{1,48}")
DIALOGUE = "native-resident-stock-dialogue"
DIALOGUE_INPUT = DIALOGUE.encode("ascii") + b"\t"
DIALOGUE_RESULT = "native_resident_stock_dialogue"
_DIALOGUE_ACTIVATION_LIMIT = 288
_DIALOGUE_BODY_LIMIT = 896
_DIALOGUE_REFUSAL = re.compile(r"stock_dialogue_[a-z_]{1,48}")
DIALOGUE_TURNIN = "native-resident-dialogue-turnin"
DIALOGUE_TURNIN_INPUT = DIALOGUE_TURNIN.encode("ascii") + b"\t"
DIALOGUE_TURNIN_RESULT = "native_resident_dialogue_turnin"
DIALOGUE_TURNIN_LIMIT = 609


class PhotoInput(native_inventory_layout.PersonalInput):
    action = PHOTO
    result_key = PHOTO_RESULT
    body_key = "target"
    affects_quest_journal = True


class DialogueInput(native_inventory_layout.PersonalInput):
    action = DIALOGUE
    result_key = DIALOGUE_RESULT
    body_key = "activation"
    affects_quest_journal = True


class DialogueTurnIn(native_inventory_layout.PersonalInput):
    action = DIALOGUE_TURNIN
    result_key = DIALOGUE_TURNIN_RESULT
    body_key = "selection"
    affects_quest_journal = True


def dialogue_turnin_selection(body):
    if not isinstance(body, str) or len(body) > DIALOGUE_TURNIN_LIMIT:
        return None
    speaker, separator, quest = body.partition("|")
    kind, space, path = speaker.removeprefix("stream:").partition(" ")
    if (separator and space and len(speaker) <= 512 and re.fullmatch(r"[A-Za-z0-9_-]+_C", kind)
            and actor_package(path) and quest_id(quest)):
        return speaker, quest
    return None


def parse_dialogue_turnin_input(raw):
    fields = native_inventory_layout.scoped_input(raw, DIALOGUE_TURNIN_INPUT)
    return DialogueTurnIn(*fields) if fields and dialogue_turnin_selection(fields[2]) else None


def _dialogue_activation(body):
    if not isinstance(body, str) or len(body) > _DIALOGUE_ACTIVATION_LIMIT:
        return None
    fields = body.split("|")
    if (len(fields) == 3 and quest_id(fields[0]) and table_object_path(fields[1]) and fields[2].isascii()
            and fields[2].isdigit() and 0 < int(fields[2]) <= 2_147_483_647 and fields[2] == str(int(fields[2]))):
        return tuple(fields)
    return None


def _flag_name(name):
    if not isinstance(name, str) or not _FLAG_NAME.fullmatch(name):
        return False
    identity = name.lower()
    return identity != "none" and not identity.startswith(("player_", "rep_", "sfcoop_", "silverfishcoop_"))


def _integer(text):
    if not _INTEGER.fullmatch(text):
        return None
    value = int(text)
    return value if -(2**31) <= value < 2**31 else None


def _dialogue_effects(body):
    if not isinstance(body, str) or not body.startswith(("!flags|", "!rep|")) or len(body) > _DIALOGUE_BODY_LIMIT:
        return False
    kind, _, payload = body.partition("|")
    rows = payload.split(",")
    if len(rows) > MAX_EFFECTS:
        return False
    keys = set()
    for row in rows:
        key, _, text = row.partition(":")
        value = _integer(text)
        if value is None or key.lower() in keys:
            return False
        if kind == "!flags":
            if not _flag_name(key):
                return False
        else:
            faction = _integer(key)
            if faction is None or not 0 <= faction <= 255 or not value:
                return False
        keys.add(key.lower())
    return True


def _dialogue_outcome(body):
    return _dialogue_effects(body) if isinstance(body, str) and body.startswith("!") else _dialogue_activation(body)


def parse_dialogue_input(raw):
    fields = native_inventory_layout.scoped_input(raw, DIALOGUE_INPUT)
    return DialogueInput(*fields) if fields and _dialogue_outcome(fields[2]) else None


def parse_dialogue_reply(raw, fields):
    row = raw[:-1].split("\t") if len(raw) <= 2048 and raw.endswith("\n") and raw.isascii() else ()
    if len(row) != 10 or len(fields) != 8 or tuple(row[:-1]) != (DIALOGUE + "-reply", "1", fields[0], *fields[2:]):
        raise RuntimeError("The stock dialogue reply did not match its request")
    outcome = row[-1]
    if outcome not in native_inventory_layout.ACCEPTED and not _DIALOGUE_REFUSAL.fullmatch(outcome):
        raise RuntimeError("The stock dialogue reply returned an unknown outcome")
    return {DIALOGUE_RESULT: outcome}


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


def runtime_source(value):
    return (isinstance(value, str) and len(value) <= RUNTIME_ROW_LIMIT
            and _RUNTIME_SOURCE.fullmatch(value) is not None)


def _rows(records):
    rows, templates, displays, flags = {}, {}, {}, {}
    flag_keys = set()
    for record in records:
        if record[0] == FLAG_ROW:
            if len(record) != 3 or not _flag_name(record[1]) or record[1].lower() in flag_keys or len(flags) >= MAX_FLAGS:
                raise RuntimeError("The stock journal returned an invalid dialogue flag")
            name, raw = record[1:]
            points = _integer(raw) if raw != "-" else None
            if points is None and raw != "-":
                raise RuntimeError("The stock journal returned an invalid dialogue flag value")
            flags[name] = points
            flag_keys.add(name.lower())
            continue
        if len(rows) >= MAX_ROWS:
            raise RuntimeError("The stock journal returned too many quest rows")
        if (len(record) not in (4, 5) or record[0] != ROW or not quest_id(record[1]) or record[1] in rows
                or (len(record) == 5 and not (table_object_path(record[4]) or runtime_source(record[4])))):
            raise RuntimeError("The stock journal returned an invalid quest row")
        try:
            step, final = map(int, record[2:4])
        except ValueError as error:
            raise RuntimeError("The stock journal returned an invalid quest step") from error
        if (record[2:4] != [str(step), str(final)] or not -2_147_483_648 <= step <= 2_147_483_647
                or not 0 < final <= 2_147_483_647):
            raise RuntimeError("The stock journal returned an invalid quest step")
        rows[record[1]] = [step, final]
        if len(record) == 5:
            sources = displays if record[4].startswith("~") else templates
            sources[record[1]] = record[4]
    if sum(map(len, displays.values())) > RUNTIME_BODY_LIMIT:
        raise RuntimeError("The stock journal returned too much runtime display data")
    return {"rows": rows, **({"templates": templates} if templates else {}),
            **({"displays": displays} if displays else {}), **({"flags": flags} if flags else {})}


def _encode(rows, templates=None, displays=None, flags=None):
    sources = (templates or {}) | (displays or {})
    quests = [f"{name}|{step}|{final}" + (f"|{sources[name]}" if name in sources else "")
              for name, (step, final) in sorted(rows.items())]
    shared = [f"!{name}|{points if points is not None else '-'}" for name, points in sorted((flags or {}).items())]
    return ",".join(quests + shared) or "-"


def parse_reply(raw, fields, body=None):
    lines = [line.split("\t") for line in raw[:-1].split("\n")] if raw.endswith("\n") and len(raw) <= BODY_LIMIT + 16 * 1024 else []
    if not lines or len(lines[0]) != 9 or lines[0][:3] != [REPLY, "1", fields[0]]:
        raise RuntimeError("The stock journal receipt did not identify the request")
    _, _, _, role, area, visit, result, status, count = lines[0]
    if result != "accepted":
        raise RuntimeError(status or "The stock journal request was refused")
    if not 2 <= len(lines) <= MAX_ROWS + MAX_FLAGS + 2:
        raise RuntimeError("The stock journal receipt has an invalid row count")
    if fields[1] == PROJECT:
        payload = fields[4]
        if payload == "body":
            if not valid_body(body):
                raise RuntimeError("The stock journal projection did not have a valid request body")
            payload = body[:-1].decode("ascii")
        wanted = [] if payload == "-" else payload.split(",")
        applied = len(lines) - 2
        if ((role, area, visit, count) != ("connected", fields[3], fields[2], str(applied))
                or status not in {"applied", "partial"}
                or (applied == len(wanted) if status == "partial" else applied != len(wanted))
                or lines[1] != [HEADER + "-guest", visit, count]):
            raise RuntimeError("The stock guest journal receipt did not match its visit or applied rows")
        rows = _rows(lines[2:])
        encoded = _encode(rows["rows"], rows.get("templates"), rows.get("displays"), rows.get("flags"))
        if status == "applied":
            if encoded != payload:
                raise RuntimeError("The stock guest journal readback did not match the host rows")
        else:
            got = set() if encoded == "-" else set(encoded.split(","))
            if not got <= set(wanted) or any(entry.startswith("!") or entry.count("|") != 3
                                             for entry in set(wanted) - got):
                raise RuntimeError("The stock guest journal partial readback omitted a stock row or changed content")
            rows["partial"] = True
        return {KEY: {"map": area, "epoch": visit, **rows}}
    if ((role, area, visit, status, count) != ("hosting", fields[2], "-", "captured", "-")
            or lines[1] != [HEADER, str(len(lines) - 2)]):
        raise RuntimeError("The host journal receipt did not verify the requested world")
    return {KEY: {"map": area, **_rows(lines[2:])}}


def valid_body(body):
    return (isinstance(body, bytes) and 1 < len(body) <= BODY_LIMIT and body.isascii() and body.endswith(b"\n")
            and b"\n" not in body[:-1] and b"\r" not in body and b"\0" not in body)


class HostView:
    def __init__(self):
        self.dialogue_turnins = {}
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

    async def record_dialogue(self, host, bridge, guest_id, character, operation, target):
        parsed = native_inventory_layout.scoped_target(target, _DIALOGUE_BODY_LIMIT)
        if not parsed or not _dialogue_outcome(parsed[3]) or not native_inventory_layout._token(operation):
            raise party.RuleError("stock_dialogue_activation_invalid")
        session, epoch, sequence, activation = parsed
        lookup = native_guest_inventory.HostSnapshots.visit
        visit = lookup(host, guest_id, character, session, epoch)
        native_visit = host.last_game.get(PHOTO_VISIT)
        if (visit is None or type(native_visit) is not int or native_visit <= 0
                or not host.resident_native_host or bridge.local_bridge is None
                or host.party.get("wipe") or time.monotonic() - host.last_seen > 3):
            raise party.RuleError("stock_dialogue_scope_unavailable")
        try:
            reply = await bridge.command(DIALOGUE, visit.area, operation, activation,
                                         str(native_visit), character, visit.pawn, timeout=2, update_status=False)
            outcome = reply[DIALOGUE_RESULT]
        except (OSError, RuntimeError, KeyError) as error:
            raise party.RuleError("stock_dialogue_reply_unavailable") from error
        if lookup(host, guest_id, character, session, epoch) != visit or host.last_game.get(PHOTO_VISIT) != native_visit:
            raise party.RuleError("stock_dialogue_scope_unavailable")
        if outcome not in native_inventory_layout.ACCEPTED:
            raise party.RuleError(outcome)
        self.next_capture = 0.
        return {DIALOGUE_RESULT: {"session": session, "visit": epoch, "map": visit.area, "character": character,
                                 "sequence": sequence, "operation_id": operation, "activation": activation,
                                 "status": outcome}}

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
        templates = frame.get("templates", {})
        displays = frame.get("displays", {})
        if (not isinstance(templates, dict) or not templates.keys() <= rows.keys()
                or any(not table_object_path(path) for path in templates.values())
                or not isinstance(displays, dict) or not displays.keys() <= rows.keys() or templates.keys() & displays.keys()
                or any(not runtime_source(source) for source in displays.values())
                or sum(map(len, displays.values())) > RUNTIME_BODY_LIMIT):
            return
        flags = frame.get("flags", {})
        if (not isinstance(flags, dict) or len(flags) > MAX_FLAGS
                or any(not _flag_name(name) or (points is not None and
                       (type(points) is not int or not -(2**31) <= points < 2**31)) for name, points in flags.items())
                or len({name.lower() for name in flags}) != len(flags)):
            return
        payload = _encode(rows, templates, displays, flags)
        if self.applied == payload or time.monotonic() < self.retry_at:
            return
        try:
            if len(payload) > 1024:
                reply = await client.bridge.command(PROJECT, visit, area, "body", timeout=1,
                                                    catalog_body=(payload + "\n").encode("ascii"))
            else:
                reply = await client.bridge.command(PROJECT, visit, area, payload, timeout=1)
        except (OSError, RuntimeError) as error:
            self.retry_at = time.monotonic() + 1
            client.control.event("native_stock_guest_journal_unavailable", reason=str(error))
            return
        if client.stock_interaction_scope() == scope:
            report = reply.get(KEY) if isinstance(reply, dict) else None
            if isinstance(report, dict) and report.get("partial") is True:
                self.retry_at = time.monotonic() + 1
            else:
                self.applied = payload

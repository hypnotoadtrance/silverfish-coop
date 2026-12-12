"""Relay the canonical stock quest journal for the resident native session."""

import re
import time

from . import native_guest_inventory, native_inventory_layout, party
from .content_paths import TABLE_OBJECT_PATH_LIMIT, actor_package, asset_name, quest_id, table_object_path
from .local_bridge import LocalCommandDeferred, LocalCommandInvalidPayload, LocalCommandNotSubmitted
from .resident_projection_retry import projection_binding


CAPTURE = "native-stock-quest-journal-capture"
PROJECT = "native-stock-quest-journal-project"
PROJECT_HEADER_LIMIT = 1536
REPLY = "native-stock-quest-journal-reply"
HEADER = "native-stock-quest-journal"
ROW = "native-stock-quest-row"
KEY = "native_stock_quest_journal"
FLAG_ROW = "native-stock-dialogue-flag"
MAX_ROWS = 128
MAX_DIALOGUE_FLAGS = 128
MAX_FLAGS = MAX_DIALOGUE_FLAGS + MAX_ROWS
MAX_EFFECTS = 8
NOTE_ROW = "native-stock-journal-note"
_NOTES_UNAVAILABLE = "#~"
MAX_NOTES = 128
MAX_NOTE_BYTES = 4096
MAX_NOTE_BODY = 48 * 1024
MAX_NOTE_REPORT = MAX_NOTE_BYTES + len("!note|")
_NOTE_RESERVED = b"%;,|^@"
_FLAG_NAME = re.compile(r"[A-Za-z0-9_][A-Za-z0-9_.-]{0,95}")
_INTEGER = re.compile(r"0|-?[1-9][0-9]{0,9}")
RUNTIME_ROW_LIMIT = 3 * 1024
RUNTIME_BODY_LIMIT = 16 * 1024
BODY_LIMIT = (MAX_ROWS * (131 + TABLE_OBJECT_PATH_LIMIT + 96) + RUNTIME_BODY_LIMIT
              + MAX_FLAGS * (96 + 15) + MAX_NOTE_BODY)
_RUNTIME_SOURCE = re.compile(r"~[\x20-\x2b\x2d-\x7b\x7d-\x7e]+")
PHOTO = "native-resident-stock-photo"
PHOTO_INPUT = PHOTO.encode("ascii") + b"\t"
PHOTO_RESULT = "native_resident_stock_photo"
PHOTO_VISIT = "native_stock_photo_visit"
_PHOTO_REFERENCE_LIMIT = 768
_PHOTO_BODY_LIMIT = 384 + 1 + 96 + 1 + _PHOTO_REFERENCE_LIMIT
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
_ACTIVATION_RECEIPT_LIMIT = 16
_HOST_DIALOGUE_RECEIPT_LIMIT = 128


class PhotoInput(native_inventory_layout.PersonalInput):
    action = PHOTO
    result_key = PHOTO_RESULT
    body_key = "target"
    affects_quest_journal = True
    template_wait = "stock_photo_template_pending"


class DialogueInput(native_inventory_layout.PersonalInput):
    action = DIALOGUE
    result_key = DIALOGUE_RESULT
    body_key = "activation"
    affects_quest_journal = True
    template_wait = "stock_dialogue_template_pending"

    @property
    def journal_note(self):
        return self.body.startswith("!note|")

    @property
    def quest_activation(self):
        return not self.body.startswith("!")

    def verifies(self, proof, character, operation) -> bool:
        if not super().verifies(proof, character, operation):
            return False
        if self.journal_note:
            revision = proof.get("note_revision")
        elif self.quest_activation:
            revision = proof.get("activation_revision")
        else:
            return True
        return type(revision) is int and revision > 0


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
    if not isinstance(body, str) or not body.startswith(("!flags|", "!flagset|", "!flagadd|", "!rep|")) or len(body) > _DIALOGUE_BODY_LIMIT:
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
        if kind != "!rep":
            if not _flag_name(key):
                return False
        else:
            faction = _integer(key)
            if faction is None or not 0 <= faction <= 255 or not value:
                return False
        keys.add(key.lower())
    return True


def _plain_note_byte(byte):
    return 32 <= byte < 127 and byte not in _NOTE_RESERVED


def _note(code, minimum=1):
    if not isinstance(code, str) or not code.startswith("#") or len(code) > MAX_NOTE_BYTES or not code.isascii():
        return False
    text, image_marker, image = code[1:].partition("^")
    if image_marker and not asset_name(image):
        return False
    parts = text.split(";")
    if not minimum <= len(parts) - 1 <= 16:
        return False
    for part in parts:
        # Uppercase escapes stand for reserved delimiters, control bytes and UTF-8.
        index = 0
        raw = bytearray()
        while index < len(part):
            byte = ord(part[index])
            if byte == ord("%"):
                digits = part[index + 1:index + 3]
                if len(digits) != 2 or any(digit not in "0123456789ABCDEF" for digit in digits):
                    return False
                byte = int(digits, 16)
                if not byte or _plain_note_byte(byte):
                    return False
                index += 2
            elif not _plain_note_byte(byte):
                return False
            raw.append(byte)
            index += 1
        try:
            raw.decode("utf-8")
        except UnicodeDecodeError:
            return False
    return True


def _note_frame(notes):
    if notes == [_NOTES_UNAVAILABLE]:
        return True
    return (len(notes) <= MAX_NOTES and all(_note(note) for note in notes)
            and sum(map(len, notes)) <= MAX_NOTE_BODY)


def _runtime_trigger_rewards(body, forced):
    groups = body.split(";")
    if len(groups) != 5:
        return False
    amount, rep, adv, mode, flags = groups
    xp = _integer(amount)
    if (forced and (xp is None or xp < 0)) or (not forced and amount != "-"):
        return False
    flag_kind = {"m": "!flags|", "a": "!flagadd|", "r": "!flagset|"}.get(mode)
    return (flag_kind is not None and (forced or (rep, adv, flags) != ("-", "-", "-"))
            and all(value == "-" or _dialogue_effects("!rep|" + value) for value in (rep, adv))
            and (flags == "-" or _dialogue_effects(flag_kind + flags)))


def _dialogue_outcome(body):
    if isinstance(body, str) and body.startswith("!note|"):
        return _note(body[6:], minimum=2)
    if isinstance(body, str) and body.startswith("!aggro|"):
        return len(body[7:]) <= 384 and actor_package(body[7:]) is not None
    if isinstance(body, str) and body.startswith("!step|"):
        fields = body[6:].split("|")
        if (len(fields) not in (4, 5, 6, 7) or (len(fields) == 5 and not fields[4])
                or (len(fields) >= 5 and fields[4] and not table_object_path(fields[4]))):
            return False
        path, quest, source, destination = fields[:4]
        before, after = _integer(source), _integer(destination)
        if not quest_id(quest) or before is None or after is None:
            return False
        forced = (before, after) == (0, -7)
        if len(fields) == 7:
            required = _integer(fields[6])
            rewards = fields[5]
            return (actor_package(path) is not None and required is not None
                    and (forced or (0 < before < after and required in (-1, before)))
                    and ((not rewards and not forced) or _runtime_trigger_rewards(rewards, forced)))
        if len(fields) == 6:
            return (path == "-" and (forced or 0 < before < after)
                    and _runtime_trigger_rewards(fields[5], forced))
        if path == "-":
            return 0 < before < after
        return actor_package(path) is not None and (0 < before < after or forced)
    return _dialogue_effects(body) if isinstance(body, str) and body.startswith("!") else _dialogue_activation(body)


def parse_dialogue_input(raw):
    fields = native_inventory_layout.scoped_input(raw, DIALOGUE_INPUT, record_limit=MAX_NOTE_REPORT + 1024)
    return DialogueInput(*fields) if fields and _dialogue_outcome(fields[2]) else None


def parse_dialogue_reply(raw, fields):
    row = raw[:-1].split("\t") if len(raw) <= MAX_NOTE_REPORT + 1024 and raw.endswith("\n") and raw.isascii() else ()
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
    if len(fields) != 3 or not actor_package(fields[0]) or not _PHOTO_COMPONENT.fullmatch(fields[1]):
        return None
    if len(fields[2]) > _PHOTO_REFERENCE_LIMIT:
        return None
    reference, typed, report = fields[2].partition(";")
    quest, separator, source = reference.partition("#")
    flags_only = reference == "!flags"
    if (not flags_only and (not quest_id(quest) or separator and not table_object_path(source))
            or typed and not _photo_report(report, flags_only)):
        return None
    return tuple(fields)


def _photo_report(value, flags_only):
    groups = value.split(";")
    if len(groups) != 3:
        return False
    fields = groups[0].split(",")
    if len(fields) != 5 or fields[3] not in ("0", "1") or fields[4] not in ("a", "m"):
        return False
    before, increment, required = map(_integer, fields[:3])
    if flags_only:
        if (before, increment, required, fields[3]) != (0, 0, 0, "0") or groups[2] == "-":
            return False
    elif before is None or before < 1 or increment is None or increment < 1 or required not in (-1, before):
        return False
    for group in groups[1:]:
        if group == "-":
            continue
        rows = group.split(",")
        if len(rows) > MAX_DIALOGUE_FLAGS:
            return False
        keys = set()
        for row in rows:
            name, separator, points = row.partition(":")
            if not separator or not _flag_name(name) or name.lower() in keys or _integer(points) is None:
                return False
            keys.add(name.lower())
    return True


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


def _mounted_source(value):
    table, separator, fallback = value.partition("~")
    return table_object_path(table) and (not separator or runtime_source(separator + fallback))


def _rows(records):
    rows, templates, displays, flags, trackers = {}, {}, {}, {}, {}
    fallbacks = {}
    flag_keys = set()
    notes = []
    for record in records:
        if record[0] == NOTE_ROW:
            if len(record) != 2 or len(notes) >= MAX_NOTES:
                raise RuntimeError("The stock journal returned an invalid narrative page")
            notes.append(record[1])
            continue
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
        if not 4 <= len(record) <= 6 or record[0] != ROW or not quest_id(record[1]) or record[1] in rows:
            raise RuntimeError("The stock journal returned an invalid quest row")
        sources = record[4:]
        tracker = sources[-1][1:] if sources and sources[-1].startswith("!") else None
        if tracker is not None:
            sources = sources[:-1]
        if len(sources) > 1 or (sources and not (_mounted_source(sources[0]) or runtime_source(sources[0]))):
            raise RuntimeError("The stock journal returned an invalid quest row")
        try:
            step, final = map(int, record[2:4])
        except ValueError as error:
            raise RuntimeError("The stock journal returned an invalid quest step") from error
        if (record[2:4] != [str(step), str(final)] or not -2_147_483_648 <= step <= 2_147_483_647
                or not 0 < final <= 2_147_483_647):
            raise RuntimeError("The stock journal returned an invalid quest step")
        rows[record[1]] = [step, final]
        if sources:
            source = sources[0]
            if source.startswith("~"):
                displays[record[1]] = source
            else:
                table, separator, fallback = source.partition("~")
                templates[record[1]] = table
                if separator:
                    fallbacks[record[1]] = separator + fallback
        if tracker is not None:
            trackers[record[1]] = tracker
    if not _valid_trackers(trackers, rows, flags):
        raise RuntimeError("The stock journal returned an invalid quest tracker")
    if not _note_frame(notes):
        raise RuntimeError("The stock journal returned invalid narrative pages")
    if _runtime_bytes(displays, fallbacks) > RUNTIME_BODY_LIMIT:
        raise RuntimeError("The stock journal returned too much runtime display data")
    return {"rows": rows, **({"templates": templates} if templates else {}),
            **({"displays": displays} if displays else {}), **({"fallbacks": fallbacks} if fallbacks else {}),
            **({"flags": flags} if flags else {}),
            **({"notes": notes} if notes else {}), **({"trackers": trackers} if trackers else {})}


def _valid_trackers(trackers, rows, flags):
    return (isinstance(trackers, dict) and trackers.keys() <= rows.keys()
            and all(_flag_name(flag) and flag in flags and rows[quest][0] >= 0
                    and (flags[flag] is None or flags[flag] == rows[quest][0]) for quest, flag in trackers.items()))


def _runtime_bytes(displays, fallbacks):
    return sum(map(len, displays.values())) + sum(map(len, fallbacks.values()))


def _encode(rows, templates=None, displays=None, flags=None, notes=(), trackers=None, *, fallbacks=None):
    sources = (templates or {}) | (displays or {})
    for name, text in (fallbacks or {}).items():
        sources[name] += text
    trackers = trackers or {}
    quests = [f"{name}|{step}|{final}" + (f"|{sources[name]}" if name in sources else "")
              + (f"|!{trackers[name]}" if name in trackers else "")
              for name, (step, final) in sorted(rows.items())]
    shared = [f"!{name}|{points if points is not None else '-'}" for name, points in sorted((flags or {}).items())]
    return ",".join((*quests, *shared, *notes)) or "-"


def parse_reply(raw, fields, body=None):
    lines = [line.split("\t") for line in raw[:-1].split("\n")] if raw.endswith("\n") and len(raw) <= BODY_LIMIT + 16 * 1024 else []
    if not lines or len(lines[0]) != 9 or lines[0][:3] != [REPLY, "1", fields[0]]:
        raise RuntimeError("The stock journal receipt did not identify the request")
    _, _, _, role, area, visit, result, status, count = lines[0]
    if result != "accepted":
        raise RuntimeError(status or "The stock journal request was refused")
    if not 2 <= len(lines) <= MAX_ROWS + MAX_FLAGS + MAX_NOTES + 2:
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
                or applied > len(wanted) or status == "applied" and applied != len(wanted)
                or lines[1] != [HEADER + "-guest", visit, count]):
            raise RuntimeError("The stock guest journal receipt did not match its visit or applied rows")
        rows = _rows(lines[2:])
        encoded = _encode(rows["rows"], rows.get("templates"), rows.get("displays"), rows.get("flags"),
                          rows.get("notes", ()), rows.get("trackers"), fallbacks=rows.get("fallbacks"))
        if status == "applied":
            if encoded != payload:
                raise RuntimeError("The stock guest journal readback did not match the host rows")
        else:
            got = {entry for entry in encoded.split(",") if not entry.startswith("#")} if encoded != "-" else set()
            expected = {entry for entry in wanted if not entry.startswith("#")}
            notes = [entry for entry in wanted if entry.startswith("#")]
            displayed = rows.get("notes", [])
            omitted = [entry.split("|", 4) for entry in expected - got]
            # The only allowed change to a note is a texture that is still loading locally.
            missing_image = notes != displayed
            notes_match = len(notes) == len(displayed) and all(
                current == note or current == note.partition("^")[0] for note, current in zip(notes, displayed))
            # Native can read back every row while it is still using a cached
            # definition for a mounted table that has unloaded.
            if ((not omitted and not (missing_image or rows.get("templates") or rows.get("displays")))
                    or not notes_match or not got <= expected
                    or any(fields[0].startswith("!") or len(fields) < 4
                           or not (_mounted_source(fields[3]) or runtime_source(fields[3])) for fields in omitted)):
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
        self.snapshot = None
        self.scope = None
        self.next_capture = 0.
        self.note_revision = 0
        self.dialogue_receipts = {}
        self.activation_revision = 0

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
        note_revision = self.note_revision
        activation_revision = self.activation_revision
        try:
            reply = await bridge.command(CAPTURE, area, timeout=1)
        except (OSError, RuntimeError) as error:
            host.control.event("native_stock_quest_journal_unavailable", reason=str(error))
            return
        frame = reply[KEY]
        if (area, epoch) == (host.last_game.get("map"), host.zone_epoch) and not host.transitioning:
            self.snapshot = {**frame, "epoch": epoch}
            if note_revision:
                self.snapshot["note_revision"] = note_revision
            if activation_revision:
                self.snapshot["activation_revision"] = activation_revision

    def frame(self, area, epoch):
        return self.snapshot if self.snapshot and (self.snapshot["map"], self.snapshot["epoch"]) == (area, epoch) else None

    async def record_dialogue(self, host, bridge, guest_id, character, operation, target):
        parsed = native_inventory_layout.scoped_target(target, MAX_NOTE_REPORT)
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
        identity = guest_id, character, native_visit, target
        if (previous := self.dialogue_receipts.get(operation)) is not None:
            previous_identity, receipt = previous
            if previous_identity != identity:
                raise party.RuleError("operation_id_conflict")
            return {DIALOGUE_RESULT: receipt.copy()}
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
        receipt = {"session": session, "visit": epoch, "map": visit.area, "character": character,
                   "sequence": sequence, "operation_id": operation, "activation": activation, "status": outcome}
        if activation.startswith("!note|"):
            self.note_revision += 1
            receipt["note_revision"] = self.note_revision
        elif not activation.startswith("!"):
            self.activation_revision += 1
            receipt["activation_revision"] = self.activation_revision
        if len(self.dialogue_receipts) >= _HOST_DIALOGUE_RECEIPT_LIMIT:
            del self.dialogue_receipts[next(iter(self.dialogue_receipts))]
        self.dialogue_receipts[operation] = identity, receipt
        return {DIALOGUE_RESULT: receipt.copy()}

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
        self.retry_projection = None
        self.note_scope = None
        self.note_revision = 0
        self.checked_notes = []
        self.activation_scope = None
        self.activation_receipts = {}

    def expect_note(self, client, revision):
        binding = self._binding(client)
        if self.note_scope != binding:
            self.note_scope, self.note_revision = binding, 0
        self.note_revision = max(self.note_revision, revision)

    @staticmethod
    def _binding(client):
        return client.stock_interaction_scope(), client.last_game.get("save_scope")

    def settle_activation(self, client, sequence, revision):
        binding = self._binding(client)
        if self.activation_scope != binding:
            self.activation_scope = binding
            self.activation_receipts.clear()
        self.activation_receipts[sequence] = revision

    async def refresh(self, client):
        binding = self._binding(client)
        scope, save = binding
        if scope is None or not isinstance(save, str) or not party.REQUEST_ID.fullmatch(save) or time.monotonic() - client.gameplay_seen >= 2:
            return
        connection = projection_binding(client, scope)
        if connection is None:
            return
        session, visit, area, pawn = scope
        if self.scope != connection:
            self.scope, self.applied, self.retry_at, self.retry_projection = connection, None, 0., None
        if self.activation_scope != binding:
            self.activation_receipts.clear()
        frame = client.gameplay.get("host_world", {}).get(KEY)
        if not isinstance(frame, dict) or (frame.get("map"), frame.get("epoch")) != (area, visit):
            return
        if self.note_scope == binding and (type(frame.get("note_revision")) is not int
                                        or frame["note_revision"] < self.note_revision):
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
        fallbacks = frame.get("fallbacks", {})
        if (not isinstance(templates, dict) or not templates.keys() <= rows.keys()
                or any(not table_object_path(path) for path in templates.values())
                or not isinstance(displays, dict) or not displays.keys() <= rows.keys() or templates.keys() & displays.keys()
                or any(not runtime_source(source) for source in displays.values())
                or not isinstance(fallbacks, dict) or not fallbacks.keys() <= templates.keys()
                or any(not runtime_source(source) for source in fallbacks.values())
                or _runtime_bytes(displays, fallbacks) > RUNTIME_BODY_LIMIT):
            return
        flags = frame.get("flags", {})
        if (not isinstance(flags, dict) or len(flags) > MAX_FLAGS
                or any(not _flag_name(name) or (points is not None and
                       (type(points) is not int or not -(2**31) <= points < 2**31)) for name, points in flags.items())
                or len({name.lower() for name in flags}) != len(flags)):
            return
        trackers = frame.get("trackers", {})
        if not _valid_trackers(trackers, rows, flags):
            return
        notes = frame.get("notes", [])
        if not isinstance(notes, list):
            return
        if notes != self.checked_notes:
            if not _note_frame(notes):
                return
            self.checked_notes = notes.copy()
        revision = frame.get("activation_revision")
        settled = {}
        if self.activation_scope == binding:
            settled = {sequence: accepted for sequence, accepted in self.activation_receipts.items()
                       if not accepted or type(revision) is int and revision >= accepted}
        sequences = sorted(settled)[:_ACTIVATION_RECEIPT_LIMIT]
        receipt_ids = ",".join(map(str, sequences)) or "-"
        payload = _encode(rows, templates, displays, flags, notes, trackers, fallbacks=fallbacks)
        if self.applied == payload and not sequences:
            return
        projection = (payload, receipt_ids)
        if self.retry_projection == projection and time.monotonic() < self.retry_at:
            return
        scope_fields = (save, pawn, receipt_ids, session)
        header = "\t".join((PROJECT, visit, area, payload, *scope_fields))
        try:
            # Include the 32-byte command ID, its delimiter and the final newline.
            if len(payload) > 1024 or len(header.encode("utf-8")) + 34 > PROJECT_HEADER_LIMIT:
                reply = await client.bridge.command(PROJECT, visit, area, "body", *scope_fields, timeout=1,
                                                    skip_if_busy=not sequences,
                                                    catalog_body=(payload + "\n").encode("ascii"))
            else:
                reply = await client.bridge.command(PROJECT, visit, area, payload, *scope_fields, timeout=1,
                                                    skip_if_busy=not sequences)
        except LocalCommandDeferred:
            return
        except (OSError, RuntimeError, ValueError) as error:
            if self.scope != connection or projection_binding(client, scope) != connection:
                return
            # An uncertain command may already have replaced the journal. Even
            # the last confirmed host frame must be reapplied if it returns.
            if not isinstance(error, (LocalCommandNotSubmitted, LocalCommandInvalidPayload)):
                self.applied = None
            self.retry_at = time.monotonic() + 1
            self.retry_projection = projection
            client.control.event("native_stock_guest_journal_unavailable", reason=str(error))
            return
        if self.scope == connection and projection_binding(client, scope) == connection:
            if sequences and self.activation_scope == binding:
                for sequence in sequences:
                    if self.activation_receipts.get(sequence) == settled[sequence]:
                        self.activation_receipts.pop(sequence)
            report = reply.get(KEY) if isinstance(reply, dict) else None
            if isinstance(report, dict) and report.get("partial") is True:
                # A partial readback may already have changed the guest's journal.
                self.applied = None
                self.retry_at = time.monotonic() + 1
                self.retry_projection = (payload, "-")
            else:
                self.applied = payload
                self.retry_at = 0.
                self.retry_projection = None

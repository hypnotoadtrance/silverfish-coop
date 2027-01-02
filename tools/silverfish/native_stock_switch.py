"""Share stock switch positions, linked lights and alarms, and world prop power."""

import re
import time
from itertools import chain, islice

from . import native_inventory_layout, native_stock_door, party
from .content_paths import named_actor
from .local_bridge import LocalCommandDeferred, LocalCommandNotSubmitted, LocalCommandReplyUnavailable
from .native_map_preflight import valid_campaign_package
from .resident_projection_retry import ProjectionRetry, projection_binding


TAG = "native-stock-switch"
KEY = "native_stock_switches"
OBSERVED = "observed_at"
MEDIA_ORIGIN = "media_origin_ms"
MEDIA_CLOCK = "media_clock_ms"
_MAX_MEDIA_POSITION_MS = 12 * 60 * 60 * 1000
RETAINED = "native_stock_switch_retained"
RETAINED_TAG = "native-stock-switch-retained"
CENSUS = "native_stock_switch_census"
CENSUS_TAG = "native-stock-switch-census"
RETIRED = "native_stock_switch_retired"
RETIRED_TAG = "native-stock-switch-retired"
ABSENT_TAG = "native-stock-switch-absent"
UNAVAILABLE_TAG = "native-stock-switch-unavailable"
ACTION = TAG + "-interact"
IGNITE = TAG + "-ignite"
REPORT = TAG + "-report"
REPORT_BUSY = "stock_switch_report_bridge_busy"
LATCH_PENDING = "stock_switch_latch_pending"
PROJECT = TAG + "-project"
RELEASE_LOCAL = TAG + "-release-local"
RESIDENT_REPORT = "native-resident-stock-switch-report"
RESIDENT_PROJECT = "native-resident-stock-switch-project"
RESIDENT_INPUT = b"native-resident-stock-switch-press\t"
RESIDENT_COMMANDS = (RESIDENT_REPORT, RESIDENT_PROJECT, RELEASE_LOCAL)
ACTIONS = (ACTION, IGNITE, REPORT)
TARGET = "stock-switch:"
PROP_TARGET = "stock-prop-switch:"
IGNITION_TARGET = "stock-switch-ignite:"
OUTCOME_TARGET = "stock-switch-state:"
LINKED_OUTCOME_TARGET = "stock-linked-switch-state:"
_ACTOR = re.compile(r"[A-Za-z0-9_-]+_C (/[A-Za-z0-9_/-]+)\.([A-Za-z0-9_-]+):PersistentLevel\.[A-Za-z0-9_-]+")
_LAMP_STATES = {"intact", "broken", "removed"}
_TERMINAL_LAMP_STATES = {"broken", "removed"}
_MAX_POWER_ROWS = 240


def media_filename(filename):
    return (isinstance(filename, str) and filename.isprintable() and len(filename.encode("utf-8")) <= 128
            and bool(re.fullmatch(r'[^. \\/:*?"<>|][^\\/:*?"<>|]*\.(wav|mov|mp4)', filename)))


def actor_package(actor):
    match = _ACTOR.fullmatch(actor) if isinstance(actor, str) and len(actor) <= 384 else None
    if match and valid_campaign_package(match[1]):
        return match[1]
    return None


def target_actor(value):
    if isinstance(value, str):
        prefix, _, actor = value.partition(":")
        if prefix in (TARGET[:-1], PROP_TARGET[:-1]) and actor_package(actor):
            return actor
    return None


def input_target(value):
    if isinstance(value, str) and value.startswith(IGNITION_TARGET):
        actor = value[len(IGNITION_TARGET):]
        if actor_package(actor):
            return IGNITE, actor
    if actor := target_actor(value):
        return ACTION, actor
    return None


def local_outcome(value):
    if isinstance(value, str) and value.startswith((OUTCOME_TARGET, LINKED_OUTCOME_TARGET)):
        _, _, fields = value.partition(":")
        serial, _, rest = fields.partition(":")
        power, _, actor = rest.partition(":")
        if re.fullmatch(r"[0-9]{1,16}", serial) and 0 < int(serial) < 2**53 and power in ("0", "1") and actor_package(actor):
            return actor, power, serial
    return None


def linked_outcome(value):
    if isinstance(value, str) and value.startswith(LINKED_OUTCOME_TARGET):
        return local_outcome(value)
    return None


def independent_actor(target):
    if linked_outcome(target):
        return None
    if outcome := local_outcome(target):
        return outcome[0]
    if isinstance(target, str) and target.startswith((PROP_TARGET, IGNITION_TARGET)):
        if switch := input_target(target):
            return switch[1]
    return None


def _version(value):
    return type(value) is int and 0 <= value < 2**53


def parse_version(value):
    if not re.fullmatch(r"[0-9]{1,16}", value) or not _version(version := int(value)):
        raise ValueError("Invalid stock switch observation version")
    return version


def read_retired(data, fields):
    if (len(fields) != 4 or fields[1] != data.get("map") or data.get("state") != "hosting"
            or not actor_package(fields[2]) or not (version := parse_version(fields[3]))):
        raise ValueError("Invalid retired stock switch scope")
    entries = data.setdefault(RETIRED, {})
    if fields[2] in entries or len(entries) >= _MAX_POWER_ROWS:
        raise ValueError("Repeated or oversized retired stock switch view")
    entries[fields[2]] = version


def parse(fields, phase, area):
    observed = None
    if len(fields) > 9 and fields[-1].startswith("v="):
        observed = parse_version(fields[-1][2:])
        if not observed:
            raise ValueError("Invalid stock switch observation scope")
        fields = fields[:-1]
    origin = None
    if len(fields) == 11 and fields[-1].startswith("t="):
        origin = parse_version(fields[-1][2:])
        if not origin:
            raise ValueError("Invalid stock media origin")
        fields = fields[:-1]
    if (len(fields) not in (9, 10) or fields[1] != area or not (package := actor_package(fields[2]))
            or phase not in ("hosting", "connected") or fields[3] not in ("0", "1")):
        raise ValueError("Invalid stock switch frame")
    angles = [round(float(value), 2) for value in fields[4:7]]
    if not all(-360 <= value <= 360 for value in angles):
        raise ValueError("Invalid stock switch rotation")
    lights = {}
    for link in fields[8].split(";") if fields[8] != "-" else ():
        name, power, visible = link.split("|")
        if (not actor_package(name) or name in lights
                or power not in ("0", "1") or visible not in ("0", "1")):
            raise ValueError("Invalid linked light state")
        lights[name] = [power == "1", visible == "1"]
    state = {"powered": fields[3] == "1", "angles": angles, "panel": fields[7], "lights": lights}
    if len(fields) == 10:
        kind, _, extra = fields[9].partition("=")
        if kind == "door" and not lights and fields[7] == "-" and actor_package(extra):
            state["door"] = extra
        elif kind == "media" and state["powered"] and not lights and fields[7] == "-" and media_filename(extra):
            state["media"] = extra
        elif fields[9] in _LAMP_STATES:
            state["lamp"] = fields[9]
        else:
            raise ValueError("Invalid stock switch extension")
    if origin is not None:
        if "media" not in state:
            raise ValueError("Invalid stock media origin")
        state[MEDIA_ORIGIN] = origin
    if fields[0] == RETAINED_TAG and (phase != "hosting" or not observed or package == area or "door" in state
                                      or state["powered"] and state.get("lamp") in _TERMINAL_LAMP_STATES
                                      or lights or fields[7] != "-" or any(angles)):
        raise ValueError("Invalid retained stock power state")
    if observed is not None:
        state[OBSERVED] = observed
    return state


def state_payload(row):
    if OBSERVED in row:
        return {field: value for field, value in row.items() if field != OBSERVED}
    return row


def world_frame(game, epoch):
    rows, census, retired = game.get(KEY, {}), game.get(CENSUS), game.get(RETIRED, {})
    if not rows and census is None and not retired:
        return {}
    frame = {"map": game["map"], "epoch": epoch, "switches": rows}
    if census is not None:
        frame["sequence"] = census
    if retired:
        frame["retired"] = retired
    return frame


def _retired_version(frame, actor):
    retired = frame.get("retired")
    exact = retired.get(actor) if isinstance(retired, dict) else None
    legacy = frame.get("sequence")
    return max(exact if _version(exact) else -1, legacy if _version(legacy) else -1)


class HostView:
    def __init__(self):
        self.scope = None
        self.terminal = {}

    def observe(self, game, epoch):
        area = game.get("map")
        scope = area, epoch, game.get("save_scope")
        if scope != self.scope:
            self.terminal.clear()
            self.scope = scope
        if game.get("state") != "hosting":
            return
        retired = game.get(RETIRED, {})
        retained = game.get(RETAINED, {})
        if retired or retained:
            # The worker can miss a replacement actor's live frame before its room
            # unloads. Keep the old break only until newer evidence covers it.
            for actor, row in tuple(self.terminal.items()):
                version = row[OBSERVED]
                if retired.get(actor, 0) >= version or retained.get(actor, {}).get(OBSERVED, 0) > version:
                    del self.terminal[actor]
        live = game.get(KEY, {})
        for actor, row in chain(retained.items(), live.items()):
            if row.get("lamp") not in _TERMINAL_LAMP_STATES:
                if actor in live:
                    self.terminal.pop(actor, None)
                continue
            version = row.get(OBSERVED)
            if not _version(version) or not version or not (package := actor_package(actor)) or package == area:
                continue
            if retired.get(actor, 0) >= version or self.terminal.get(actor, {}).get(OBSERVED, 0) > version:
                continue
            if self.terminal.get(actor) == row:
                continue
            self.terminal.pop(actor, None)
            if len(self.terminal) == _MAX_POWER_ROWS:
                del self.terminal[next(iter(self.terminal))]
            self.terminal[actor] = row

    def frame(self, game, epoch):
        frame = world_frame(game, epoch)
        rows = frame.get("switches", {})
        room = _MAX_POWER_ROWS - len(rows)
        if (room <= 0 or game.get("state") != "hosting"
                or (game.get("map"), epoch, game.get("save_scope")) != self.scope):
            return frame
        # Give live devices and confirmed damage priority over unloaded independent devices.
        retained = {actor: self.terminal[actor] for actor in reversed(self.terminal) if actor not in rows}
        for actor, state in game.get(RETAINED, {}).items():
            older = retained.get(actor)
            if actor not in rows and (older is None or older[OBSERVED] < state[OBSERVED]):
                retained[actor] = state
        if not retained:
            return frame
        return {"map": game["map"], "epoch": epoch, **frame, "switches": rows | dict(list(retained.items())[:room])}


class GuestView:
    def __init__(self):
        self.scope = None
        self.receipts = {}
        self.streamed = {}
        self.project_cursor = 0
        self.projection_retry = ProjectionRetry(_MAX_POWER_ROWS)
        self.media_clock = None
        self.media_with_playhead = {}

    def note_media_clock(self, reply, received_at):
        stamp = reply.get(MEDIA_CLOCK)
        self.media_clock = ((reply["zone"], reply["zone_epoch"]), stamp, received_at) if _version(stamp) and stamp else None

    def media_position(self, origin, now, *, receipt_clock=None):
        for clock in (receipt_clock, self.media_clock):
            if clock is None:
                continue
            scope, published, received = clock
            # Host origin and publication use the same clock. Only local time
            # elapsed after receipt is measured on the guest.
            if scope == self.scope and 0 <= now - received < 3 and origin <= published:
                position = published - origin + int((now - received) * 1000)
                if position <= _MAX_MEDIA_POSITION_MS:
                    return str(position)
        return "-"

    def _visit(self, area, epoch):
        if (area, epoch) != self.scope:
            self.scope = area, epoch
            self.receipts.clear()
            self.streamed.clear()
            self.project_cursor = 0
            self.projection_retry.bind(None)

    def accept(self, gameplay, frame, area, epoch, actor):
        self._visit(area, epoch)
        row = frame["switches"][actor]
        observed = row.get(OBSERVED)
        current = gameplay.get(KEY, {})
        if (current.get("map"), current.get("epoch")) != self.scope:
            current = {"map": area, "epoch": epoch, "switches": {}}
        rows = current["switches"]
        known = rows.get(actor)
        if _version(observed):
            if known is not None and known.get(OBSERVED, 0) >= observed:
                # A local input can still need its exact acknowledgement.
                return {**frame, "switches": {actor: known}}
            if known is None and _retired_version(current, actor) >= observed:
                return None
            if actor not in self.receipts and len(self.receipts) >= _MAX_POWER_ROWS:
                del self.receipts[next(iter(self.receipts))]
            self.receipts[actor] = row
        gameplay[KEY] = {**current, "switches": rows | {actor: row}}
        return frame

    def reconcile(self, gameplay, area, epoch):
        self._visit(area, epoch)
        frame = gameplay.get(KEY, {"map": area, "epoch": epoch, "switches": {}})
        if (not isinstance(frame, dict) or (frame.get("map"), frame.get("epoch")) != self.scope
                or not isinstance(rows := frame.get("switches"), dict)):
            return
        if "retired" in frame or "sequence" in frame:
            for actor, row in tuple(self.streamed.items()):
                if actor not in rows and _retired_version(frame, actor) >= row[OBSERVED]:
                    del self.streamed[actor]
        for actor, row in rows.items():
            if (not isinstance(row, dict) or not _version(version := row.get(OBSERVED)) or not version
                    or self.streamed.get(actor) == row or not isinstance(actor, str)
                    or actor.partition(" ")[2].partition(".")[0] == area or not actor_package(actor)):
                continue
            self.streamed.pop(actor, None)
            if len(self.streamed) == _MAX_POWER_ROWS:
                del self.streamed[next(iter(self.streamed))]
            self.streamed[actor] = row
        for actor, row in tuple(self.receipts.items()):
            current = rows.get(actor)
            observed = current.get(OBSERVED, 0) if current is not None else _retired_version(frame, actor)
            if observed >= row[OBSERVED]:
                del self.receipts[actor]
        current = rows | self.receipts if self.receipts else rows
        # A bounded snapshot can omit a device while its local actor is unloaded.
        # Keep recent streamed confirmations available when that actor returns.
        room = max(0, 2 * _MAX_POWER_ROWS - len(current))
        omitted = dict(islice(((actor, self.streamed[actor]) for actor in reversed(self.streamed)
                               if actor not in current), room))
        if omitted or self.receipts:
            # The wire decoder still needs the snapshot as sent for its next delta.
            gameplay[KEY] = {**frame, "switches": current | omitted}

    async def project_resident(self, client, frame, *, sequence=None, exact_actor=None, receipt_clock=None):
        game = client.last_game
        visit = client.stock_interaction_scope()
        scope = projection_binding(client, visit)
        if scope is None or not isinstance(frame, dict) or game.get("native_resident_guest_status") is not True:
            return game
        session, epoch, area, pawn = visit
        save = scope[1]
        if ((frame.get("map"), frame.get("epoch")) != (area, epoch)
                # Leave room for immediate receipts and confirmed streamed devices.
                or not isinstance(rows := frame.get("switches"), dict) or len(rows) > 2 * _MAX_POWER_ROWS
                or not isinstance(save, str) or not party.REQUEST_ID.fullmatch(save)):
            return game
        self._visit(area, epoch)
        if self.projection_retry.scope != scope:
            self.media_with_playhead.clear()
        self.projection_retry.bind(scope)
        now = time.monotonic()
        acknowledgement = sequence if isinstance(sequence, str) and sequence.isdecimal() else "-"
        context = "@".join((session, epoch, save, pawn))
        args = [area, context, acknowledgement]
        size = len("\t".join(("0" * 32, RESIDENT_PROJECT, *args)).encode("utf-8")) + 1
        local = game.get(KEY, {})
        candidates = list(rows.items()) if exact_actor is None else [(exact_actor, rows.get(exact_actor))]
        if exact_actor is None and sequence is None:
            candidates.extend((actor, None) for actor, applied in local.items()
                              if actor not in rows and 0 < applied.get(OBSERVED, 0) <= _retired_version(frame, actor))
        if not candidates:
            return game
        batch = []
        start = self.project_cursor % len(candidates) if exact_actor is None else 0
        next_cursor = None
        for index in range(len(candidates)):
            actor, state = candidates[(start + index) % len(candidates)]
            if not actor_package(actor):
                continue
            playback, position = None, "-"
            if state is None and actor not in rows and exact_actor is None:
                row = f"{actor}|0|absent|{_retired_version(frame, actor)}"
            else:
                if (not isinstance(state, dict) or type(state.get("powered")) is not bool
                        or state.get("door") or state.get("lights")
                        or not _version(version := state.get(OBSERVED)) or not version):
                    continue
                applied = local.get(actor)
                unchanged = (sequence is None and applied is not None and applied.get(OBSERVED, version) >= version
                             and state_payload(state) == state_payload(applied))
                condition = state.get("lamp", "-")
                if condition != "-" and condition not in _LAMP_STATES:
                    continue
                if "media" in state:
                    if condition != "-" or not state["powered"] or not media_filename(state["media"]):
                        continue
                    condition = "media=" + state["media"]
                if MEDIA_ORIGIN in state:
                    origin = state[MEDIA_ORIGIN]
                    if "media" not in state or not _version(origin) or not origin:
                        continue
                    playback = state["media"], origin
                    if not unchanged or self.media_with_playhead.get(actor) != playback:
                        position = self.media_position(origin, now, receipt_clock=receipt_clock)
                # A power receipt can precede a qualified host clock. Give native
                # the playhead once even if the power and media still match.
                if unchanged and position == "-":
                    continue
                if (exact_actor is None and sequence is None
                        and self.projection_retry.waiting(actor, state, now)):
                    continue
                row = "|".join((actor, str(int(state["powered"])), condition, str(version)))
                if playback is not None:
                    row += f"|{origin}:{position}"
            row_size = len(row.encode("utf-8")) + 1
            if size + row_size > 1536:
                break
            size += row_size
            args.append(row)
            batch.append((actor, state, playback, position))
            if exact_actor is None:
                next_cursor = start + index + 1
            if len(args) == 11:
                break
        if len(args) == 3:
            return game
        periodic = exact_actor is None and sequence is None
        options = {"timeout": .35, "skip_if_busy": True} if periodic else {"timeout": 2}
        try:
            reply = await client.bridge.command(RESIDENT_PROJECT, *args, update_status=False, **options)
        except LocalCommandDeferred:
            return client.last_game
        if client.last_game is not game or projection_binding(client, visit) != scope:
            return client.last_game
        if not native_stock_door.matches_local_scope(game, reply) or reply["sequence"] < game.get("sequence", 0):
            return game
        retired = reply.get("retired_switches", ())
        if self.projection_retry.scope == scope:
            if next_cursor is not None:
                self.project_cursor = next_cursor
            unavailable = reply.get("unavailable_switches", ())
            deadline = time.monotonic() + self.projection_retry.delay
            for actor, state, playback, position in batch:
                self.projection_retry.record(actor, state, actor in unavailable, deadline)
                if actor in retired:
                    self.media_with_playhead.pop(actor, None)
                elif actor in reply[KEY]:
                    if position != "-":
                        if actor not in self.media_with_playhead and len(self.media_with_playhead) == _MAX_POWER_ROWS:
                            del self.media_with_playhead[next(iter(self.media_with_playhead))]
                        self.media_with_playhead[actor] = playback
                    elif self.media_with_playhead.get(actor) != playback or actor not in local:
                        self.media_with_playhead.pop(actor, None)
        return {**game, KEY: {actor: row for actor, row in (local | reply[KEY]).items() if actor not in retired}}



def parse_resident_reply(raw, fields):
    values = [row.split("\t") for row in raw.splitlines()] if len(raw) <= 12_288 and raw.endswith("\n") else []
    if (not values or len(values[0]) != 9 or fields[1] not in RESIDENT_COMMANDS
            or values[0][:3] != ["native-resident-stock-switch-reply", "1", fields[0]]):
        raise RuntimeError("The native power receipt did not match the command")
    _, _, nonce, phase, area, sample, pawn, status, reason = values[0]
    host = fields[1] == RESIDENT_REPORT
    expected = "hosting" if host else "connected"
    if (phase != expected or status not in ("accepted", "error") and not (host and status == "replayed")
            or not valid_campaign_package(area)):
        raise RuntimeError("The native power receipt did not match the active world")
    if status == "error":
        raise RuntimeError(reason or "stock_switch_unavailable")
    sequence = parse_version(sample)
    if not sequence or not named_actor(area, pawn, "Player_FP_C"):
        raise RuntimeError("The native power receipt did not match the local seat")
    if host and len(fields) == 8 and fields[7] == area:
        requested = {fields[4]: (fields[5], None, None)}
    elif fields[1] == RESIDENT_PROJECT and len(fields) >= 6 and fields[2] == area:
        requested = {}
        for value in fields[5:]:
            actor, powered, condition, _, *clock = value.split("|")
            requested[actor] = powered, condition, parse_version(clock[0].split(":", 1)[0]) if clock else None
        if fields[3].rsplit("@", 1)[-1] != pawn:
            raise RuntimeError("The power projection returned a different guest")
    elif fields[1] == RELEASE_LOCAL and fields[3] == area:
        requested = {}
    else:
        raise RuntimeError("The native power receipt did not match the active command")
    observed, retired, unavailable = {}, set(), set()
    for row in values[1:]:
        if (len(row) < 3 or row[2] not in requested or row[2] in observed
                or row[2] in retired or row[2] in unavailable):
            raise RuntimeError("The native power receipt returned an unexpected device")
        power, condition, origin = requested[row[2]]
        if row[0] == ABSENT_TAG and condition == "absent" and row[1] == area and len(row) == 3:
            retired.add(row[2])
            continue
        if (row[0] == UNAVAILABLE_TAG and fields[1] == RESIDENT_PROJECT and condition != "absent"
                and row[1] == area and len(row) == 3 and actor_package(row[2])):
            unavailable.add(row[2])
            continue
        if row[0] != TAG:
            raise RuntimeError("The native power receipt returned an unexpected device")
        state = parse(row, phase, area)
        applied = "media=" + state["media"] if "media" in state else state.get("lamp", "-")
        if (state["powered"] is not (power == "1") or condition is not None
                and (applied != condition or state.get(MEDIA_ORIGIN) != origin)):
            raise RuntimeError("The native power receipt did not verify the requested state")
        observed[row[2]] = state
    if host and (observed.keys() != requested.keys() or any(OBSERVED not in row for row in observed.values())):
        raise RuntimeError("The host did not read back the requested device")
    result = {"map": area, "state": phase, "sequence": sequence, native_stock_door.LOCAL_SCOPE: pawn,
              KEY: observed, "ack": {"id": nonce, "result": "accepted", "message": "stock switch report applied"}}
    if status == "replayed":
        result["replayed"] = True
    if retired:
        result["retired_switches"] = retired
    if unavailable:
        result["unavailable_switches"] = unavailable
    return result

def merge_readback(game, actor, row):
    version = row.get(OBSERVED)
    if _version(version):
        live = game.get(KEY, {}).get(actor, {})
        retained = game.get(RETAINED, {}).get(actor, {})
        if (version < max(live.get(OBSERVED, 0), retained.get(OBSERVED, 0))
                or version <= game.get(RETIRED, {}).get(actor, 0)):
            return game
    updated = {**game, KEY: {**game.get(KEY, {}), actor: row}}
    door = row.get("door")
    if door:
        name = door if native_stock_door.actor_map(door) == game["map"] else native_stock_door.STREAM_PREFIX + door
        hinges = game.get(native_stock_door.KEY, {})
        if name in hinges:
            updated[native_stock_door.KEY] = {**hinges, name: {**hinges[name], "locked": row["powered"]}}
    return updated


async def interact(host, bridge, character, requested, operation, action=ACTION):
    epoch, _, actor = requested.partition("@") if isinstance(requested, str) else ("", "", "")
    power = None
    message = "stock switch interaction dispatched"
    if action == REPORT:
        actor, _, power = actor.rpartition("@")
        if power not in ("0", "1"):
            raise party.RuleError("stock_switch_state_unavailable")
        message = "stock switch report applied"
    game = host.last_game
    member = host.native_recipients().get(character, {})
    player = host.party["players"].get(character)
    row = game.get(KEY, {}).get(actor)
    if (action not in ACTIONS or action == IGNITE and (not row or row.get("lamp") != "intact")
            or not epoch or epoch != host.zone_epoch or not actor_package(actor)
            or game.get("state") != "hosting" or host.transitioning
            or host.stopping or host.native_checkpoint_unsafe or not member.get("connected")
            or not player or player["downed"] or host.party["wipe"]
            or character in host.party["pending_spawns"] or not party.REQUEST_ID.fullmatch(operation)):
        raise party.RuleError("stock_switch_scope_unavailable")
    fingerprint = [action, requested, None]
    receipts = host.party["receipts"].setdefault(character, [])
    for receipt in receipts:
        if receipt["id"] == operation:
            if receipt["request"] != fingerprint:
                raise party.RuleError("operation_id_conflict")
            return _timed_interaction(receipt["result"], actor)
    resident_report = action == REPORT and getattr(host, "resident_native_host", False)
    try:
        if resident_report:
            snapshot = await bridge.command(RESIDENT_REPORT, member["pawn"], character, actor, power, operation, game["map"],
                                            timeout=3, update_status=False)
        else:
            arguments = (actor, member["pawn"]) if power is None else (actor, member["pawn"], power)
            snapshot = await bridge.command(action, *arguments, timeout=3)
    except (LocalCommandNotSubmitted, LocalCommandReplyUnavailable, TimeoutError) as error:
        if resident_report:
            raise party.RuleError(REPORT_BUSY) from error
        raise
    except RuntimeError as error:
        if str(error).startswith("stock_switch_") or str(error) == "operation_id_conflict":
            raise party.RuleError(str(error)) from error
        raise
    row = snapshot.get(KEY, {}).get(actor)
    acknowledgement = snapshot.get("ack", {}).get("message")
    pending = action == ACTION and row and "door" in row and acknowledgement == "stock latch interaction dispatched"
    if ((snapshot.get("state"), snapshot.get("map")) != ("hosting", game["map"]) or row is None
            or (not pending and acknowledgement != message)
            or (power is not None and row.get("powered") is not (power == "1"))):
        raise RuntimeError("The stock switch interaction did not verify")
    if native_stock_door.LOCAL_SCOPE in snapshot:
        if host.zone_epoch != epoch or not native_stock_door.matches_local_scope(host.last_game, snapshot):
            raise party.RuleError("stock_switch_scope_unavailable")
        if not snapshot.get("replayed") and host.last_game.get("sequence", 0) <= snapshot["sequence"]:
            host.last_game = merge_readback(host.last_game, actor, row)
    else:
        host.last_game = snapshot
        host.last_seen = time.monotonic()
    interaction = {"actor": actor, "powered": row["powered"]}
    result = {"native_stock_switch_interaction": interaction}
    if pending:
        interaction["pending"] = True
    else:
        result[KEY] = {"map": game["map"], "epoch": epoch, "switches": {actor: row}}
    if action == REPORT:
        interaction["origin"] = "player"
    receipts.append({"id": operation, "request": fingerprint, "result": result})
    del receipts[:-party.RECENT_ACTIONS]
    return _timed_interaction(result, actor)


def _timed_interaction(result, actor):
    row = result.get(KEY, {}).get("switches", {}).get(actor, {})
    if row.get(MEDIA_ORIGIN):
        # The stored receipt proves the action. Sample the current host clock
        # for each delivery so retrying a lost reply still gives a live playhead.
        return {**result, MEDIA_CLOCK: time.time_ns() // 1_000_000}
    return result


async def apply_interaction(client, frame, actor, *, sequence=None, media_clock=None):
    area, epoch = client.last_game.get("map"), client.zone_epoch
    if (not isinstance(frame, dict) or (frame.get("map"), frame.get("epoch")) != (area, epoch)
            or not actor_package(actor) or not epoch or client.needs_travel or client.server_transitioning
            or not isinstance(rows := frame.get("switches"), dict) or rows.keys() != {actor}):
        return
    frame = client.stock_switch_view.accept(client.gameplay, frame, area, epoch, actor)
    if frame is None:
        return
    game = client.last_game
    if game.get("native_resident_guest_status") is True:
        clock = ((area, epoch), media_clock, time.monotonic()) if _version(media_clock) and media_clock else None
        projected = await client.stock_switch_view.project_resident(
            client, frame, sequence=sequence, exact_actor=actor, receipt_clock=clock)
    else:
        projected = await project(client.bridge, game, frame, epoch, sequence=sequence, exact_actor=actor)
    if client.last_game is game and client.zone_epoch == epoch and not client.needs_travel and not client.server_transitioning:
        client.last_game = projected


async def project(bridge, game, frame, epoch, *, sequence=None, exact_actor=None):
    area = game.get("map")
    if not isinstance(frame, dict) or (frame.get("map"), frame.get("epoch")) != (area, epoch) or not epoch:
        return game
    local = game.get(KEY, {})
    rows = frame.get("switches")
    if game.get("state") != "connected" or not isinstance(rows, dict):
        return game
    for actor, target in rows.items():
        observed = local.get(actor)
        if (not actor_package(actor) or observed is None and actor != exact_actor or not isinstance(target, dict)
                or type(target.get("powered")) is not bool):
            continue
        version = target.get(OBSERVED)
        if (sequence is None and state_payload(target) == observed
                and not (actor == exact_actor and _version(version))):
            continue
        angles, lights = target.get("angles"), target.get("lights")
        if (not isinstance(angles, list) or len(angles) != 3
                or not all(type(value) in (int, float) and -360 <= value <= 360 for value in angles)
                or not isinstance(lights, dict)):
            continue
        bulbs = [f"{name}|{int(state[0])}|{int(state[1])}" for name, state in lights.items()
                 if actor_package(name) and isinstance(state, list) and len(state) == 2 and all(type(bit) is bool for bit in state)]
        if "lamp" in target or (observed and "lamp" in observed):
            lamp = target.get("lamp")
            if not isinstance(lamp, str) or lamp not in _LAMP_STATES or observed and "lamp" not in observed:
                continue
            bulbs = [lamp]
        elif "door" in target:
            if not actor_package(target["door"]) or observed and observed.get("door") != target["door"]:
                continue
            bulbs = ["door=" + target["door"]]
        if _version(version):
            bulbs.append(f"v={version}")
        if sequence is not None:
            bulbs.append(f"ack={sequence}")
        try:
            updated = await bridge.command(PROJECT, actor, area, str(int(target["powered"])),
                                           *map(str, angles), *bulbs, timeout=2)
        except RuntimeError as error:
            if str(error) != "stock_switch_unavailable":
                raise
            # A streamed level can hide after the guest census and before this command runs.
            continue
        if (updated.get("state"), updated.get("map")) != ("connected", area):
            return game
        if native_stock_door.LOCAL_SCOPE in updated:
            if not native_stock_door.matches_local_scope(game, updated):
                return game
            if game.get("sequence", 0) <= updated["sequence"]:
                game = merge_readback(game, actor, updated[KEY][actor])
        else:
            game = updated
    return game

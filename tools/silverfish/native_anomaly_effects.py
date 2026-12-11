"""Project stock anomaly cues and passive sensor state to guests."""

import asyncio
from collections import deque
from contextlib import suppress
from itertools import chain
import math
import re
import time

from .content_paths import LEVEL_ACTOR_PATH_LIMIT, actor_package, asset_name, placed_prop_name
from .local_bridge import LocalCommandDeferred, SPATIAL_CUE_RECEIPT_BYTES, spatial_cue_matches
from .native_guest_drop_record import valid_id, valid_position
from .native_map_preflight import valid_campaign_package
from .resident_projection_retry import projection_binding


KEY = "native_anomaly_cues"
CUE_ORIGINS = "native_anomaly_cue_origins"
PLAY_CUES = "native-anomaly-play-cues"
RESIDENT_STOCK_EXPLOSION = "native-resident-stock-explosion-play"
STOCK_EXPLOSION_VIEW = "native_stock_explosion_view"
VORTEX_SENSORS = "native_vortex_sensors"
ELECTRODE_PHASES = "native_electrode_phases"
ELECTRODE_ROSTER = "native_resident_electrodes"
ELECTRODE_VIEW = "native_resident_electrode_view"
RESIDENT_ELECTRODES = "native-resident-electrodes-project"
MAX_ELECTRODE_ROSTER_BYTES = 24 * 1024
ANGLER_COLORS = "native_angler_colors"
ANGLER_VIEW = "native_resident_angler_view"
RESIDENT_ANGLER = "native-resident-angler-project"
MAX_ANGLER_BODY = 4096
ANGLER_MAP = "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P"
OBSERVER_OPACITY = "native_observer_opacity"
CANISTERS = "native_explosive_canisters"
MOBILE_CANISTERS = "native_mobile_canisters"
MOBILE_CANISTER_VIEW = "native_mobile_canister_view"
RESIDENT_MOBILE_CANISTERS = "native-resident-mobile-canisters-project"
MAX_MOBILE_CANISTER_BYTES = 256 * 99
FIXED_EXPLOSIVES = "native_fixed_explosives"
ACID_POOLS = "native_acid_pools"
ACID_POOL_VIEW = "native_acid_pool_view"
RESIDENT_ACID = "native-resident-acid-pools-project"
MAX_ACID_ROSTER_BYTES = 28 * 1024
RESIDENT_FIXED = "native-resident-fixed-explosives-project"
FIXED_EXPLOSIVE_VIEW = "native_fixed_explosive_view"
MAX_FIXED_ROSTER_BYTES = 28 * 1024
FIXED_CUES = ("powerbox", "fixedtank", "fixedfire")
GLASS_THREAD = "glassthread"
AUTHORED_GRENADE = "grenadeauthored"
NATIVE_PROP_BREAKS = ("bottle", "ceramic", "platestand", "glass", "paper", "cardboard", "wood", "woodchips")
OBSERVER_CUES = ("observersparks", "observerred", "observergreen", "observerblue", "observerpurple", "observergold")
PROJECTILE_CUES = dict.fromkeys((
    "projectilefrag", "projectilelightning", "projectilethermo",
    "projectilecluster", "projectilefragrocket", "projectileplasma", "projectilepayload",
    "projectilefireball", "projectileartillery", "projectileflare",
), 500100) | dict.fromkeys((
    "projectilefraground", "projectileairburst", "projectilefragshell", "projectilepulseround",
), 8100)
STOCK_EXPLOSION_CUES = frozenset(("fueldrum", "canister", "pipebomb", "flashbang", "grenadehe", AUTHORED_GRENADE, "electrode", "vortex",
                                 "charge", "blast", "wandering", GLASS_THREAD, *FIXED_CUES, *OBSERVER_CUES,
                                 *NATIVE_PROP_BREAKS, *PROJECTILE_CUES))
PROP_BREAK_CUES = (*NATIVE_PROP_BREAKS, "woodsplinters")
OTHER_PROP_BREAKS = PROP_BREAK_CUES[1:]
FIXED_BREAK_CUES = (*PROP_BREAK_CUES, GLASS_THREAD)
KINDS = {"charge": 4000, "blast": 500100, "vortex": 500100, "electrode": 8100, "canister": 500100, "wandering": 500100,
         **PROJECTILE_CUES, **dict.fromkeys(FIXED_BREAK_CUES, 8000),
         **dict.fromkeys(("fueldrum", "pipebomb", "flashbang", "grenadehe", AUTHORED_GRENADE, *FIXED_CUES, *OBSERVER_CUES), 500100)}
CUE_EVENTS = {"pipebomb": "native_pipe_bomb_effect_played", "flashbang": "native_flashbang_blast_played",
              "grenadehe": "native_he_grenade_blast_played",
              "vortex": "native_vortex_effect_played", "electrode": "native_electrode_effect_played",
              "wandering": "native_wandering_teleport_effect_played", "bottle": "native_bottle_break_played",
              "canister": "native_canister_effect_played", "fueldrum": "native_fuel_drum_effect_played",
              GLASS_THREAD: "native_glass_thread_snap_played",
              **dict.fromkeys(OTHER_PROP_BREAKS, "native_prop_break_played"),
              **dict.fromkeys(FIXED_CUES, "native_fixed_explosive_effect_played"),
              **dict.fromkeys(OBSERVER_CUES, "native_observer_absorb_played"),
              **dict.fromkeys(PROJECTILE_CUES, "native_projectile_explosion_played")}
MAX_CUES = 12
MAX_SENSORS = 256
MAX_ANGLER_LAMPS = 32
_MAX_ACID_POOLS = 64
_MAX_DYNAMIC_ACID_SIZE = 4
_ACID_STATE = re.compile(r"([^:]{1,96}):[afe]((?::[-.0-9,]+){3}(?::[0-9]{1,2}\.[0-9]{3})?)?")
_ACID_VECTOR = re.compile(r"-?[0-9]{1,8}\.[0-9]{3}(?:,-?[0-9]{1,8}\.[0-9]{3}){2}")


def valid_acid_pools(states, area=None):
    if not isinstance(states, list) or len(states) > _MAX_ACID_POOLS:
        return False
    previous = ""
    for state in states:
        if not isinstance(state, str):
            return False
        if state.startswith("/"):
            identity, _, phase = state.partition(":")
            if (len(state) > 384 or identity <= previous or phase not in ("a", "f", "e", "r")
                    or actor_package(identity.replace("@", ":", 1)) in (None, area)
                    or not placed_prop_name(identity.rsplit(".", 1)[-1])):
                return False
            previous = identity
            continue
        match = _ACID_STATE.fullmatch(state)
        if not match or match[1] <= previous or not placed_prop_name(match[1]):
            return False
        identity, transform = match.groups()
        if identity.startswith("spawned_") != (transform is not None):
            return False
        if transform:
            fields = transform[1:].split(":")
            if len(fields) == 4 and not .001 <= float(fields.pop()) <= _MAX_DYNAMIC_ACID_SIZE:
                return False
            for vector, minimum, maximum in zip(
                fields, (-1e7, -360, .001), (1e7, 360, 100), strict=True,
            ):
                if not _ACID_VECTOR.fullmatch(vector) or not all(
                    minimum <= float(value) <= maximum for value in vector.split(",")
                ):
                    return False
        previous = identity
    return True


def _resident_roster_reply(raw, fields, tag, view):
    row = raw.removesuffix("\n").split("\t") if raw.endswith("\n") and "\n" not in raw[:-1] else []
    if len(row) != 6 or row[:5] != [tag, "1", fields[0], fields[2], fields[4]]:
        raise RuntimeError("The world roster reply belongs to another visit")
    if row[5] != "accepted":
        raise RuntimeError("The resident world roster could not be applied")
    return {view: {"map": row[3], "epoch": row[4]}}


def angler_resident_reply(raw, fields):
    return _resident_roster_reply(raw, fields, "native-resident-angler-reply", ANGLER_VIEW)


def electrode_resident_reply(raw, fields):
    return _resident_roster_reply(raw, fields, "native-resident-electrodes-reply", ELECTRODE_VIEW)


def valid_electrode_roster(states):
    if type(states) is not list or not 1 <= len(states) <= 128:
        return False
    previous = ""
    size = len(states) - 1
    for row in states:
        if type(row) is not str or not 5 <= len(row) <= LEVEL_ACTOR_PATH_LIMIT + 3 or row[-2] != ":":
            return False
        identity, mode = row[:-2], row[-1]
        position = identity[1:]
        if identity <= previous:
            return False
        if identity[0] == "p":
            if mode not in "012" or actor_package(position) is None:
                return False
        elif identity[0] == "r":
            if (mode not in "01" or _ACID_VECTOR.fullmatch(position) is None
                    or any(abs(float(axis)) > 1e7 for axis in position.split(","))):
                return False
        else:
            return False
        previous = identity
        size += len(row)
    return size <= MAX_ELECTRODE_ROSTER_BYTES


def acid_resident_reply(raw, fields):
    return _resident_roster_reply(raw, fields, "native-resident-acid-pools-reply", ACID_POOL_VIEW)


def fixed_resident_reply(raw, fields):
    return _resident_roster_reply(raw, fields, "native-resident-fixed-explosives-reply", FIXED_EXPLOSIVE_VIEW)


def mobile_canister_resident_reply(raw, fields):
    return _resident_roster_reply(raw, fields, "native-resident-mobile-canisters-reply", MOBILE_CANISTER_VIEW)


def stock_explosion_resident_reply(raw, fields):
    return _resident_roster_reply(raw, fields, "native-resident-stock-explosion-reply", STOCK_EXPLOSION_VIEW)


def valid_mobile_canisters(states):
    if type(states) is not list or not 0 < len(states) <= MAX_SENSORS:
        return False
    previous, size = "", len(states) - 1
    for row in states:
        if type(row) is not str or len(row) > 386:
            return False
        identity, _, phase = row.rpartition(":")
        if identity <= previous or phase not in ("0", "1", "2") or not (
                placed_prop_name(identity) or
                (actor_package(identity) and placed_prop_name(identity.rsplit(".", 1)[-1]))):
            return False
        size += len(row)
        previous = identity
    return size <= MAX_MOBILE_CANISTER_BYTES


async def _project_resident_roster(playback, client, visit, action, view, states, validate=None):
    if not isinstance(states, list) or len(states) > MAX_SENSORS:
        return
    session, epoch, area, pawn = visit
    binding = projection_binding(client, visit)
    if binding is None or not valid_id(save_scope := binding[1]):
        return
    fingerprint = binding, tuple(states)
    if playback.applied == fingerprint or (
            playback.retry and playback.retry[0] == fingerprint and time.monotonic() < playback.retry[1]):
        return
    if validate is not None and not validate(states):
        return
    try:
        updated = await client.bridge.command(action, area, session, epoch, save_scope,
            pawn, "|".join(states) or "-", timeout=.35, update_status=False, skip_if_busy=True)
    except LocalCommandDeferred:
        # Nothing reached the game. Leave the next projection pass eligible.
        return
    except (OSError, ValueError, RuntimeError):
        updated = {}
    if projection_binding(client, visit) != binding:
        return
    if updated.get(view) == {"map": area, "epoch": epoch}:
        playback.applied = fingerprint
        playback.retry = None
    else:
        playback.retry = (fingerprint, time.monotonic() + .25)


def _current_roster(client, frame, visit):
    return (visit is not None and visit == client.stock_interaction_scope() and isinstance(frame, dict)
            and time.monotonic() - client.gameplay_seen < 3
            and (frame.get("map"), frame.get("epoch")) == (visit[2], visit[1]))


class AcidPoolPlayback:
    def __init__(self):
        self.applied = None
        self.retry = None

    async def project_resident(self, client, frame, visit):
        if not _current_roster(client, frame, visit):
            return
        await _project_resident_roster(
            self, client, visit, RESIDENT_ACID, ACID_POOL_VIEW, frame.get("actors"),
            lambda states: valid_acid_pools(states, visit[2]))

    async def project(self, bridge, game, frame, epoch):
        area = game.get("map")
        view = game.get(ACID_POOL_VIEW)
        if game.get("state") != "connected" or not isinstance(view, dict) or view.get("map") != area:
            self.applied = None
            self.retry = None
            return game
        if not isinstance(frame, dict) or not valid_id(epoch) or (frame.get("map"), frame.get("epoch")) != (area, epoch):
            return game
        states = frame.get("actors")
        if not isinstance(states, list) or len(states) > _MAX_ACID_POOLS:
            return game
        fingerprint = (area, epoch, tuple(states))
        if self.applied == fingerprint and view.get("epoch") == epoch:
            return game
        if self.retry and self.retry[0] == fingerprint and time.monotonic() < self.retry[1]:
            return game
        if not valid_acid_pools(states, area) or any(state.startswith("/") for state in states):
            return game
        try:
            updated = await bridge.command("native-acid-pools-apply", area, epoch, *(states or ["-"]), timeout=1.5)
        except (OSError, ValueError, RuntimeError):
            self.retry = (fingerprint, time.monotonic() + 1)
            return game
        if updated.get(ACID_POOL_VIEW) == {"map": area, "epoch": epoch}:
            self.applied = fingerprint
            self.retry = None
            return updated
        self.retry = (fingerprint, time.monotonic() + 1)
        return game


class AnglerPlayback:
    def __init__(self):
        self.applied = None
        self.retry = None

    async def project(self, client, frame, visit):
        if not _current_roster(client, frame, visit) or not valid_campaign_package(visit[2]):
            return
        lights = frame.get("lights")
        if type(lights) is not list or not 0 < len(lights) <= MAX_ANGLER_LAMPS:
            return
        if not all(valid_angler_colors(row) and all(abs(axis) <= 1e6 for axis in row[0]) for row in lights):
            return
        states = [",".join(f"{value:.5f}" for value in (*point, *color)) for point, color in lights]
        await _project_resident_roster(self, client, visit, RESIDENT_ANGLER, ANGLER_VIEW, states)


class ElectrodePlayback:
    def __init__(self):
        self.applied = None
        self.retry = None

    async def project(self, client, frame, visit):
        if not _current_roster(client, frame, visit):
            return
        await _project_resident_roster(
            self, client, visit, RESIDENT_ELECTRODES, ELECTRODE_VIEW, frame.get("actors"), valid_electrode_roster)


class MobileCanisterPlayback:
    def __init__(self):
        self.applied = None
        self.retry = None

    async def project_resident(self, client, frame, visit):
        if not _current_roster(client, frame, visit):
            return
        await _project_resident_roster(
            self, client, visit, RESIDENT_MOBILE_CANISTERS, MOBILE_CANISTER_VIEW,
            frame.get("actors"), valid_mobile_canisters)


def valid_grenade_media(media):
    if not isinstance(media, list) or len(media) != 4:
        return False
    particle, sound, sound_type, falloff = media
    return (
        (particle != "-" or sound != "-")
        and ((sound_type, falloff) == ("-", "-") if sound == "-" else sound_type in ("meta", "cue", "wave"))
        and all(path == "-" or (asset_name(path) and not path.startswith("/Script/"))
                for path in (particle, sound, falloff))
    )


def _stock_explosion_payload(row):
    if type(row) is not list or len(row) not in (5, 6):
        return None
    serial, kind, position, scale, volume = row[:5]
    shape = row[5] if len(row) == 6 else None
    if (type(kind) is not str or kind not in STOCK_EXPLOSION_CUES
            or type(serial) is not int or not 0 < serial < 2**31
            or not valid_position(position) or type(scale) not in (int, float) or not 0 < scale <= 10
            or type(volume) not in (int, float) or not 0 <= volume <= 10):
        return None
    if (kind in ("charge", *NATIVE_PROP_BREAKS) and (scale, volume) != (1, 1)
            or kind == "wandering" and (scale, volume) != (1, .6)
            or kind in OBSERVER_CUES and scale != 2):
        return None
    if kind == GLASS_THREAD:
        if (not valid_glass_shape(shape) or (scale, volume) != (1, 1)
                or math.dist(position, shape[4:]) > shape[3] + 2):
            return None
    elif kind == AUTHORED_GRENADE:
        if not valid_grenade_media(shape):
            return None
    elif len(row) != 5:
        return None
    location = "|".join(f"{axis:.3f}" for axis in position)
    payload = f"{serial}|{kind}|{location}|{scale:.5f}|{volume:.5f}"
    if kind == AUTHORED_GRENADE:
        payload += "|" + "|".join(shape)
    elif shape:
        payload += "|" + "|".join(f"{value:.3f}" for value in shape)
    return serial, payload


class ResidentStockExplosionPlayback:
    def __init__(self):
        self.lease = None
        self.played = deque(maxlen=4 * MAX_CUES)
        self.expired = deque(maxlen=4 * MAX_CUES)
        self.pending = {}
        self.retry_at = {}
        self.task = None

    async def close(self):
        task, self.task = self.task, None
        if task is not None:
            task.cancel()
            with suppress(asyncio.CancelledError):
                await task

    def _expire(self, serial):
        self.pending.pop(serial)
        self.retry_at.pop(serial, None)
        self.expired.append(serial)

    async def project(self, client, frame, visit):
        save = client.last_game.get("save_scope")
        lease = (visit, save) if visit is not None and client.stock_interaction_scope() == visit and valid_id(save) else None
        if self.task is not None:
            if self.lease != lease:
                await self.close()
            elif self.task.done():
                task, self.task = self.task, None
                task.result()
        if lease is None:
            return
        _, epoch, area, _ = visit
        if self.lease != lease:
            self.lease = lease
            self.played.clear()
            self.expired.clear()
            self.pending.clear()
            self.retry_at.clear()
        now = time.monotonic()
        for serial, (_, expires) in tuple(self.pending.items()):
            if expires <= now:
                self._expire(serial)
        if now - client.gameplay_seen >= 3:
            return
        if isinstance(frame, dict) and (frame.get("map"), frame.get("epoch")) == (area, epoch):
            cues = frame.get("cues")
            if isinstance(cues, list) and len(cues) <= MAX_CUES:
                for row in cues:
                    if (type(row) is not list or not row or type(row[0]) is not int
                            or row[0] in self.pending or row[0] in self.played or row[0] in self.expired):
                        continue
                    if parsed := _stock_explosion_payload(row):
                        serial, payload = parsed
                        if len(self.pending) >= MAX_CUES:
                            self._expire(next(iter(self.pending)))
                        # Retain an observed cue for one stock publication window even
                        # when a newer host snapshot has already retired its row.
                        self.pending[serial] = payload, now + 1.25

        if self.task is not None:
            return
        eligible = (serial for serial in self.pending if self.retry_at.get(serial, 0.) <= now)
        # Prefer a new cue to eligible retries, then serve the oldest retry.
        serial = min(eligible, key=lambda serial: self.retry_at.get(serial, 0.), default=None)
        if serial is not None:
            self.task = asyncio.create_task(self._play(client, lease, serial, self.pending[serial]))

    async def _play(self, client, lease, serial, attempt):
        visit, save = lease
        session, epoch, area, pawn = visit
        payload, expires = attempt
        if (self.pending.get(serial) is not attempt or expires <= time.monotonic()
                or client.stock_interaction_scope() != visit or client.last_game.get("save_scope") != save):
            return
        try:
            result = await client.bridge.command(RESIDENT_STOCK_EXPLOSION, area, session, epoch, save, pawn, payload,
                timeout=.35, update_status=False, skip_if_busy=True)
        except LocalCommandDeferred:
            return
        except (OSError, RuntimeError, ValueError):
            result = {}
        if (self.lease != lease or self.pending.get(serial) is not attempt
                or client.stock_interaction_scope() != visit or client.last_game.get("save_scope") != save):
            return
        if result.get(STOCK_EXPLOSION_VIEW) == {"map": area, "epoch": epoch}:
            self.pending.pop(serial)
            self.retry_at.pop(serial, None)
            self.played.append(serial)
        else:
            self.retry_at[serial] = time.monotonic() + .25
        client.bridge.wake_guest_update()


def valid_angler_colors(row):
    return (isinstance(row, list) and len(row) == 2 and valid_position(row[0])
            and isinstance(row[1], list) and len(row[1]) == 6
            and all(type(channel) in (int, float) and 0 <= channel <= 1 for channel in row[1]))


def valid_observer_opacity(row):
    return (isinstance(row, list) and len(row) == 3 and valid_position(row[0])
            and all(type(value) in (int, float) and 0 <= value <= 1 for value in row[1:]))


def nearby_stock_frame(game, epoch, pawn, key, validator):
    area = game.get("map")
    if game.get("state") != "hosting" or not valid_campaign_package(area) or not valid_id(epoch):
        return None
    target = next((entry.get("location") for entry in game.get("pawns", {}).values() if entry.get("name") == pawn), None)
    if not valid_position(target):
        return None
    nearby = [row for row in game.get(key, ()) if validator(row) and math.dist(row[0], target) <= 15500]
    if not nearby:
        return None
    return {"map": area, "epoch": epoch, "actors": nearby[:MAX_ANGLER_LAMPS]}


def angler_frame(game, epoch, pawn):
    frame = nearby_stock_frame(game, epoch, pawn, ANGLER_COLORS, valid_angler_colors)
    return {"map": frame["map"], "epoch": frame["epoch"], "lights": frame["actors"]} if frame else None


def observer_frame(game, epoch, pawn):
    return nearby_stock_frame(game, epoch, pawn, OBSERVER_OPACITY, valid_observer_opacity)


async def project_angler_colors(bridge, game, frame, epoch):
    if not isinstance(frame, dict) or not valid_id(epoch) or (game.get("state"), game.get("map")) != ("connected", ANGLER_MAP):
        return game
    lights = frame.get("lights")
    if (frame.get("map"), frame.get("epoch")) != (ANGLER_MAP, epoch) or not isinstance(lights, list) or len(lights) > MAX_ANGLER_LAMPS:
        return game
    local = [row for row in game.get(ANGLER_COLORS, []) if valid_angler_colors(row)]
    arguments = []
    for row in lights:
        if not valid_angler_colors(row):
            continue
        position, colors = row
        matches = [candidate for origin, candidate in local if math.dist(origin, position) < 180]
        if len(matches) == 1 and any(abs(a - b) > .006 for a, b in zip(matches[0], colors, strict=True)):
            arguments.append("|".join(f"{value:.5f}" for value in [*position, *colors]))
    if not arguments:
        return game
    return await bridge.command("native-angler-apply-colors", ANGLER_MAP, epoch, *arguments, timeout=1.5)


async def project_observer_opacity(bridge, game, frame, epoch):
    if not isinstance(frame, dict) or not valid_id(epoch) or (game.get("state"), game.get("map")) != ("connected", ANGLER_MAP):
        return game
    actors = frame.get("actors")
    if (frame.get("map"), frame.get("epoch")) != (ANGLER_MAP, epoch) or not isinstance(actors, list) or len(actors) > MAX_ANGLER_LAMPS:
        return game
    local = [entry["location"] for entry in game.get("native_anomaly_positions", ()) if entry.get("kind") == "observer"
             and valid_position(entry.get("location"))]
    projected = [row for row in game.get(OBSERVER_OPACITY, ()) if valid_observer_opacity(row)]
    arguments = []
    for row in actors:
        if not valid_observer_opacity(row):
            continue
        point, opacity, target = row
        if sum(math.dist(candidate, point) < 180 for candidate in local) != 1:
            continue
        matches = [entry for entry in projected if math.dist(entry[0], point) < 180]
        if len(matches) == 1 and abs(matches[0][2] - target) <= .001 and abs(matches[0][1] - opacity) <= .18:
            continue
        arguments.append("|".join(f"{value:.5f}" for value in [*point, opacity, target]))
    if not arguments:
        return game
    return await bridge.command("native-observer-apply-opacity", ANGLER_MAP, epoch, *arguments, timeout=1.5)


async def project_sensors(bridge, game, frame, epoch):
    if not isinstance(frame, dict) or not valid_id(epoch) or game.get("state") != "connected":
        return game
    area = game.get("map")
    placements = frame.get("sensors")
    if (frame.get("map"), frame.get("epoch")) != (area, epoch) or not isinstance(placements, list) or len(placements) > MAX_SENSORS:
        return game
    local = {sensor["path"]: sensor["relative"] for sensor in game.get(VORTEX_SENSORS, []) if sensor["path"]}
    arguments = []
    for row in placements:
        if not isinstance(row, list) or len(row) != 2:
            continue
        path, position = row
        if not isinstance(path, str) or path not in local or not valid_position(position):
            continue
        if all(abs(axis) <= 4096 for axis in position) and math.dist(local[path], position) > .05:
            arguments.append("|".join((path, *map(str, position))))
            if len(arguments) == 32:
                break
    if not arguments:
        return game
    return await bridge.command("native-vortex-apply-sensors", area, epoch, *arguments, timeout=1.5)


async def project_electrodes(bridge, game, frame, epoch):
    if not isinstance(frame, dict) or not valid_id(epoch) or game.get("state") != "connected":
        return game
    area = game.get("map")
    phases = frame.get("electrodes")
    if (frame.get("map"), frame.get("epoch")) != (area, epoch) or not isinstance(phases, list) or len(phases) > MAX_SENSORS:
        return game
    local = game.get(ELECTRODE_PHASES, [])
    placed = {row["path"]: row for row in local if row["path"]}
    generated = [row for row in local if row["path"] is None]
    arguments = []
    for row in phases:
        if not isinstance(row, list) or len(row) != 3:
            continue
        path, position, mode = row
        if not valid_position(position) or type(mode) is not int or mode not in {0, 1, 2}:
            continue
        if isinstance(path, str):
            candidate = placed.get(path)
        elif path is None and mode != 2:
            matches = [entry for entry in generated if math.dist(entry["location"], position) < 3]
            candidate = matches[0] if len(matches) == 1 else None
        else:
            continue
        if candidate and candidate["phase"] != mode:
            arguments.append("|".join(map(str, (path or "-", *position, mode))))
            if len(arguments) == 32:
                break
    if not arguments:
        return game
    return await bridge.command("native-electrode-apply-phase", area, epoch, *arguments, timeout=1.5)


async def project_canisters(bridge, game, frame, epoch):
    if not isinstance(frame, dict) or not valid_id(epoch) or game.get("state") != "connected":
        return game
    area = game.get("map")
    phases = frame.get("props")
    if (frame.get("map"), frame.get("epoch")) != (area, epoch) or not isinstance(phases, dict) or len(phases) > MAX_SENSORS:
        return game
    local = game.get(CANISTERS, {})
    arguments = []
    for path, mode in phases.items():
        if path in local and type(mode) is int and 0 <= mode <= 2 and local[path]["phase"] != mode:
            arguments.append(f"{path}|{mode}")
            if len(arguments) == 32:
                break
    if not arguments:
        return game
    return await bridge.command("native-canister-apply", area, epoch, *arguments, timeout=1.5)


def fixed_explosive_identity(area, path):
    if not isinstance(area, str) or not isinstance(path, str):
        return None
    level, _, leaf = path.rpartition(".")
    prefix = f"{area}.{area.rsplit('/', 1)[-1]}:PersistentLevel"
    if not placed_prop_name(leaf):
        return None
    if level == prefix:
        return leaf
    if actor_package(path) not in (None, area):
        return path
    return None


def fixed_explosive_frame(rows, area, epoch):
    props = {path: row["destroyed"] for path, row in rows.items() if row["destroyed"] == row["damaged_mesh"]}
    if not props:
        return None
    frame = {"map": area, "epoch": epoch, "props": props}
    burning = {path: rows[path]["burning"] for path in props if "burning" in rows[path]}
    if burning:
        frame["burning"] = burning
    return frame


class FixedExplosiveHostView:
    def __init__(self):
        self.scope = None
        self.streamed = {}
        self.changed = {}
        self.observed = None
        self.rows = {}
        self._snapshot = None

    def observe(self, game, epoch):
        area = game["map"]
        scope = area, epoch, game.get("save_scope")
        if self.scope != scope:
            self.scope = scope
            self.streamed.clear()
            self.changed.clear()
            self.observed, self.rows = None, {}
            self._snapshot = None
        incoming = game.get(FIXED_EXPLOSIVES)
        # Native status emits one row per observed prop. No rows supply no new state.
        if game.get("state") != "hosting" or not incoming or incoming == self.observed:
            return self.rows
        self.observed = incoming
        live = {}
        for path, row in incoming.items():
            if not (identity := fixed_explosive_identity(area, path)):
                continue
            if row["destroyed"] != row["damaged_mesh"]:
                if known := self.changed.get(path) or self.streamed.get(path):
                    live[path] = known
                elif path in self.rows:
                    live[path] = identity, self.rows[path]
                continue
            live[path] = identity, row
            if path in self.changed or row["destroyed"] or row.get("burning"):
                self.streamed.pop(path, None)
                history = self.changed
            elif identity == path:
                history = self.streamed
            else:
                history = None
            if history is not None:
                history.pop(path, None)
                history[path] = identity, row
                if len(history) > MAX_SENSORS:
                    del history[next(iter(history))]
        # An intact census can fill the packet while a changed prop's room is
        # unloaded. Keep confirmed changes and their corrections ahead of defaults.
        rows, size = {}, 0
        candidates = chain(reversed(self.changed.items()), live.items(), reversed(self.streamed.items()))
        for path, (identity, row) in candidates:
            if path in rows:
                continue
            width = len(identity) + 5  # two state fields and the row separator
            if len(rows) < MAX_SENSORS and size + width <= MAX_FIXED_ROSTER_BYTES + 1:
                rows[path] = row
                size += width
        self.rows = rows
        self._snapshot = fixed_explosive_frame(rows, area, epoch)
        return rows

    def snapshot(self, game, epoch):
        self.observe(game, epoch)
        return self._snapshot


class FixedExplosivePlayback:
    def __init__(self):
        self.applied = None
        self.retry = None

    async def project_resident(self, client, frame, visit):
        if not _current_roster(client, frame, visit):
            return
        props = frame.get("props")
        burning = frame.get("burning", {})
        if (type(props) is not dict or not 0 < len(props) <= MAX_SENSORS or type(burning) is not dict
                or len(burning) > len(props)):
            return
        area = visit[2]
        states = []
        for path, destroyed in props.items():
            if not (identity := fixed_explosive_identity(area, path)) or type(destroyed) is not bool:
                return
            fire = burning.get(path)
            if path in burning and (type(fire) is not bool or (destroyed and fire)):
                return
            state = "-" if fire is None else str(int(fire))
            states.append(f"{identity}:{int(destroyed)}:{state}")
        if sum(map(len, states)) + len(states) - 1 > MAX_FIXED_ROSTER_BYTES:
            return
        await _project_resident_roster(self, client, visit, RESIDENT_FIXED, FIXED_EXPLOSIVE_VIEW, sorted(states))


async def project_fixed_explosives(bridge, game, frame, epoch):
    if not isinstance(frame, dict) or not valid_id(epoch) or game.get("state") != "connected":
        return game
    area = game.get("map")
    props = frame.get("props")
    if (frame.get("map"), frame.get("epoch")) != (area, epoch) or not isinstance(props, dict) or len(props) > MAX_SENSORS:
        return game
    burning = frame.get("burning", {})
    if not isinstance(burning, dict) or len(burning) > len(props):
        return game
    local = game.get(FIXED_EXPLOSIVES, {})
    arguments = []
    for path, destroyed in props.items():
        prop = local.get(path)
        if not prop or type(destroyed) is not bool:
            continue
        fire = burning.get(path) if "burning" in prop else None
        if type(fire) is not bool or destroyed:
            fire = None
        if prop["destroyed"] != destroyed or prop["damaged_mesh"] != destroyed or (
                fire is not None and prop["burning"] != fire):
            command = f"{path}|{int(destroyed)}"
            if fire is not None:
                command += f"|{int(fire)}"
            arguments.append(command)
            if len(arguments) == 32:
                break
    if not arguments:
        return game
    return await bridge.command("native-fixed-explosives-apply", area, epoch, *arguments, timeout=1.5)


def valid_glass_shape(shape):
    return (isinstance(shape, list) and len(shape) == 7
            and all(type(angle) in (int, float) and abs(angle) <= 360 for angle in shape[:3])
            and type(shape[3]) in (int, float) and 0 < shape[3] <= 4096 and valid_position(shape[4:]))


class Playback:
    def __init__(self):
        self.scope = None
        self.seen = deque(maxlen=4 * MAX_CUES)

    async def sync(self, bridge, control, game, frame, epoch, generation):
        if not isinstance(frame, dict) or not valid_id(epoch) or game.get("state") != "connected":
            return game
        area = game.get("map")
        if (frame.get("map"), frame.get("epoch")) != (area, epoch):
            return game
        origin = game.get("pawns", {}).get("local", {}).get("location")
        cues = frame.get("cues")
        if not valid_position(origin) or not isinstance(cues, list) or len(cues) > MAX_CUES:
            return game
        scope = generation, epoch
        if self.scope != scope:
            self.scope = scope
            self.seen.clear()
        arguments, selected = [], {}
        for cue in cues:
            if not isinstance(cue, list) or len(cue) not in {4, 5, 6}:
                continue
            serial, kind, position, scale = cue[:4]
            volume = cue[4] if len(cue) >= 5 else 1
            shape = cue[5] if len(cue) == 6 else None
            if (type(serial) is not int or not 0 < serial < 10**15 or serial in self.seen or serial in selected
                    or type(kind) is not str or kind not in KINDS or not valid_position(position)
                    or type(scale) not in {int, float} or not 0 < scale <= 10
                    or type(volume) not in {int, float} or not 0 <= volume <= 10
                    or kind in FIXED_BREAK_CUES and (scale, volume) != (1, 1)
                    or (not valid_glass_shape(shape) if kind == GLASS_THREAD else len(cue) == 6)):
                continue
            if math.dist(origin, position) > KINDS[kind]:
                self.seen.append(serial)
                continue
            selected[serial] = kind, position, scale, volume, shape
            arguments.append("|".join(map(str, (serial, kind, *position, scale, volume, *(shape or ())))))
        if not arguments:
            return game
        try:
            snapshot = await bridge.command(PLAY_CUES, area, epoch, *arguments, timeout=1.5)
        except (OSError, RuntimeError, TimeoutError) as error:
            control.event("native_anomaly_effect_unavailable", reason=str(error))
            return game
        compact = SPATIAL_CUE_RECEIPT_BYTES in snapshot
        if compact and not spatial_cue_matches(game, snapshot):
            return game
        for receipt in snapshot.get("ack", {}).get("message", "").split(","):
            number, *result = receipt.split(":")
            if not number.isascii() or not number.isdecimal() or len(number) > 15:
                continue
            serial = int(number)
            if serial not in selected:
                continue
            if result == ["already"]:
                self.seen.append(serial)
                selected.pop(serial)
            elif len(result) == 2 and set(result) <= {"0", "1"}:
                self.seen.append(serial)
                kind, position, scale, volume, shape = selected.pop(serial)
                particles, animated = result
                control.event(CUE_EVENTS.get(kind, "native_starburst_effect_played"),
                              cue=kind, serial=serial, location=position, map=area, particles=particles == "1",
                              animated=animated == "1", scale=scale, volume=volume,
                              **({"length": shape[3], "break_point": shape[4:]} if shape else {}),
                              **({"receipt_bytes": snapshot[SPATIAL_CUE_RECEIPT_BYTES]} if compact else {}))
        return game if compact else snapshot

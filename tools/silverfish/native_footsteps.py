"""Relay short stock player sounds over the transient co-op cue lane."""

import asyncio
from collections import deque
import struct
import time

from .native_player_avatar import KEY as OUTFITS, valid_id as valid_player_id
from .party import REQUEST_ID


PLAYER_ROWS = "native_footstep_players"
PLAYER_ROW = "native-footstep-player"
_NATIVE_MAILBOX = "native-footsteps-v2"
_SHUTTER = "CameraShutter"
_ARMOR = "ArmorLayer"
_CUES = frozenset({
    "Brush", "Carpet", "ChainLink", "Default", "Dirt", "Glass", "Goop", "Grass", "Metal",
    "MetalLadder", "Sand", "Stone", "Water_Deep", "Water_Shallow", "Wood", "Trash", _SHUTTER, _ARMOR,
})
_UPLOAD = struct.Struct("!16sIHH")
_DOWNLOAD = struct.Struct("!16sIIHH")
_INTERVAL = .025
_MIN_INTERVAL = .08
_MAX_AGE = .20
_MAX_BATCH = 16


def enabled(bridge):
    return getattr(getattr(bridge, "local_bridge", None), "footsteps_available", False)


def _scope(owner, game):
    epoch = owner.zone_epoch
    area, pawn = game.get("map"), game.get("pawns", {}).get("local", {}).get("name")
    if area and pawn and isinstance(epoch, str) and REQUEST_ID.fullmatch(epoch):
        return bytes.fromhex(epoch), area, pawn


def _valid(serial, cue, volume, pitch, *, resident=False):
    if not (0 < serial < 2**32 and cue in _CUES and 0 < volume <= 4000 and 0 < pitch <= 1000):
        return False
    if cue == _ARMOR:
        return resident and volume == 1000 and pitch in (900, 1000)
    if resident and cue == _SHUTTER:
        return volume == pitch == 1000
    return True


def _lane(cue):
    return cue if cue in (_SHUTTER, _ARMOR) else None


def _local(data, area, pawn, binding=None):
    lines = data.splitlines()
    if not lines or lines[0] != area:
        return
    tail = [pawn, binding] if binding is not None else [pawn]
    for row in lines[1:]:
        if not row.startswith("step|"):
            continue
        fields = row.split("|", 7)
        if fields[5:] != tail:
            continue
        serial, cue, volume, pitch = fields[1:5]
        ints = (serial, volume, pitch)
        if not all(field and field.isascii() and field.isdecimal() and len(field) <= 10 for field in ints):
            continue
        step = (int(serial), cue, int(volume), int(pitch))
        if _valid(*step, resident=binding is not None):
            yield step


def _decode(packet, header):
    if not header.size < len(packet) <= header.size + 13:
        return None
    try:
        cue = packet[header.size:].decode("ascii")
    except UnicodeError:
        return None
    return header.unpack_from(packet), cue


def _player_id(game, pawn, *, resident=False):
    if resident:
        player = game.get(PLAYER_ROWS, {}).get(pawn)
        return player if type(player) is int and 0 <= player <= 2147483647 else None
    ids = [int(key) for key, row in game.get(OUTFITS, {}).items() if row.get("pawn") == pawn and valid_player_id(key)]
    return ids[0] if len(ids) == 1 else None


def _project(mailbox, scope, steps, *, resident=False, binding=None):
    if not steps:
        return
    _, area, pawn = scope
    if resident:
        if not isinstance(binding, str) or not REQUEST_ID.fullmatch(binding):
            return
        body = "".join(f"{player}|{serial}|{cue}|{volume}|{pitch}\n"
                       for player, serial, cue, volume, pitch in steps)
        mailbox.publish_footsteps(f"{_NATIVE_MAILBOX}\n{area}\n{binding}\n{pawn}\n{body}".encode("ascii", "replace"))
    else:
        body = "".join(f"{player}|{cue}|{volume}|{pitch}\n" for player, _, cue, volume, pitch in steps)
        mailbox.publish_footsteps(f"{area}\n{pawn}\n{body}".encode("ascii", "replace"))


class HostFootsteps:
    def __init__(self, host, bridge, transport, *, resident=False):
        self.host, self.mailbox, self.transport = host, bridge.local_bridge, transport
        self.resident = resident
        self.scope = None
        self.recent = {}
        self.pending = deque(maxlen=_MAX_BATCH)

    def _current(self):
        game, now = self.host.last_game, time.monotonic()
        same_visit = not self.host.transitioning or (not self.resident and self.host.stock_photo_in_progress)
        scope = _scope(self.host, game) if (game.get("state") == "hosting" and same_visit
                                            and not self.host.stopping and now - self.host.last_seen < 1.5) else None
        binding = game.get("save_scope") if self.resident else None
        if self.resident and (not isinstance(binding, str) or not REQUEST_ID.fullmatch(binding)):
            scope = None
        current = scope, binding
        if current != self.scope:
            self.scope = current
            self.recent.clear()
            self.pending.clear()
        return scope

    def _peer(self, guest):
        auth = self.host.authenticated_guest(guest)
        if auth is None or self.host.guest_leave_pending(guest):
            return None
        member = self.host.native_recipients().get(auth[1])
        if member and member["connected"]:
            return member["pawn"]

    def _send(self, visit, player, step, *, excluded=None):
        serial, cue, volume, pitch = step
        data = _DOWNLOAD.pack(visit, player, serial, volume, pitch) + cue.encode("ascii")
        self.transport.send_footstep(data, lambda guest: guest != excluded and self._peer(guest) is not None)

    def local(self, data):
        scope = self._current()
        if scope is None:
            return
        visit, area, pawn = scope
        player = _player_id(self.host.last_game, pawn, resident=self.resident)
        if player is not None:
            binding = self.host.last_game.get("save_scope") if self.resident else None
            for step in _local(data, area, pawn, binding):
                self._send(visit, player, step)

    def receive(self, guest, packet):
        scope, received = self._current(), _decode(packet, _UPLOAD)
        if scope is None or received is None:
            return
        (visit, serial, volume, pitch), cue = received
        step = serial, cue, volume, pitch
        if visit != scope[0] or not _valid(*step, resident=self.resident):
            return
        pawn = self._peer(guest)
        player = _player_id(self.host.last_game, pawn, resident=self.resident) if pawn else None
        if player is None or player == _player_id(self.host.last_game, scope[2], resident=self.resident):
            return
        now = time.monotonic()
        key = guest, _lane(cue)
        if key not in self.recent and len(self.recent) >= 3 * _MAX_BATCH:
            self.recent = {key: record for key, record in self.recent.items() if now - record[2] < 1.5}
            if len(self.recent) >= 3 * _MAX_BATCH:
                return
        previous = self.recent.get(key)
        if previous and previous[0] == pawn and now - previous[2] < 1.5:
            if serial <= previous[1] or now - previous[2] < _MIN_INTERVAL:
                return
        self.recent[key] = pawn, serial, now
        self.pending.append((now, player, serial, cue, volume, pitch))
        self._send(visit, player, step, excluded=guest)

    def flush(self):
        scope = self._current()
        if scope is None or not self.pending:
            return
        now = time.monotonic()
        _project(self.mailbox, scope, [entry[1:] for entry in self.pending if now - entry[0] <= _MAX_AGE],
                 resident=self.resident, binding=self.host.last_game.get("save_scope"))
        self.pending.clear()


class GuestFootsteps:
    def __init__(self, client, *, resident=False):
        self.client, self.resident = client, resident
        self.previous, self.latest = None, {}

    def tick(self, frame):
        client = self.client
        mailbox, transport = client.bridge.local_bridge, client.transport
        game = client.last_game
        resident_scope = client.stock_interaction_scope() if self.resident else None
        scope = _scope(client, game) if (transport.game_access and game.get("state") == "connected"
                                         and game.get("map") == client.expected_zone and not client.needs_travel
                                         and (not self.resident or resident_scope is not None)) else None
        packets = transport.take_footsteps()
        if scope != self.previous:
            self.previous = scope
            self.latest.clear()
            frame, packets = None, ()
        if scope is not None:
            visit, area, pawn = scope
            binding = resident_scope[1] if resident_scope else None
            if frame:
                for serial, cue, volume, pitch in _local(frame, area, pawn, binding):
                    if client.server_transitioning and (self.resident or cue != _SHUTTER):
                        continue
                    transport.send_footstep(_UPLOAD.pack(visit, serial, volume, pitch) + cue.encode("ascii"))
            steps, now = [], time.monotonic()
            local_player = _player_id(game, pawn, resident=self.resident)
            for packet in packets:
                decoded = _decode(packet, _DOWNLOAD)
                if decoded is None:
                    continue
                (epoch, player, serial, volume, pitch), cue = decoded
                if (epoch != visit or player > 2147483647 or player == local_player
                        or (client.server_transitioning and (self.resident or cue != _SHUTTER))
                        or not _valid(serial, cue, volume, pitch, resident=self.resident)):
                    continue
                key = player, _lane(cue)
                sequence, last = self.latest.get(key, (0, 0.))
                if serial <= sequence and now - last < 1.5:
                    continue
                if key not in self.latest and len(self.latest) >= 3 * _MAX_BATCH:
                    self.latest = {key: record for key, record in self.latest.items() if now - record[1] < 1.5}
                    if len(self.latest) >= 3 * _MAX_BATCH:
                        continue
                self.latest[key] = serial, now
                steps.append((player, serial, cue, volume, pitch))
            _project(mailbox, scope, steps[-_MAX_BATCH:], resident=self.resident,
                     binding=binding)


async def follow(client):
    playback = GuestFootsteps(client)
    while not client.stopping:
        raw = client.bridge.local_bridge.take_local_weapon_cues()
        try:
            frame = raw.decode("ascii") if raw else None
        except UnicodeError:
            frame = None
        playback.tick(frame)
        await asyncio.sleep(_INTERVAL)

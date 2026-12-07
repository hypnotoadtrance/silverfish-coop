"""Relay bounded stock avatar motion over the replaceable pose lane."""

import struct
import time

from . import native_footsteps, resident_avatar
from .link import network_ticks
from .party import REQUEST_ID


_VERSION = 1
_HEADER = struct.Struct("!B16sI")
_SAMPLE = struct.Struct("!Bhhh")
_ROW = struct.Struct("!IBhhh")
_NO_AIM = -32768
_MAX_ROWS = 16
SAMPLE_MAX_AGE = .40
_REFRESH = .20
_ANGLE_STEP = 25
_MOVEMENT_MASK = 127
_SPRINTING, _AIRBORNE, _GROUNDED = 2, 16, 32


def enabled(bridge):
    return getattr(getattr(bridge, "local_bridge", None), "avatar_pose_available", False)


class SnapshotCoverage:
    """Check whether the current guest has working motion in both directions."""

    def __init__(self):
        self.clear()

    def clear(self):
        self.binding = None
        self.sent_at = self.received_at = float("-inf")

    def active(self, client, now):
        return (self.binding is not None and now - min(self.sent_at, self.received_at) <= SAMPLE_MAX_AGE
                and self.binding == (client.stock_interaction_scope(), client.last_game.get("save_scope")))


def _valid(sample):
    flags, pitch, yaw, lean = sample
    return (0 <= flags <= _MOVEMENT_MASK and not (flags & _AIRBORNE and flags & _GROUNDED)
            and (pitch == yaw == _NO_AIM or max(abs(pitch), abs(yaw)) <= 18000)
            and abs(lean) <= 4000)


def _scope(game, epoch):
    pawn = game.get("pawns", {}).get("local", {}).get("name")
    area, save = game.get("map"), game.get("save_scope")
    if area and pawn and isinstance(save, str) and REQUEST_ID.fullmatch(save) and (
            isinstance(epoch, str) and REQUEST_ID.fullmatch(epoch)):
        return bytes.fromhex(epoch), area, save, pawn
    return None


def _local(raw, scope):
    if raw is None or scope is None:
        return None
    columns = raw.split(b"\t")
    if len(columns) != 7 or columns[0] != b"stock-avatar-motion" or columns[1:3] != [
            scope[2].encode("ascii"), scope[3].encode("ascii", "replace")]:
        return None
    try:
        if any(not 1 <= len(value) <= 6 or not value.removeprefix(b"-").isdigit() for value in columns[3:]):
            return None
        flags, pitch, yaw, lean = map(int, columns[3:])
    except ValueError:
        return None
    if not _valid((flags, pitch, yaw, lean)):
        return None
    lean = round(lean / _ANGLE_STEP) * _ANGLE_STEP
    if pitch == _NO_AIM:
        return flags, pitch, yaw, lean
    return flags, round(pitch / _ANGLE_STEP) * _ANGLE_STEP, round(yaw / _ANGLE_STEP) * _ANGLE_STEP, lean


def _header(packet):
    if len(packet) < _HEADER.size:
        return None
    version, epoch, serial = _HEADER.unpack_from(packet)
    return (epoch, serial) if version == _VERSION and serial else None


def _download(packet):
    header = _header(packet)
    if header is None:
        return None
    body = memoryview(packet)[_HEADER.size:]
    if len(body) > _MAX_ROWS * _ROW.size or len(body) % _ROW.size:
        return None
    rows = {}
    for player, *sample in _ROW.iter_unpack(body):
        if player > 2147483647 or player in rows or not _valid(sample):
            return None
        rows[player] = tuple(sample)
    return header, rows


def _project(mailbox, scope, serial, rows):
    visit, _, save, _ = scope
    body = "".join(f"{player}|{flags}|{pitch}|{yaw}|{lean}\n" for player, (flags, pitch, yaw, lean) in rows.items())
    mailbox.publish_avatar_poses(f"stock-avatar-motion-v1\n{visit.hex()}\n{save}\n{serial}\n{body}".encode("ascii"))


def _player(game, pawn):
    player = game.get(native_footsteps.PLAYER_ROWS, {}).get(pawn)
    if type(player) is int and 0 <= player <= 2147483647:
        return player
    if game.get("pawns", {}).get("local", {}).get("name") == pawn:
        row = resident_avatar.local_row(game)
        if row is not None:
            return resident_avatar.decode_row(row)[0]
    return None


def _owner(game, member, lease):
    if lease is not None and member and member["connected"]:
        pawn = member["pawn"]
        player = _player(game, pawn)
        if player is not None:
            return lease, pawn, player
    return None


async def relay(host, bridge, transport):
    mailbox = bridge.local_bridge
    scope, local, local_seen = None, None, 0.
    samples, sent, published = {}, {}, {}
    projected_at = 0.
    sequence = 0

    def receive(guest, packet):
        if scope is None or host.transitioning or host.stopping or len(packet) != _HEADER.size + _SAMPLE.size:
            return
        meta = _header(packet)
        if not meta or meta[0] != scope[0] or _scope(host.last_game, host.zone_epoch) != scope:
            return
        identity = host.authenticated_guest(guest)
        if identity is None or host.guest_leave_pending(guest):
            return
        character = identity[1]
        owner = _owner(host.last_game, host.native_recipients().get(character), host.guest_lease_ids().get(character))
        sample = _SAMPLE.unpack_from(packet, _HEADER.size)
        if owner is None or not _valid(sample):
            return
        prior = samples.get(character)
        if prior and prior[0] == owner and meta[1] <= prior[1]:
            return
        now = time.monotonic()
        if now - host.last_seen >= 1.5:
            return
        samples[character] = owner, meta[1], sample, now
        lease, pawn, _ = owner
        host.report_guest_motion_sprint(mailbox, character, lease, pawn, bool(sample[0] & _SPRINTING), now)

    transport.set_avatar_pose_handler(receive)
    try:
        async for _ in network_ticks():
            if host.stopping:
                return
            now, game = time.monotonic(), host.last_game
            current = (_scope(game, host.zone_epoch) if game.get("state") == "hosting" and not host.transitioning
                       and now - host.last_seen < 1.5 else None)
            if current != scope:
                scope, local, local_seen, projected_at = current, None, 0., 0.
                samples.clear()
                sent.clear()
                published.clear()
            sample = _local(mailbox.take_avatar_pose(), scope)
            if scope is None:
                continue
            if sample is not None:
                local, local_seen = sample, now
            leases = host.guest_lease_ids()
            owners = {character: owner for character, member in host.native_recipients().items()
                      if (owner := _owner(game, member, leases.get(character))) is not None}
            for character in sent.keys() - owners.keys():
                del sent[character]
            remote = {}
            lead = _player(game, scope[3])
            for character, (owner, _, motion, seen) in tuple(samples.items()):
                if owner != owners.get(character):
                    del samples[character]
                elif now - seen <= SAMPLE_MAX_AGE and owner[2] != lead:
                    remote[owner[2]] = motion
            frame = dict(remote)
            if lead is not None and local is not None and now - local_seen <= SAMPLE_MAX_AGE:
                frame[lead] = local
            if len(frame) > _MAX_ROWS:
                continue
            sequence = sequence % 4294967295 + 1
            offered = {}

            def view_for(guest):
                identity = host.authenticated_guest(guest)
                if identity is None or host.guest_leave_pending(guest):
                    return None
                character = identity[1]
                owner = owners.get(character)
                if owner is None:
                    return None
                # The player already has their own pose. Their movements should
                # only cause sends to the other seats.
                view = {player: motion for player, motion in frame.items() if player != owner[2]}
                if prior := sent.get(character):
                    cached_owner, previous, sent_at = prior
                    if owner == cached_owner and view == previous and (not view or now - sent_at < _REFRESH):
                        return None
                elif not view:
                    return None
                offered[guest] = character, owner, view
                return _HEADER.pack(_VERSION, scope[0], sequence) + b"".join(
                    _ROW.pack(player, *motion) for player, motion in sorted(view.items()))

            for guest in transport.send_avatar_views(view_for):
                character, owner, view = offered[guest]
                sent[character] = owner, view, now
            if remote != published or remote and now - projected_at >= _REFRESH:
                _project(mailbox, scope, sequence, remote)
                published, projected_at = remote, now
    finally:
        transport.set_avatar_pose_handler(None)


async def follow(client):
    mailbox, transport = client.bridge.local_bridge, client.transport
    coverage = client.avatar_motion_coverage
    scope, previous, received, sequence = None, None, 0, 0
    async for _ in network_ticks():
        if client.stopping:
            return
        game, now = client.last_game, time.monotonic()
        visit = client.stock_interaction_scope()
        current = _scope(game, visit[1]) if visit else None
        binding = (visit, current[2]) if current else None
        if current != scope or binding != coverage.binding:
            scope, previous, received = current, None, 0
            coverage.clear()
            coverage.binding = binding
        sample = _local(mailbox.take_avatar_pose(), scope)
        packet = transport.take_avatar_pose()
        if scope is None:
            continue
        if sample is not None and (sample != previous or now - coverage.sent_at >= _REFRESH):
            sequence = sequence % 4294967295 + 1
            if transport.send_avatar_pose(_HEADER.pack(_VERSION, scope[0], sequence) + _SAMPLE.pack(*sample)):
                previous, coverage.sent_at = sample, now
        decoded = _download(packet) if packet is not None else None
        if decoded and decoded[0][0] == scope[0] and decoded[0][1] > received:
            received = decoded[0][1]
            coverage.received_at = now
            rows = decoded[1]
            rows.pop(_player(game, scope[3]), None)
            _project(mailbox, scope, received, rows)

"""Relay stock avatar appearance by an admitted engine PlayerState identity."""

from collections import Counter
from functools import lru_cache
import re

from . import native_footsteps
from .content_paths import named_actor
from .local_bridge import spatial_cue_matches
from . import party_hud
from .party import REQUEST_ID


STATUS_TAG = "native-resident-avatar-look"
LOCAL = "native_resident_avatar_local"
FRAME = "native_resident_avatar_view"
REPORT = "resident_avatar_look"
ACK = "resident_avatar_look_ack"
REQUEST_LOOK = 0
PROJECT = "native-resident-avatar-project"
LIMIT = 16
ROW_LIMIT = 2496
BODY_LIMIT = LIMIT * (ROW_LIMIT + 1) + party_hud.ROW_LIMIT * (2 * party_hud.NAME_LIMIT + 23)
_SIGNED = re.compile(r"-1|0|[1-9][0-9]{0,9}")
_REVISION = re.compile(r"[1-9][0-9]{0,15}")
_ASSET = re.compile(r"/(?:[A-Za-z0-9_-]+/)+([A-Za-z0-9_-]+)\.\1")
_CLASS = re.compile(r"/(?:[A-Za-z0-9_-]+/)+([A-Za-z0-9_-]+)\.\1_C")
_COLOR = re.compile(r"[0-8]\.[0-9]{5}(?:,[0-8]\.[0-9]{5}){3}")
_LIGHTER = "/Game/Classes/Equipment/Eqp_Lighter.Eqp_Lighter_C"
_FLASHLIGHTS = re.compile(r"(0|[1-9]|10),(0|5|6),(0|[1-9]|10)")


def _path(value, pattern):
    return value == "-" or len(value) <= 256 and pattern.fullmatch(value) is not None


@lru_cache(maxsize=64)
def _decode_row(row):
    parts = row.split("|")
    if len(parts) != 19:
        return None
    player, revision, eyes, tail, held, *fields, lighter, flashlights = parts
    lights = _FLASHLIGHTS.fullmatch(flashlights)
    if (not _SIGNED.fullmatch(player) or not 0 <= int(player) <= 2147483647
            or not _REVISION.fullmatch(revision) or not _SIGNED.fullmatch(eyes) or not -1 <= int(eyes) <= 20
            or tail not in {"0", "1", "2"} or held not in {"0", "1", "2", "3", "4"} or lighter not in {"0", "1", "2", "3"}
            or not lights or held == "0" and lights.group(1, 2) != ("0", "0")):
        return None
    colors, assets, gear = fields[:3], fields[3:9], fields[9:]
    for color in colors:
        if color == "-":
            continue
        if not _COLOR.fullmatch(color) or any(float(channel) > 8 for channel in color.split(",")):
            return None
    if not all(_path(path, _ASSET) for path in assets) or not all(_path(path, _CLASS) for path in gear):
        return None
    expected_tail = "1" if assets[3] != "-" else "2" if assets[4] != "-" else "0"
    if (tail != expected_tail or (held == "0") != (gear[2] == "-")
            or lighter != "0" and (held != "1" or gear[2] != _LIGHTER)
            or lights.group(3) != "0" and gear[1] == "-"):
        return None
    return int(player), int(revision)


def decode_row(row):
    return _decode_row(row) if isinstance(row, str) and 0 < len(row) <= ROW_LIMIT and row.isascii() else None


def parse_local(fields, area):
    if len(fields) != 7 or fields[0] != STATUS_TAG:
        return None
    _, session, visit, save, level, pawn, row = fields
    if (level != area or not named_actor(area, pawn, "Player_FP_C")
            or not all(REQUEST_ID.fullmatch(token) and token != "0" * 32 for token in (session, visit, save))
            or not decode_row(row)):
        return None
    return {"scope": (session, visit, save, level, pawn), "row": row}


def local_row(game, *, guest_scope=None):
    local = game.get(LOCAL)
    if not local:
        return None
    session, visit, save, level, pawn = local["scope"]
    if (save, level, pawn) != (game.get("save_scope"), game.get("map"),
                               game.get("pawns", {}).get("local", {}).get("name")):
        return None
    if guest_scope is not None and guest_scope != (session, visit, level, pawn):
        return None
    return local["row"]


class HostLooks:
    def __init__(self):
        self.scope = None
        self.host_look = None
        self.guests = {}

    def _current(self, host, recipients=None):
        game = host.last_game
        scope = game.get("map"), host.zone_epoch
        if scope != self.scope:
            self.scope = scope
            self.host_look = None
            self.guests.clear()
        if host.transitioning or host.stopping or game.get("state") != "hosting":
            return None, {}
        return scope, host.native_recipients() if recipients is None else recipients

    @staticmethod
    def _owner(host, character, member):
        if not member or not member["connected"]:
            return None
        pawn = member["pawn"]
        player = host.last_game.get(native_footsteps.PLAYER_ROWS, {}).get(pawn)
        lease = host.guest_lease_ids().get(character)
        return (lease, pawn, player) if lease and type(player) is int else None

    def receive(self, host, character, row):
        scope, members = self._current(host)
        identity = decode_row(row)
        owner = self._owner(host, character, members.get(character))
        if scope is None or not identity or not owner or identity[0] != owner[2]:
            return
        previous = self.guests.get(character)
        if previous is None or previous[0] != owner or identity[1] > previous[1]:
            self.guests[character] = owner, identity[1], row
            return identity[1]
        if row == previous[2]:
            return identity[1]

    def _host_row(self, game, players):
        pawn = game.get("pawns", {}).get("local", {}).get("name")
        binding = game.get("save_scope"), pawn
        observed = players.get(pawn)
        if (row := local_row(game)) is not None and (identity := decode_row(row)) is not None:
            player, _ = identity
            if type(observed) is not int or observed == player:
                self.host_look = binding, player, row
                return row
        if self.host_look is not None:
            previous, player, row = self.host_look
            if binding != previous or (type(observed) is int and observed != player):
                self.host_look = None
            elif type(observed) is int:
                return row
        return None

    def needs_guest_look(self, host, character, member):
        return character not in self.guests and self._owner(host, character, member) is not None

    def source_rows(self, host, *, recipients=None):
        """Current authored looks keyed by guest character, with None for the host."""
        scope, members = self._current(host, recipients)
        if scope is None:
            return {}
        rows = {}
        players = host.last_game.get(native_footsteps.PLAYER_ROWS, {})
        if (local := self._host_row(host.last_game, players)) is not None:
            rows[None] = local
        leases = host.guest_lease_ids()
        # The sender already received an acknowledgement. Keep the look
        # dormant while its admission exists but the pawn is unverified.
        for character, ((lease, pawn, player), _, row) in tuple(self.guests.items()):
            member = members.get(character)
            observed_player = players.get(pawn)
            if (leases.get(character) != lease or (member and member["pawn"] != pawn)
                    or (type(observed_player) is int and observed_player != player)):
                del self.guests[character]
            elif member and member["connected"] and type(observed_player) is int and observed_player == player:
                rows[character] = row
        return rows

    def rows(self, host, *, host_look, exclude=None, recipients=None):
        sources = self.source_rows(host, recipients=recipients)
        rows = [(decode_row(row)[0], row) for seat, row in sources.items()
                if (host_look if seat is None else seat != exclude)]
        ids = Counter(player for player, _ in rows)
        return tuple(sorted(row for player, row in rows if ids[player] == 1))[:LIMIT]

    def frame(self, host, exclude, *, recipients=None):
        rows = self.rows(host, host_look=True, exclude=exclude, recipients=recipients)
        return {"map": self.scope[0], "epoch": self.scope[1], "rows": list(rows)} if rows else None


def guest_rows(frame, area, epoch):
    if frame is None:
        return ()
    if (not isinstance(frame, dict) or (frame.get("map"), frame.get("epoch")) != (area, epoch)
            or not isinstance((rows := frame.get("rows")), list) or len(rows) > LIMIT):
        return None
    identities = [decode_row(row) for row in rows]
    if any(identity is None for identity in identities) or len({item[0] for item in identities}) != len(rows):
        return None
    return tuple(rows)


class View:
    def __init__(self):
        self.applied = None

    async def sync(self, bridge, game, session, epoch, rows, party=()):
        if rows is None or party is None or not isinstance(session, str) or not REQUEST_ID.fullmatch(session):
            return
        area, save = game.get("map"), game.get("save_scope")
        pawn = game.get("pawns", {}).get("local", {}).get("name")
        if (not isinstance(epoch, str) or not REQUEST_ID.fullmatch(epoch)
                or not isinstance(save, str) or not REQUEST_ID.fullmatch(save)
                or not named_actor(area, pawn, "Player_FP_C")):
            return
        scope = session, epoch, area, save, pawn
        if self.applied is None or self.applied[0] != scope:
            self.applied = scope, None
        content = rows, party
        if self.applied[1] == content:
            return
        roster = tuple(f"party\t{player}\t{percent}\t{int(downed)}\t{name.encode('utf-8').hex()}"
                       for player, name, percent, downed in party)
        body = ("\n".join((*rows, *roster)) + "\n").encode("ascii") if rows or roster else b"-\n"
        identity = "@".join((session, save, pawn))
        try:
            reply = await bridge.command(PROJECT, area, epoch, identity, catalog_body=body,
                                         timeout=.18, update_status=False, skip_if_busy=True)
        except (OSError, RuntimeError):
            return
        if self.applied[0] == scope and spatial_cue_matches(game, reply) and reply.get("ack", {}).get("message") == "staged":
            self.applied = scope, content

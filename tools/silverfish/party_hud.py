"""Current-visit party display data keyed by admitted Unreal PlayerState identity."""

from collections import Counter
import math
import re

from .native_footsteps import PLAYER_ROWS


HOST_NAME = "native-resident-party-host-name"
KEY = "native_resident_party_hud"
ROW_LIMIT = 5
NAME_LIMIT = 256
_NAME_CONTROL = re.compile(r"[\x00-\x1f\x7f]")


def valid_name(value):
    if not isinstance(value, str) or not value.strip() or _NAME_CONTROL.search(value):
        return False
    try:
        return len(value.encode("utf-8")) <= NAME_LIMIT
    except UnicodeError:
        return False


def valid_player(value):
    return type(value) is int and 0 <= value <= 2**31 - 1


def health_percent(current, maximum):
    if not all(type(value) in (int, float) and 0 <= value <= 1e9 for value in (current, maximum)):
        return -1
    return min(100, math.floor(current / maximum * 100 + .5)) if maximum else -1


def members(host, exclude, *, recipients=None):
    game = host.last_game
    if host.transitioning or host.stopping or game.get("state") != "hosting":
        return ()
    if recipients is None:
        recipients = host.native_recipients()
    identities = game.get(PLAYER_ROWS, {})
    local = game.get("pawns", {}).get("local", {})
    players = host.party["players"]
    readback = host.native_health_readback
    health = readback[2] if readback and readback[:2] == (host.zone_epoch, game.get("map")) else {}
    admitted = [(character, recipient["pawn"]) for character, recipient in recipients.items() if recipient["connected"]]
    names = host.store.character_names(character for character, _ in admitted)
    names["host"] = game.get(HOST_NAME, "Host")
    sources = [("host", local.get("name")), *admitted]
    counts = Counter(identities.get(pawn) for _, pawn in sources)
    rows = []
    for character, pawn in sources:
        player_id = identities.get(pawn)
        member = players.get(character)
        if character == exclude or not valid_player(player_id) or counts[player_id] != 1 or not member:
            continue
        name = names.get(character)
        if not valid_name(name):
            name = "Host" if character == "host" else "Guest"
        downed = member["downed"]
        percent = 0 if downed else health_percent(health.get(character, member["health"]), member["max_health"])
        rows.append((player_id, name, percent, downed))
    return tuple(sorted(rows))[:ROW_LIMIT]


def frame(host, exclude, *, recipients=None):
    rows = members(host, exclude, recipients=recipients)
    return {"map": host.last_game["map"], "epoch": host.zone_epoch, "rows": [list(row) for row in rows]} if rows else None


def read_members(view, area, epoch):
    if view is None:
        return ()
    if not isinstance(view, dict) or (view.get("map"), view.get("epoch")) != (area, epoch):
        return None
    rows = view.get("rows")
    if not isinstance(rows, list) or len(rows) > ROW_LIMIT:
        return None
    parsed = []
    ids = set()
    for row in rows:
        if not isinstance(row, list) or len(row) != 4:
            return None
        player_id, name, percent, downed = row
        if (not valid_player(player_id) or player_id in ids or not valid_name(name)
                or type(percent) is not int or not -1 <= percent <= 100
                or type(downed) is not bool or (downed and percent != 0)):
            return None
        parsed.append(tuple(row))
        ids.add(player_id)
    return tuple(parsed)

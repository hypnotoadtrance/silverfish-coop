import re

from .native_guest_drop_record import valid_id
from .native_map_preflight import valid_campaign_package

KEY = "native_destructible_roster"
RESIDENT_COMMAND = "native-resident-breakables-project"
RESIDENT_REPLY = "native-resident-breakables-reply"
MAX_ROSTER_BYTES = 30 * 1024
_MAX_ACTORS = 512
_ACTOR_ID = re.compile(r"[A-Za-z0-9_]{1,96}")
_STREAM_ID = re.compile(r"(/[A-Za-z0-9_/-]+)\.[A-Za-z0-9_-]+:PersistentLevel(?:\.[A-Za-z0-9_-]+)?")


def valid_roster(ids):
    if (not isinstance(ids, list) or len(ids) > _MAX_ACTORS
            or any(not isinstance(actor, str) or len(actor) > 384 for actor in ids)
            or sum(len(actor) + 1 for actor in ids) > MAX_ROSTER_BYTES + 1
            or any(left >= right for left, right in zip(ids, ids[1:]))):
        return False
    scopes = set()
    for actor in ids:
        if _ACTOR_ID.fullmatch(actor):
            continue
        match = _STREAM_ID.fullmatch(actor)
        if not match:
            return False
        if actor.endswith(":PersistentLevel"):
            if not valid_campaign_package(match[1]):
                return False
            scopes.add(actor)
        elif actor.rsplit(".", 1)[0] not in scopes:
            return False
    return True


class HostRoster:
    """Keep the last observed contents of each streamed level for this visit."""

    def __init__(self):
        self.scope = None
        self.observed = None
        self.rows = None

    def observe(self, game, epoch):
        scope = game["map"], epoch
        if self.scope != scope:
            self.scope = scope
            self.observed = self.rows = None
        incoming = game.get(KEY)
        if incoming == self.observed or not valid_roster(incoming):
            return self.rows
        self.observed = list(incoming)
        rows = list(incoming)
        if self.rows is not None:
            # A level marker is an observation even when no intact actors remain.
            scopes = {actor for actor in incoming if actor.endswith(":PersistentLevel")}
            unsampled = {}
            for actor in self.rows:
                if actor.startswith("/"):
                    level = actor.partition(":PersistentLevel")[0] + ":PersistentLevel"
                    if level not in scopes:
                        unsampled.setdefault(level, []).append(actor)
            size = sum(len(actor) + 1 for actor in rows)
            for group in unsampled.values():
                group_size = sum(len(actor) + 1 for actor in group)
                if len(rows) + len(group) <= _MAX_ACTORS and size + group_size <= MAX_ROSTER_BYTES + 1:
                    rows.extend(group)
                    size += group_size
            rows.sort()
        self.rows = rows
        return rows


def resident_reply(raw, fields):
    row = raw.rstrip("\n").split("\t")
    if len(row) != 6 or row[:5] != [RESIDENT_REPLY, "1", fields[0], fields[2], fields[4]]:
        raise RuntimeError("The destructible roster reply belongs to another visit")
    if row[5] != "accepted":
        raise RuntimeError("The resident destructible roster could not be applied")
    return {"native_destructible_view": {"map": row[3], "epoch": row[4]}}


class Playback:
    def __init__(self):
        self.applied = None

    async def project_resident(self, client, frame, visit):
        if visit is None or visit != client.stock_interaction_scope() or not isinstance(frame, dict):
            return
        session, epoch, area, pawn = visit
        ids = frame.get("actors")
        if ((frame.get("map"), frame.get("epoch")) != (area, epoch)
                or not isinstance(ids, list) or len(ids) > _MAX_ACTORS):
            return
        save_scope = client.last_game.get("save_scope")
        if not valid_id(save_scope):
            return
        fingerprint = visit, save_scope, tuple(ids)
        if self.applied == fingerprint or not valid_roster(ids):
            return
        result = await client.bridge.command(RESIDENT_COMMAND, area, session, epoch, save_scope,
            pawn, "|".join(ids) or "-", timeout=1.5, update_status=False)
        if (client.stock_interaction_scope() == visit and client.last_game.get("save_scope") == save_scope and
                result.get("native_destructible_view") == {"map": area, "epoch": epoch}):
            self.applied = fingerprint

    async def project(self, bridge, game, frame, epoch):
        area = game.get("map")
        view = game.get("native_destructible_view")
        if game.get("state") != "connected" or not isinstance(view, dict) or view.get("map") != area:
            self.applied = None
            return game
        if not isinstance(frame, dict) or not valid_id(epoch) or (frame.get("map"), frame.get("epoch")) != (area, epoch):
            return game
        ids = frame.get("actors")
        if not isinstance(ids, list) or len(ids) > _MAX_ACTORS:
            return game
        fingerprint = (area, epoch, tuple(ids))
        if view.get("epoch") == epoch and self.applied == fingerprint:
            return game
        if not valid_roster(ids):
            return game
        updated = await bridge.command("native-destructible-apply", area, epoch, *(ids or ["-"]), timeout=1.5)
        if updated.get("native_destructible_view") == {"map": area, "epoch": epoch}:
            self.applied = fingerprint
        return updated

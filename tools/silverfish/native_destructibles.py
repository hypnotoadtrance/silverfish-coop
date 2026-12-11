import re
import time

from .content_paths import placed_prop_name
from .local_bridge import LocalCommandDeferred
from .native_guest_drop_record import valid_id
from .native_map_preflight import valid_campaign_package

KEY = "native_destructible_roster"
OVERFLOW_KEY = "native_destructible_overflow"
RETIRED_KEY = "native_destructible_streamed_retirements"
RESIDENT_COMMAND = "native-resident-breakables-project"
RESIDENT_REPLY = "native-resident-breakables-reply"
MAX_ROSTER_BYTES = 30 * 1024
MAX_BODY_BYTES = 3 * (MAX_ROSTER_BYTES + 1)
_MAX_ACTORS = 512
_MAX_ACTOR_ID = 384
_STREAM_ID = re.compile(r"(/[A-Za-z0-9_/-]+)\.[A-Za-z0-9_-]+:PersistentLevel(?:\.([A-Za-z0-9_-]{1,96}))?")


def valid_roster(ids):
    if (not isinstance(ids, list) or len(ids) > _MAX_ACTORS
            or any(not isinstance(actor, str) or len(actor) > _MAX_ACTOR_ID for actor in ids)
            or sum(len(actor) + 1 for actor in ids) > MAX_ROSTER_BYTES + 1
            or any(left >= right for left, right in zip(ids, ids[1:]))):
        return False
    scopes = set()
    for actor in ids:
        if placed_prop_name(actor):
            continue
        match = _STREAM_ID.fullmatch(actor)
        if not match:
            return False
        if match[2] is None:
            if not valid_campaign_package(match[1]):
                return False
            scopes.add(actor)
        elif not placed_prop_name(match[2]) or actor.rsplit(".", 1)[0] not in scopes:
            return False
    return True


def valid_streamed_retirements(ids):
    if (not isinstance(ids, list) or len(ids) > _MAX_ACTORS
            or any(not isinstance(actor, str) or len(actor) > _MAX_ACTOR_ID for actor in ids)
            or sum(len(actor) + 1 for actor in ids) > MAX_ROSTER_BYTES + 1
            or len(set(ids)) != len(ids)):
        return False
    for actor in ids:
        match = _STREAM_ID.fullmatch(actor)
        if not match or not placed_prop_name(match[2]) or not valid_campaign_package(match[1]):
            return False
    return True


def parse_streamed_retirements(raw):
    if not raw or len(raw) > MAX_ROSTER_BYTES:
        return None
    ids = raw.split("|")
    return ids if valid_streamed_retirements(ids) else None


class HostRoster:
    """Keep the last observed contents of each streamed level for this visit."""

    def __init__(self):
        self.scope = None
        self.observed = None
        self.observed_retired = None
        self.rows = None
        self.overflow = None
        self.retired = []
        self.streamed = {}

    def observe(self, game, epoch):
        scope = game["map"], epoch
        if self.scope != scope:
            self.scope = scope
            self.observed = self.observed_retired = self.rows = self.overflow = None
            self.retired = []
            self.streamed.clear()
        incoming = game.get(KEY)
        retired = game.get(RETIRED_KEY)
        if (incoming == self.observed and retired == self.observed_retired) or not valid_roster(incoming):
            return self.rows
        self.observed = list(incoming)
        self.observed_retired = retired

        # Keep complete level observations in a separate bounded history so a
        # crowded live snapshot cannot erase rooms that the host unloaded.
        live = {}
        for actor in incoming:
            if actor.startswith("/"):
                level = actor.partition(":PersistentLevel")[0] + ":PersistentLevel"
                live.setdefault(level, []).append(actor)
        limit = MAX_ROSTER_BYTES + 1
        for level, group in live.items():
            self.streamed.pop(level, None)
            self.streamed[level] = group, sum(len(actor) + 1 for actor in group)
        if retired:
            # The worker may miss the last live observation before a room unloads.
            retired_ids = set(retired)
            for level, (group, _) in self.streamed.items():
                if level in live:
                    continue
                remaining = [actor for actor in group if actor not in retired_ids]
                if len(remaining) != len(group):
                    self.streamed[level] = remaining, sum(len(actor) + 1 for actor in remaining)
        count = sum(len(group) for group, _ in self.streamed.values())
        size = sum(group_size for _, group_size in self.streamed.values())
        while count > _MAX_ACTORS or size > limit:
            group, group_size = self.streamed.pop(next(iter(self.streamed)))
            count -= len(group)
            size -= group_size

        rows = list(incoming)
        overflow = []
        size = sum(len(actor) + 1 for actor in rows)
        for level, (group, group_size) in reversed(self.streamed.items()):
            if level in live:
                continue
            if len(rows) + len(group) <= _MAX_ACTORS and size + group_size <= limit:
                rows.extend(group)
                size += group_size
            else:
                overflow.extend(group)
        if len(rows) != len(incoming):
            rows.sort()
        self.rows = rows
        self.overflow = sorted(overflow) or None
        # A complete room already encodes destruction by omitting the actor.
        self.retired = sorted(actor for actor in (retired or ())
                              if (level := actor.rsplit(".", 1)[0]) not in live and level not in self.streamed)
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
        self.retry = None

    async def project_resident(self, client, frame, visit, *, overflow=None):
        if visit is None or visit != client.stock_interaction_scope() or not isinstance(frame, dict):
            return
        session, epoch, area, pawn = visit
        ids = frame.get("actors")
        if ((frame.get("map"), frame.get("epoch")) != (area, epoch)
                or not isinstance(ids, list) or len(ids) > _MAX_ACTORS):
            return
        extra = []
        if overflow is not None:
            if (not isinstance(overflow, dict) or (overflow.get("map"), overflow.get("epoch")) != (area, epoch)
                    or not isinstance(extra := overflow.get("actors"), list) or not 0 < len(extra) <= _MAX_ACTORS):
                return
        save_scope = client.last_game.get("save_scope")
        if not valid_id(save_scope):
            return
        retired = frame.get("retired", [])
        if not isinstance(retired, list) or len(retired) > _MAX_ACTORS:
            return
        fingerprint = visit, save_scope, tuple(ids), tuple(extra), tuple(retired)
        if (self.applied == fingerprint
                or self.retry and self.retry[0] == fingerprint and time.monotonic() < self.retry[1]
                or not valid_roster(ids)):
            return
        payload = "|".join(ids) or "-"
        options = {}
        if extra and (not valid_roster(extra) or not all(actor.startswith("/") for actor in extra)
                      or not set(ids).isdisjoint(extra)):
            return
        if retired and (not valid_streamed_retirements(retired)
                        or any(left >= right for left, right in zip(retired, retired[1:]))
                        or not set(retired).isdisjoint(ids) or not set(retired).isdisjoint(extra)):
            return
        if extra or retired:
            pages = [payload, "|".join(extra) or "-"]
            if retired:
                pages.append("|".join(retired))
            options["catalog_body"] = ("\n".join(pages) + "\n").encode("ascii")
            payload = "@"
        try:
            result = await client.bridge.command(RESIDENT_COMMAND, area, session, epoch, save_scope,
                pawn, payload, timeout=.35, update_status=False, skip_if_busy=True, **options)
        except LocalCommandDeferred:
            # Keep input and other world updates moving while a local command owns the lane.
            return
        except (OSError, ValueError, RuntimeError):
            self.retry = fingerprint, time.monotonic() + .25
            raise
        if client.stock_interaction_scope() != visit or client.last_game.get("save_scope") != save_scope:
            return
        if result.get("native_destructible_view") == {"map": area, "epoch": epoch}:
            self.applied, self.retry = fingerprint, None
        else:
            self.retry = fingerprint, time.monotonic() + .25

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

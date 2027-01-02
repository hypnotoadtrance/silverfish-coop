"""Share one exact placed stock pickup over the ordinary native session."""

import asyncio
from collections import OrderedDict
import contextlib
from dataclasses import dataclass, field
from itertools import batched, islice
import re
import time

from . import native_dead_drop, native_inventory_grant, native_loose_pickup, native_loot, native_mushrooms, native_pickup_audio, party
from .authored_loot import same_pose, valid_item_transform
from .content_paths import actor_source_map, item_class_name, named_actor
from .local_bridge import LocalCommandDeferred, LocalCommandNotSubmitted
from .native_gold import valid_guid
from .native_map_preflight import valid_campaign_package
from .resident_projection_retry import projection_binding


ACTION = "native-resident-placed-pickup"
VIEW = "native-resident-placed-pickup-view"
RESPAWNS = "native-resident-placed-respawns"
RESPAWN_STATUS = "native-resident-placed-respawn-revision"
RESPAWN_REVISION = "native_resident_placed_respawn_revision"
FRAME = "native_resident_placed_pickups"
HOST_INPUT = b"native-resident-placed-pickup-host\t"
GUEST_INPUT = b"native-resident-placed-pickup-guest\t"
PENDING = "native_placed_pickup_reply_pending"
_QUEST_ROOM_HIDDEN = "native_placed_pickup_quest_room_hidden"
BRIDGE_BUSY = "native_placed_pickup_bridge_busy"
REPLY = ACTION + "-reply"
RESPAWN_REPLY = RESPAWNS + "-reply"
_APPLIED = frozenset(("added", "present", "merged"))
_VIEW_RESULTS = {"apply": _APPLIED, "apply-inventory": _APPLIED,
                 "apply-auto": _APPLIED, "apply-inventory-auto": _APPLIED, "retire": {"retired"}, "restore": {"restored"},
                 "replenish": {"replenished"},
                 "place": {"placed"}, "retire-streamed-host": {"retired"}, "place-quest": {"placed"},
                 "retire-quest-host": {"retired"}, "clear-quest": {"cleared"}}
_VIEW_LENGTHS = {"apply": 13, "apply-inventory": 13, "apply-auto": 13, "apply-inventory-auto": 13, "retire": 10, "restore": 10, "replenish": 10,
                 "place": 11, "retire-streamed-host": 10,
                 "place-quest": 12, "retire-quest-host": 11, "clear-quest": 11}
QUEST_RENEW = "renew-quests"
_REFUSAL = re.compile(r"[a-z][a-z0-9_]{1,127}")
_QUANTITY = re.compile(r"[1-9][0-9]{0,9}")
_COUNTER = re.compile(r"0|[1-9][0-9]{0,15}")
_CRITTER = re.compile(r"critter:([^#]{1,180})#([1-9][0-9]{0,4})")
_CRITTER_ITEMS = frozenset(f"/Game/Classes/Items/Item_{item}.Item_{item}_C"
                           for item in ("LiveFrog", "LiveWeta", "DeadBeetle"))
_MAX_REPLAYS = 4 * party.RECENT_ACTIONS
_NATIVE_RECEIPT_CAPACITY = 64  # PlacedPickupReceipt in local_bridge.cpp
_VIEW_BATCH = 8
_VIEW_RETRY_SECONDS = .5
_QUEST_RENEW_BATCH = 32  # Native renew-quests command capacity.
_QUEST_BATCH = 4
_QUEST_RENEWAL = .8
_QUEST_RETRY_SECONDS = .4
_QUEST_QUALIFICATION_RETRY = 2.5
_QUEST_MAX_AGE = 1.5
_QUEST_COMMAND_TIMEOUT = .2
_QUEST_RECHECK_REFUSALS = frozenset((
    "native_quest_placement_identity_unqualified",
    "native_quest_placement_capacity_unavailable",
))
_QUEST_TERMINAL_REFUSALS = frozenset((
    "native_quest_placement_transform_unqualified",
    "native_quest_placement_retired",
))
_MAX_RESPAWNS = 2048
_EMPTY_LEDGER = {}


class PickupReplyError(RuntimeError):
    """The engine has not identified the result of this command."""


class PickupRefused(party.RuleError):
    """A typed refusal from the current game-thread command."""


def _token(value):
    return isinstance(value, str) and value != "0" * 32 and party.REQUEST_ID.fullmatch(value) is not None


def _lease_ids(text):
    if not text:
        return []
    values = text.split(",")
    if (len(values) > _QUEST_RENEW_BATCH or any(not _QUANTITY.fullmatch(value) for value in values)
            or any(int(value) > 0xffffffff for value in values) or len(set(values)) != len(values)):
        raise PickupReplyError("Invalid native quest placement leases")
    return list(map(int, values))


def source_map(source, class_path):
    # A critter marker identifies a live native actor for the current visit.
    if not isinstance(source, str) or not item_class_name(class_path):
        return None
    if drop := native_dead_drop.BY_OCCURRENCE.get(source):
        return drop.map if class_path == drop.class_path else None
    if source.startswith("critter:"):
        match = _CRITTER.fullmatch(source)
        return (match[1] if match and valid_campaign_package(match[1]) and int(match[2]) <= 65535
                and class_path in _CRITTER_ITEMS else None)
    if source.startswith(native_mushrooms.SOURCE_PREFIX):
        return None if class_path in native_loot.CASH_RANGES else native_mushrooms.placed_source_map(source)
    return actor_source_map(source)


def _same_quest_placement(current, previous):
    return current is not None and (current is previous or (
        previous is not None and current["class_path"] == previous["class_path"]
        and current["quest"] == previous["quest"] and same_pose(current["transform"], previous["transform"])
    ))


def _quest_source(area, source, class_path, quest):
    return (native_loose_pickup._quest_source(area, source, class_path, quest)
            and source not in native_dead_drop.BY_OCCURRENCE)


def parse_target(value):
    """Decode epoch@actor-occurrence@class; map comes from the exact occurrence."""
    if not isinstance(value, str) or len(value) > 858:
        raise party.RuleError("native_placed_pickup_invalid_target")
    fields = value.removesuffix("@auto").split("@", 2)
    if len(fields) != 3 or not _token(fields[0]) or not source_map(*fields[1:]):
        raise party.RuleError("native_placed_pickup_invalid_target")
    return tuple(fields)


def wants_auto_equip(value):
    return value.endswith("@auto")


def target(epoch, source, class_path, *, auto_equip=False):
    value = f"{epoch}@{source}@{class_path}"
    if auto_equip:
        value += "@auto"
    parse_target(value)
    return value


def _item(guid, class_path, text):
    if not isinstance(text, str):
        raise PickupReplyError("Invalid native placed pickup item")
    try:
        _, _, _, stack_only = native_inventory_grant.parse_item(f"{guid}@{class_path}@{text}")
    except ValueError as error:
        raise PickupReplyError("Invalid native placed pickup item") from error
    if stack_only:
        raise PickupReplyError("Invalid native placed pickup item")


def _merge(fields):
    if len(fields) != 4 or fields[0] != "merge" or not all(map(_QUANTITY.fullmatch, fields[1:])):
        raise PickupReplyError("Invalid native placed pickup merge")
    amount, before, after = map(int, fields[1:])
    if before + amount != after or after >= 2**31:
        raise PickupReplyError("Invalid native placed pickup merge")
    return {"amount": amount, "before": before, "after": after}


def verified_cash(class_path, credit):
    if not isinstance(credit, dict) or credit.keys() != {"amount", "before", "after"}:
        raise PickupReplyError("Missing native placed cash credit")
    amount, before, after = (credit[key] for key in ("amount", "before", "after"))
    if (not native_pickup_audio.stock_cash_amount(class_path, amount)
            or type(before) is not int or type(after) is not int
            or not 0 <= before < after < 2**31 or after - before != amount):
        raise PickupReplyError("Invalid native placed cash credit")
    return credit


def parse_reply(raw, request):
    """Verify a compact reply without changing the caller's current world snapshot."""
    if (not isinstance(raw, str) or len(raw) > native_inventory_grant.MAX_ITEM_BYTES + 512
            or not raw.endswith("\n") or len(request) < 2):
        raise PickupReplyError("Invalid native placed pickup reply")
    rows = [row.split("\t") for row in raw[:-1].split("\n")]
    header = rows[0]
    action = request[1]
    if len(header) != 6 or tuple(header[:4]) != (REPLY, "1", request[0], action):
        raise PickupReplyError("Unmatched native placed pickup reply")
    status, reason = header[4:]
    verb = request[9] if action == VIEW and len(request) >= 10 else None
    if verb == QUEST_RENEW and len(request) == 11:
        requested = _lease_ids(request[10])
        if not requested:
            raise PickupReplyError("Invalid native quest placement renewal request")
        if status == "error" and len(rows) == 1 and _REFUSAL.fullmatch(reason):
            raise PickupRefused(reason)
        if status != "renewed" or reason != "-" or len(rows) != 2 or len(rows[1]) != 2 or rows[1][0] != "leases":
            raise PickupReplyError("Invalid native quest placement renewal reply")
        renewed = _lease_ids(rows[1][1])
        if not set(renewed) <= set(requested):
            raise PickupReplyError("Unexpected native quest placement lease")
        return {"status": status, "leases": renewed}
    if action == ACTION and (len(request) == 9 or len(request) == 10 and request[9] == "auto"):
        expected = {"cash_credited"} if request[8] in native_loot.CASH_RANGES else {"claimed", "merged"}
    elif action == VIEW and len(request) >= 10 and len(request) == _VIEW_LENGTHS.get(request[9]):
        expected = _VIEW_RESULTS[request[9]]
    else:
        raise PickupReplyError("Invalid native placed pickup request")
    if not expected:
        raise PickupReplyError("Invalid native placed pickup request")
    if status == "error" and len(rows) == 1 and _REFUSAL.fullmatch(reason):
        raise PickupRefused(reason)
    if status not in expected or reason != "-":
        raise PickupReplyError("Invalid native placed pickup outcome")
    if action == VIEW:
        if verb == "place-quest":
            if len(rows) != 2 or len(rows[1]) != 2 or rows[1][0] != "leases":
                raise PickupReplyError("Missing native quest placement lease")
            lease = _lease_ids(rows[1][1])
            if len(lease) != 1:
                raise PickupReplyError("Invalid native quest placement lease")
            return {"status": status, "lease": lease[0]}
        if len(rows) == 1:
            return {"status": status}
    if action != ACTION or not 2 <= len(rows) <= 4:
        raise PickupReplyError("Incomplete native placed pickup outcome")
    if (status == "merged" and len(rows) < 3) or (status == "cash_credited" and len(rows) != 2):
        raise PickupReplyError("Incomplete native placed pickup outcome")
    item = rows[1]
    if status == "cash_credited":
        if len(item) != 6 or item[:2] != ["cash", "2"] or not all(map(_COUNTER.fullmatch, item[2:])):
            raise PickupReplyError("Invalid native placed cash row")
        amount, before, after, sequence = map(int, item[2:])
        credit = verified_cash(request[8], {"amount": amount, "before": before, "after": after})
        if not 0 < sequence < 2**53:
            raise PickupReplyError("Invalid native placed cash status sequence")
        return {"status": status, "mode": 2, "cash": credit, "sequence": sequence}
    if len(item) != 4 or item[0] != "item" or not valid_guid(item[1]) or item[2] not in ("0", "1", "2"):
        raise PickupReplyError("Invalid native placed pickup row")
    _item(item[1], request[8], item[3])
    result = {"status": status, "guid": item[1], "mode": int(item[2]), "text": item[3]}
    details = rows[2:]
    if status == "merged":
        merge, *details = details
        result["merge"] = _merge(merge)
    if details:
        metadata = details[0]
        if (len(details) != 1 or result["mode"] != 2 or len(metadata) != 2 or metadata[0] != "quest"
                or not _quest_source(request[3], request[7], request[8], metadata[1])):
            raise PickupReplyError("Invalid native quest pickup metadata")
        result["quest"] = metadata[1]
    return result


def parse_respawns(raw, request):
    if len(request) != 6 or len(raw) > 2 * 1024 * 1024 or not raw.endswith("\n"):
        raise PickupReplyError("Invalid stock respawn reply")
    rows = raw[:-1].split("\n")
    header = rows[0].split("\t")
    if (len(rows) > 1 + _MAX_RESPAWNS or len(header) != 9
            or tuple(header[:7]) != (RESPAWN_REPLY, "1", *request[:5])):
        raise PickupReplyError("Unmatched stock respawn reply")
    status, value = header[7:]
    if status == "error" and len(rows) == 1 and _REFUSAL.fullmatch(value):
        raise PickupRefused(value)
    if status != "accepted" or not _QUANTITY.fullmatch(value):
        raise PickupReplyError("Invalid stock respawn revision")
    if value == request[5]:
        if len(rows) != 1:
            raise PickupReplyError("Repeated stock respawn revision")
        return {"revision": int(value), "rows": None}
    stock = {}
    for body in rows[1:]:
        fields = body.split("\t")
        if len(fields) != 4:
            raise PickupReplyError("Invalid stock respawn occurrence")
        kind, source, class_path, availability = fields
        if (kind != "stock" or source in stock or actor_source_map(source) != request[3]
                or source_map(source, class_path) != request[3]
                or availability not in ("available", "hidden")):
            raise PickupReplyError("Unmatched stock respawn occurrence")
        stock[source] = class_path, availability == "available"
    return {"revision": int(value), "rows": stock}


def _host_visit(host):
    game = host.last_game
    session, epoch = host.control.generation, host.zone_epoch
    area, scope = game.get("map"), game.get("save_scope")
    if (host.resident_native_host and not host.stopping and game.get("state") == "hosting"
            and isinstance(area, str) and all(map(_token, (session, epoch, scope)))):
        return session, epoch, area, scope
    return None


@dataclass(frozen=True)
class Claim:
    visit: tuple[str, str, str, str]
    owner: str
    pawn: str
    operation: str
    source: str
    class_path: str
    game: dict = field(compare=False, repr=False)
    auto_equip: bool = False

    @property
    def key(self):
        return self.visit, self.owner, self.operation

    @property
    def owner_source(self):
        return self.pawn, self.source, self.class_path, self.auto_equip

    @property
    def fingerprint(self):
        return [ACTION, target(self.visit[1], self.source, self.class_path, auto_equip=self.auto_equip), None]


@dataclass
class PendingClaim:
    claim: Claim
    dispatch_index: int
    retry_at: float = 0.0
    last_deferred: str | None = None
    unverified: bool = False


class HostClaims:
    """Keep the placed source and its typed receipt together until the native outcome is known."""

    def __init__(self):
        self.pending = OrderedDict()
        self._dispatch_index = 0
        self._claim_visit = None
        self._replays = OrderedDict()
        self._lock = asyncio.Lock()
        self._publication = None
        self._quest_census = None
        self._stock_visit = None
        self._stock_revision = 0
        self._stock_respawns = {}
        self._stock_hidden_streams = {}
        self._retirement_scope = None
        self._retirements = OrderedDict()
        self._next_stock_probe = 0.0

    def _observe_claim_visit(self, visit):
        if self._claim_visit != visit:
            self._claim_visit = visit
            self.pending.clear()
            self._dispatch_index = 0

    @property
    def checkpoint_pending(self):
        return any(entry.unverified for entry in self.pending.values())

    def blocked(self, owner, source):
        if owner in self.pending or any(entry.claim.source == source for entry in self.pending.values()):
            return True
        # Do not let new results evict an unacknowledged command in the game.
        return any(entry.unverified and self._dispatch_index - entry.dispatch_index >= _NATIVE_RECEIPT_CAPACITY - 1
                   for entry in self.pending.values())

    def _stock_available(self, visit, source, class_path):
        return self._stock_visit == visit and self._stock_respawns.get(source) == (class_path, True)

    async def refresh_respawns(self, host, bridge):
        visit = _host_visit(host)
        if not visit or host.transitioning or host.native_checkpoint_unsafe or not bridge.local_bridge:
            return
        if self._stock_visit != visit:
            self._stock_visit, self._stock_revision, self._stock_respawns = visit, 0, {}
            self._stock_hidden_streams.clear()
            self._next_stock_probe = 0.0
            self._publication = None
        now = time.monotonic()
        if now < self._next_stock_probe:
            return
        session, epoch, area, scope = visit
        pawn = native_loot._scope(host, "host")
        if not named_actor(area, pawn, "Player_FP_C"):
            return
        if self._retirement_scope != (visit, pawn):
            self._retirement_scope = visit, pawn
            self._retirements.clear()
            for source, row in host.party.get(native_loose_pickup.STATE, _EMPTY_LEDGER).items():
                if not row.get("resident") or row["mode"] != 2 or row["map"] != area:
                    continue
                class_path = row["class_path"]
                if _quest_source(area, source, class_path, row.get("quest")):
                    self._retirements[source] = class_path, "retire-quest-host", row["quest"]
                elif "|" in source and source_map(source, class_path) == area:
                    self._retirements[source] = class_path, "retire-streamed-host"
        self._next_stock_probe = now + 1
        if self._retirements:
            source, (class_path, *arguments) = next(iter(self._retirements.items()))
            terminal = False
            try:
                retired = await bridge.command(VIEW, session, epoch, scope, area, pawn, source, class_path,
                                               *arguments, timeout=.25, update_status=False, skip_if_busy=True)
            except PickupRefused as error:
                terminal = str(error) in _QUEST_TERMINAL_REFUSALS
                retired = {}
            except (OSError, RuntimeError, ValueError):
                retired = {}
            if _host_visit(host) != visit or host.transitioning or native_loot._scope(host, "host") != pawn:
                return
            if terminal or retired.get("status") == "retired":
                self._retirements.pop(source, None)
            else:
                self._retirements.move_to_end(source)
        if host.last_game.get(RESPAWN_REVISION) == self._stock_revision:
            return
        ledger = host.party.get(native_loose_pickup.STATE, _EMPTY_LEDGER)
        try:
            observed = await bridge.command(RESPAWNS, scope, area, pawn, str(self._stock_revision),
                                            timeout=1, update_status=False, skip_if_busy=True)
        except (OSError, RuntimeError, ValueError):
            return
        if _host_visit(host) != visit or self._stock_visit != visit or host.transitioning:
            return
        if observed["rows"] is not None and host.party.get(native_loose_pickup.STATE, _EMPTY_LEDGER) is ledger:
            self._stock_respawns = observed["rows"]
            # A timed activation can predate the co-op claim ledger.
            self._stock_hidden_streams.update(
                (source, class_path) for source, (class_path, available) in self._stock_respawns.items()
                if not available and "|" in source
            )
            self._stock_revision = observed["revision"]
            self._publication = None

    def frame(self, host):
        visit = _host_visit(host)
        if not visit or host.transitioning:
            return None
        session, epoch, area, _ = visit
        ledger = host.party.get(native_loose_pickup.STATE, _EMPTY_LEDGER)
        if self._publication and self._publication[0] == visit and self._publication[1] is ledger:
            return self._publication[2]
        stock = self._stock_respawns if self._stock_visit == visit else {}
        items = {source: class_path for source, (class_path, available) in stock.items() if not available}
        replenished = {source: class_path for source, (class_path, available) in stock.items()
                       if available and self._stock_hidden_streams.get(source) == class_path}
        for source, row in ledger.items():
            class_path = row["class_path"]
            if row["map"] != area or source_map(source, class_path) != area:
                continue
            if row.get("resident") and "|" in source and row["mode"] == 1:
                if self._stock_available(visit, source, class_path):
                    replenished[source] = class_path
                else:
                    items[source] = class_path
            elif (row["mode"] in (0, 1) and row["epoch"] == epoch or row["mode"] == 2 and row.get("resident")):
                items[source] = class_path
                replenished.pop(source, None)
        frame = {"session": session, "epoch": epoch, "map": area, "items": items}
        if replenished:
            frame["replenished"] = replenished
        self._publication = visit, ledger, frame
        return frame

    def quest_frame(self, host):
        visit = _host_visit(host)
        if not visit or host.transitioning or host.native_checkpoint_unsafe:
            return None
        _, epoch, area, _ = visit
        now = time.monotonic()
        if now - host.last_seen >= _QUEST_MAX_AGE:
            return None
        sources = host.last_game.get(native_loose_pickup.QUEST_SOURCES)
        if sources is not None:
            if not isinstance(sources, dict) or len(sources) > native_loose_pickup.RESIDENT_QUEST_LIMIT:
                return None
            self._quest_census = visit, host.last_seen, sources
        else:
            # A missing observation can mean the level actor index is still
            # rebuilding. A complete empty census takes effect immediately.
            census = self._quest_census
            if census is None or census[0] != visit or now - census[1] >= _QUEST_MAX_AGE:
                return None
            sources = census[2]
        ledger = host.party.get(native_loose_pickup.STATE, _EMPTY_LEDGER)
        return {"map": area, "epoch": epoch, "items": {
            source: row for source, row in sources.items()
            if ledger.get(source, {}).get("mode") != 2
        }}

    async def claim(self, host, bridge, owner, value, operation):
        async with self._lock:
            epoch, source, class_path = parse_target(value)
            visit = _host_visit(host)
            self._observe_claim_visit(visit)
            player = host.party["players"].get(owner)
            if (not visit or epoch != visit[1] or source_map(source, class_path) != visit[2] or not _token(operation)
                    or not bridge.local_bridge or host.transitioning or host.native_checkpoint_unsafe or not player):
                raise party.RuleError("native_placed_pickup_visit_unavailable")
            pawn = native_loot._scope(host, owner)
            claim = Claim(visit, owner, pawn, operation, source, class_path, host.last_game, wants_auto_equip(value))
            if prior := self._replays.get(claim.key):
                if prior[0] != claim.owner_source:
                    raise party.RuleError("operation_id_conflict")
                return prior[1]
            for prior in host.party["receipts"].get(owner, ()):
                if prior["id"] == operation:
                    if prior["request"] != claim.fingerprint:
                        raise party.RuleError("operation_id_conflict")
                    raise party.RuleError("native_placed_pickup_receipt_expired")

            if player["downed"] or host.party["wipe"] or owner in host.party["pending_spawns"]:
                raise party.RuleError("native_placed_pickup_visit_unavailable")
            if not named_actor(visit[2], pawn, "Player_FP_C"):
                raise party.RuleError("native_placed_pickup_owner_unavailable")
            current = self.pending.get(owner)
            if current and current.claim.key == claim.key:
                if current.claim != claim:
                    raise party.RuleError("operation_id_conflict")
                if time.monotonic() < current.retry_at:
                    raise party.RuleError(PENDING)
                return await self._dispatch(host, bridge, current, retry=True)
            if self.blocked(owner, source):
                raise party.RuleError(PENDING)
            previous = host.party.get(native_loose_pickup.STATE, {}).get(source)
            if previous:
                timed = previous["mode"] == 1
                if (previous["mode"] == 2 or previous["epoch"] == epoch and not (timed and "|" in source)
                        or timed and not self._stock_available(visit, source, class_path)):
                    raise party.RuleError("native_placed_pickup_already_claimed")
            self._dispatch_index += 1
            entry = PendingClaim(claim, self._dispatch_index)
            self.pending[owner] = entry
            return await self._dispatch(host, bridge, entry, retry=False)

    async def reconcile(self, host, bridge):
        async with self._lock:
            self._observe_claim_visit(_host_visit(host))
            if host.transitioning or host.native_checkpoint_unsafe:
                return
            now = time.monotonic()
            entry = next((entry for entry in self.pending.values() if now >= entry.retry_at), None)
            if entry is None:
                return
            try:
                await self._dispatch(host, bridge, entry, retry=True)
            except party.RuleError:
                # Either the refusal settled the pending claim or the same command can be retried.
                return

    async def _dispatch(self, host, bridge, entry, *, retry):
        claim = entry.claim
        _, epoch, area, scope = claim.visit
        self.pending.move_to_end(claim.owner)
        earlier_unverified = entry.unverified
        if retry and not earlier_unverified:
            self._dispatch_index += 1
            entry.dispatch_index = self._dispatch_index
        entry.unverified = True
        try:
            route = ("auto",) if claim.auto_equip else ()
            receipt = await bridge.command(ACTION, scope, area, claim.owner, claim.pawn,
                                           claim.operation, claim.source, claim.class_path, *route,
                                           timeout=2, update_status=False)
            row = self._read_receipt(receipt, claim.class_path)
            mushroom = claim.source.startswith(native_mushrooms.SOURCE_PREFIX)
            dynamic = mushroom or claim.source.startswith("critter:")
            if dynamic and row["mode"] != 0:
                raise PickupReplyError("Invalid native runtime pickup persistence mode")
            if not dynamic and "|" in claim.source and row["mode"] not in (1, 2):
                raise PickupReplyError("Invalid native streamed pickup persistence mode")
            quest = row.get("quest")
            if claim.source in native_dead_drop.BY_OCCURRENCE and (row["mode"], row["status"]) != (2, "claimed"):
                raise PickupReplyError("Invalid native single-claim quest placement receipt")
            if "quest" in row and (row["mode"] != 2 or row["status"] not in ("claimed", "merged")
                                   or not _quest_source(area, claim.source, claim.class_path, quest)):
                raise PickupReplyError("Invalid native authored quest placement receipt")
            observed = claim.game.get(native_loose_pickup.QUEST_SOURCES, {}).get(claim.source)
            if observed and (quest, claim.class_path) != (observed["quest"], observed["class_path"]):
                raise PickupReplyError("Native authored quest placement changed identity")
        except PickupRefused as error:
            reason = str(error)
            if reason == _QUEST_ROOM_HIDDEN:
                # The game refused this attempt before any inventory mutation.
                # An earlier unreadable result still needs its exact receipt.
                entry.unverified = earlier_unverified
            elif not reason.startswith("mutation_unverified_"):
                del self.pending[claim.owner]
                raise
            self._deferred(host, entry, error)
            raise party.RuleError(PENDING) from error
        except LocalCommandNotSubmitted as error:
            entry.unverified = earlier_unverified
            if not retry:
                del self.pending[claim.owner]
                raise party.RuleError(BRIDGE_BUSY) from error
            raise party.RuleError(PENDING) from error
        except (OSError, RuntimeError, ValueError) as error:
            self._deferred(host, entry, error)
            raise party.RuleError(PENDING) from error
        finally:
            entry.retry_at = time.monotonic() + .25
        if (visit := _host_visit(host)) != claim.visit:
            self._observe_claim_visit(visit)
            raise party.RuleError("native_placed_pickup_visit_unavailable")

        owner = claim.owner
        record = {"actor": claim.source, "class_path": claim.class_path, "map": area, "epoch": epoch,
                  "owner": owner, "mode": row["mode"], "resident": True}
        if quest is not None:
            record["quest"] = quest
        credit = row.get("cash")
        if credit is None:
            record["guid"] = row["guid"]
        else:
            record["wallet_credit"] = credit
        proof = record.copy()
        if row["status"] == "merged":
            # The game reply uses the existing stack's GUID. Legacy ledger merge
            # fields require distinct source and destination GUIDs.
            proof.update(inventory_guid=row["guid"], stack_merge=row["merge"])
        result = {native_loose_pickup.PROOF: proof}
        candidate = None
        if not dynamic:
            candidate = native_loot.copy_pending_loot(host.party, native_loose_pickup.STATE, character=owner,
                                                       cash=credit is not None)
            candidate.setdefault(native_loose_pickup.STATE, {})[claim.source] = record
            receipts = candidate["receipts"][owner]
            receipts.append({"id": claim.operation, "request": claim.fingerprint, "result": result})
            del receipts[:-party.RECENT_ACTIONS]
        if credit is None:
            result = native_inventory_grant.with_pickup_row(
                host, {native_inventory_grant.PICKUP: {"guid": row["guid"], "text": row["text"]}},
                result, owner, area, row["guid"], resident_pawn=claim.pawn)
        else:
            sequence, balance = row["sequence"], credit["after"]
            if host.last_game.get("sequence", 0) <= sequence:
                host.last_game = bridge.remember_local_wallet(host.last_game, {
                    "map": area, "native_wallet": balance, "sequence": sequence,
                })
            elif type(current := host.last_game.get("native_wallet")) is int:
                balance = current
            candidate["economy"].update(wallet=balance, native_wallet_active=True)
        if owner == "host" or mushroom or row["mode"] != 0:
            host.pending_host_save = True
        if owner != "host" and credit is None:
            native_loot.queue_guest_pickup_save(host, owner, claim.pawn, claim.game)
        if candidate is not None:
            host.party = candidate
        if row["mode"] == 1 and "|" in claim.source:
            self._stock_respawns.pop(claim.source, None)
            self._next_stock_probe = 0.0
        self._replays[claim.key] = claim.owner_source, result
        if len(self._replays) > _MAX_REPLAYS:
            self._replays.popitem(last=False)
        del self.pending[claim.owner]
        native_pickup_audio.committed(host, claim.pawn, claim.operation, claim.class_path, credit=credit)
        with contextlib.suppress(OSError, RuntimeError):
            event = "native_resident_mushroom_claimed" if mushroom else "native_resident_placed_pickup_claimed"
            host.control.event(event, operation_id=claim.operation, status=row["status"], **record)
        return result

    @staticmethod
    def _read_receipt(row, class_path):
        if isinstance(row, dict) and class_path in native_loot.CASH_RANGES:
            sequence = row.get("sequence")
            if (row.get("status") != "cash_credited" or row.get("mode") != 2 or "guid" in row
                    or type(sequence) is not int or not 0 < sequence < 2**53):
                raise PickupReplyError("Invalid native placed cash receipt")
            verified_cash(class_path, row.get("cash"))
            return row
        if (not isinstance(row, dict) or row.get("status") not in ("claimed", "merged")
                or not valid_guid(row.get("guid")) or type(row.get("mode")) is not int or row["mode"] not in (0, 1, 2)):
            raise PickupReplyError("Invalid native placed pickup receipt")
        _item(row["guid"], class_path, row.get("text"))
        merged = row.get("merge")
        if row["status"] == "merged":
            if (not isinstance(merged, dict) or merged.keys() != {"amount", "before", "after"}
                    or any(type(value) is not int for value in merged.values())):
                raise PickupReplyError("Missing native placed pickup merge")
            _merge(("merge", *(str(merged.get(key)) for key in ("amount", "before", "after"))))
        elif merged is not None:
            raise PickupReplyError("Unexpected native placed pickup merge")
        return row

    def _deferred(self, host, entry, error):
        reason = str(error)[:160]
        if reason != entry.last_deferred:
            entry.last_deferred = reason
            claim = entry.claim
            with contextlib.suppress(OSError, RuntimeError):
                host.control.event("native_resident_placed_pickup_deferred", operation_id=claim.operation,
                                   source=claim.source, reason=reason)


class GuestView:
    """Retire confirmed sources and apply just the winner's verified inventory row."""

    def __init__(self):
        self.scope = None
        self.confirmed = {}
        self.hidden = {}
        self.pending = OrderedDict()
        self.retry_at = {}
        self._frame = None
        self._replenished = {}
        self._quest_view = None
        self._quest_census = None, None
        self._quest_placements = {}
        self._quest_attempts = {}
        self._quest_rejected = {}
        self._quest_projecting = False

    def _observe(self, client, scope):
        binding = projection_binding(client, scope)
        if binding is None or not _token(binding[1]):
            return False
        if self.scope != binding:
            # Host outcomes survive a stock reconnect to the same campaign visit.
            # Local visibility and placement leases belong to the old game connection.
            if self.scope is None or self.scope[0][:3] != scope[:3] or self.scope[1] != binding[1]:
                self.confirmed.clear()
                self._replenished.clear()
            self.scope = binding
            self.hidden.clear()
            self.pending.clear()
            self.pending.update(self.confirmed)
            self.pending.update(self._replenished)
            self.retry_at.clear()
            self._frame = None
            self._quest_view = None
            self._quest_census = None, None
            self._quest_placements.clear()
            self._quest_attempts.clear()
            self._quest_rejected.clear()
        return True

    @staticmethod
    def _published_rows(scope, frame, key="items"):
        if (not isinstance(frame, dict) or (frame.get("session"), frame.get("epoch"), frame.get("map")) != scope[:3]
                or not isinstance(rows := frame.get(key), dict) or len(rows) > 4096):
            return {}
        return rows

    async def _command(self, client, scope, source, class_path, verb, *args, **bridge_options):
        if source_map(source, class_path) != scope[2] or not self._observe(client, scope):
            raise party.RuleError("native_placed_pickup_guest_scope_unavailable")
        binding = self.scope
        session, epoch, area, pawn = scope
        save = binding[1]
        options = {"timeout": 1.5, "update_status": False, **bridge_options}
        reply = await client.bridge.command(VIEW, session, epoch, save, area, pawn, source, class_path, verb,
                                            *args, **options)
        status = reply.get("status") if isinstance(reply, dict) else None
        if status not in _VIEW_RESULTS[verb]:
            raise PickupReplyError("Invalid native placed pickup guest outcome")
        if not self._observe(client, scope) or self.scope != binding:
            raise party.RuleError("native_placed_pickup_guest_scope_unavailable")
        return reply.get("lease") if verb == "place-quest" else status

    def observe_publication(self, client, scope, frame):
        if (not self._observe(client, scope) or not isinstance(frame, dict)
                or (frame.get("session"), frame.get("epoch"), frame.get("map")) != scope[:3]):
            return False
        if self._frame is frame:
            return True
        self._frame = frame
        retired = {source: item for source, item in self._published_rows(scope, frame).items()
                   if source_map(source, item) == scope[2]}
        for source, class_path in self._published_rows(scope, frame, "replenished").items():
            if source in retired or source_map(source, class_path) != scope[2] or "|" not in source:
                continue
            if self._replenished.get(source) != class_path or self.confirmed.get(source) == class_path:
                self.pending[source] = class_path
            # An omitted row supplies no new stock outcome. Keep the confirmed
            # restore until a later retirement explicitly supersedes it.
            self._replenished[source] = class_path
        for source, class_path in retired.items():
            if self._replenished.pop(source, None) is not None:
                # A restore can succeed in the game before its reply is lost.
                self.hidden.pop(source, None)
                self.retry_at.pop(source, None)
            self.confirmed[source] = class_path
            if self.hidden.get(source) != class_path:
                self.pending[source] = class_path
        return True

    async def project(self, client, frame):
        scope = client.stock_interaction_scope()
        if not self.observe_publication(client, scope, frame):
            return
        binding = self.scope
        now = time.monotonic()
        ready = ((source, item) for source, item in self.pending.items() if now >= self.retry_at.get(source, 0))
        for source, class_path in tuple(islice(ready, _VIEW_BATCH)):
            if not self._observe(client, scope) or self.scope != binding:
                break
            if self.pending.get(source) != class_path:
                continue
            try:
                if self._replenished.get(source) == class_path:
                    await self._command(client, scope, source, class_path, "replenish", skip_if_busy=True)
                    if self._replenished.get(source) != class_path:
                        continue
                    self.confirmed.pop(source, None)
                    self.hidden.pop(source, None)
                    self.pending.pop(source, None)
                    self.retry_at.pop(source, None)
                else:
                    await self.retire(client, scope, source, class_path, skip_if_busy=True)
            except LocalCommandDeferred:
                break
            except (OSError, RuntimeError, ValueError):
                if self._observe(client, scope) and self.scope == binding and source in self.pending:
                    self.retry_at[source] = time.monotonic() + _VIEW_RETRY_SECONDS
                    self.pending.move_to_end(source)

    async def project_quest(self, client, frame, scope):
        if not self._observe(client, scope) or not isinstance(frame, dict):
            return
        drop = native_dead_drop.BY_MAP.get(scope[2])
        transform = frame.get("transform")
        now = time.monotonic()
        if (not drop or drop.occurrence in self.confirmed or now - client.gameplay_seen >= native_dead_drop.FRAME_MAX_AGE
                or not valid_item_transform(transform) or type(frame.get("step")) is not int
                or frame != drop.frame(scope[1], transform)):
            return
        prior = self._quest_view
        if prior and now - prior[0] < native_dead_drop.REFRESH_SECONDS and same_pose(prior[1], transform):
            return
        binding = self.scope
        axes = (*transform["position"], *transform["rotation"], *transform["scale"])
        try:
            await self._command(client, scope, drop.occurrence, drop.class_path, "place",
                                ",".join(f"{axis:.6f}" for axis in axes), skip_if_busy=True)
        except LocalCommandDeferred:
            return
        except (OSError, RuntimeError, ValueError):
            # A missing stock copy can still initialize while the visit is loading.
            pass
        if self._observe(client, scope) and self.scope == binding and drop.occurrence not in self.confirmed:
            self._quest_view = now, transform

    @staticmethod
    def _authored_quest_items(frame, scope):
        if (not isinstance(frame, dict) or (frame.get("epoch"), frame.get("map")) != scope[1:3]
                or not isinstance(items := frame.get("items"), dict) or len(items) > native_loose_pickup.RESIDENT_QUEST_LIMIT):
            return None
        for source, row in items.items():
            if (not isinstance(row, dict) or not _quest_source(scope[2], source, row.get("class_path"), row.get("quest"))
                    or not valid_item_transform(row.get("transform"))):
                return None
        return items

    def _read_quest_items(self, frame, scope, *, borrowed):
        prior, items = self._quest_census
        if borrowed and frame is prior:
            return items
        items = self._authored_quest_items(frame, scope)
        if borrowed:
            self._quest_census = frame, items
        return items

    async def project_authored_quests(self, client, frame, scope, *, read_frame=None):
        borrowed = read_frame is not None
        if (self._quest_projecting or not self._observe(client, scope)
                or time.monotonic() - client.gameplay_seen >= _QUEST_MAX_AGE
                or (items := self._read_quest_items(frame, scope, borrowed=borrowed)) is None):
            return
        self._quest_projecting = True
        try:
            await self._project_authored_quests(client, scope, frame, items, read_frame)
        finally:
            self._quest_projecting = False

    async def _project_authored_quests(self, client, scope, frame, items, read_frame):
        binding = self.scope
        now = time.monotonic()
        current = items.keys() - self.confirmed.keys()
        tracked = current | self._quest_placements.keys()
        for source in self._quest_attempts.keys() - tracked:
            del self._quest_attempts[source]
        for source in self._quest_rejected.keys() - current:
            del self._quest_rejected[source]
        due = []
        renewals = {}
        for source in tracked:
            attempt = self._quest_attempts.get(source, -float("inf"))
            if now - attempt < _QUEST_RETRY_SECONDS:
                continue
            previous, refreshed, lease = self._quest_placements.get(source, (None, -float("inf"), None))
            row = items[source] if source in current else None
            rejected = self._quest_rejected.get(source)
            if rejected and row == rejected[0] and now < rejected[1]:
                continue
            same = _same_quest_placement(row, previous)
            if same and now - refreshed >= _QUEST_RENEWAL and lease is not None:
                renewals[lease] = source, previous
            elif not same or now - refreshed >= _QUEST_RENEWAL:
                due.append((attempt, source, row, previous))

        latest_frame, latest_items = frame, items

        def current_items():
            nonlocal latest_frame, latest_items
            if (not self._observe(client, scope) or self.scope != binding
                    or time.monotonic() - client.gameplay_seen >= _QUEST_MAX_AGE):
                return None
            # A newer authenticated frame can arrive while a native command is pending.
            authenticated = read_frame() if read_frame is not None else client.gameplay.get(native_loose_pickup.QUEST_FRAME)
            if authenticated is not latest_frame:
                latest_frame = authenticated
                latest_items = self._read_quest_items(latest_frame, scope, borrowed=read_frame is not None)
            return latest_items

        if renewals:
            try:
                await self._renew_authored_quests(client, scope, binding, renewals, current_items)
            except LocalCommandDeferred:
                return
        for _, source, row, previous in sorted(due)[:_QUEST_BATCH]:
            desired_items = current_items()
            if desired_items is None:
                break
            desired = None if source in self.confirmed else desired_items.get(source)
            if row != desired:
                continue
            selected = row if row is not None else previous
            arguments = [selected["quest"]]
            if row is not None:
                pose = row["transform"]
                arguments.append(",".join(f"{axis:.6f}" for axis in (*pose["position"], *pose["rotation"], *pose["scale"])))
            attempted_at = time.monotonic()
            failure = None
            try:
                lease = await self._command(client, scope, source, selected["class_path"],
                                            "place-quest" if row is not None else "clear-quest", *arguments,
                                            timeout=_QUEST_COMMAND_TIMEOUT, skip_if_busy=True)
            except LocalCommandDeferred:
                break
            except (OSError, RuntimeError, ValueError) as error:
                failure = error
            if not self._observe(client, scope) or self.scope != binding:
                break
            self._quest_attempts[source] = attempted_at
            if isinstance(failure, PickupRefused):
                reason = str(failure)
                recheck = reason in _QUEST_RECHECK_REFUSALS
                if recheck or reason in _QUEST_TERMINAL_REFUSALS:
                    if row is None:
                        self._quest_placements.pop(source, None)
                    else:
                        # The exact actor can finish initializing or be replaced while
                        # the host's placement remains unchanged.
                        until = time.monotonic() + _QUEST_QUALIFICATION_RETRY if recheck else float("inf")
                        self._quest_rejected[source] = row, until
            if failure is not None:
                continue
            self._quest_rejected.pop(source, None)
            if row is None:
                self._quest_placements.pop(source, None)
                self._quest_attempts.pop(source, None)
            elif source not in self.confirmed:
                self._quest_placements[source] = row, time.monotonic(), lease

    async def _renew_authored_quests(self, client, scope, binding, renewals, current_items):
        session, epoch, area, pawn = scope
        save = binding[1]
        for candidates in batched(sorted(renewals), _QUEST_RENEW_BATCH):
            items = current_items()
            if items is None:
                return
            batch = []
            for lease in candidates:
                source, previous = renewals[lease]
                if source not in self.confirmed and _same_quest_placement(items.get(source), previous):
                    batch.append(lease)
            if not batch:
                continue
            try:
                reply = await client.bridge.command(VIEW, session, epoch, save, area, pawn, "-", "-", QUEST_RENEW,
                                                    ",".join(map(str, batch)), timeout=_QUEST_COMMAND_TIMEOUT,
                                                    update_status=False, skip_if_busy=True)
            except LocalCommandDeferred:
                raise
            except (OSError, RuntimeError, ValueError):
                return
            if not self._observe(client, scope) or self.scope != binding:
                return
            renewed = set(reply["leases"])
            now = time.monotonic()
            for lease in batch:
                source, row = renewals[lease]
                self._quest_placements[source] = ((row, now, lease) if lease in renewed
                                                  else (row, -float("inf"), None))

    async def retire(self, client, scope, source, class_path, **bridge_options):
        if not self._observe(client, scope) or source_map(source, class_path) != scope[2]:
            return False
        if self._replenished.get(source) == class_path:
            return False
        self.confirmed[source] = class_path
        self.pending[source] = class_path
        if self.hidden.get(source) != class_path:
            await self._command(client, scope, source, class_path, "retire", **bridge_options)
            if self._replenished.get(source) == class_path:
                return False
            self.hidden[source] = class_path
        self.pending.pop(source, None)
        self.retry_at.pop(source, None)
        return True

    async def present_claim(self, client, scope, claim, *, inventory, auto_equip=False):
        source, class_path = claim.get("actor"), claim.get("class_path")
        if (not self._observe(client, scope) or len(inventory) != 4
                or source_map(source, class_path) != scope[2] or inventory[1] != class_path
                or (claim.get("map"), claim.get("epoch"), claim.get("owner")) !=
                   (scope[2], scope[1], client.invite.get("character_id"))):
            return None
        guid, _, text, prior = inventory
        if self._replenished.get(source) == class_path:
            verb = "apply-inventory-auto" if auto_equip else "apply-inventory"
            status = await self._command(client, scope, source, class_path, verb, guid, text, prior)
            return {"pickup_inventory_result": status}
        self.confirmed[source] = class_path
        verb = "apply-auto" if auto_equip else "apply"
        status = await self._command(client, scope, source, class_path, verb, guid, text, prior)
        if self._replenished.get(source) == class_path:
            return {"pickup_inventory_result": status}
        self.hidden[source] = class_path
        self.pending.pop(source, None)
        self.retry_at.pop(source, None)
        return {"pickup_inventory_result": status}

    async def restore(self, client, scope, source, class_path):
        if (not self._observe(client, scope) or source_map(source, class_path) != scope[2] or source in self.confirmed):
            return False
        await self._command(client, scope, source, class_path, "restore")
        return True

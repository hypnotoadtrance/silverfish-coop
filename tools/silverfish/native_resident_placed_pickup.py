"""Share one exact placed stock pickup over the ordinary native session."""

import asyncio
from collections import OrderedDict
import contextlib
from dataclasses import dataclass, field
from itertools import islice
import re
import time

from . import native_dead_drop, native_inventory_grant, native_loose_pickup, native_loot, native_mushrooms, native_pickup_audio, party
from .authored_loot import same_pose, valid_item_transform
from .content_paths import actor_source_map, item_class_name, named_actor
from .local_bridge import LocalCommandNotSubmitted
from .native_gold import valid_guid
from .native_map_preflight import valid_campaign_package


ACTION = "native-resident-placed-pickup"
VIEW = "native-resident-placed-pickup-view"
RESPAWNS = "native-resident-placed-respawns"
FRAME = "native_resident_placed_pickups"
HOST_INPUT = b"native-resident-placed-pickup-host\t"
GUEST_INPUT = b"native-resident-placed-pickup-guest\t"
PENDING = "native_placed_pickup_reply_pending"
REPLY = ACTION + "-reply"
RESPAWN_REPLY = RESPAWNS + "-reply"
_VIEW_RESULTS = {"apply": {"added", "present", "merged"}, "retire": {"retired"}, "restore": {"restored"},
                 "place": {"placed"}, "retire-streamed-host": {"retired"}}
_VIEW_LENGTHS = {"apply": 13, "retire": 10, "restore": 10, "place": 11, "retire-streamed-host": 10}
_REFUSAL = re.compile(r"[a-z][a-z0-9_]{1,127}")
_QUANTITY = re.compile(r"[1-9][0-9]{0,9}")
_COUNTER = re.compile(r"0|[1-9][0-9]{0,15}")
_CRITTER = re.compile(r"critter:([^#]{1,180})#([1-9][0-9]{0,4})")
_CRITTER_ITEMS = frozenset(f"/Game/Classes/Items/Item_{item}.Item_{item}_C"
                           for item in ("LiveFrog", "LiveWeta", "DeadBeetle"))
_MAX_REPLAYS = 4 * party.RECENT_ACTIONS
_VIEW_BATCH = 8
_VIEW_RETRY_SECONDS = .5
_MAX_RESPAWNS = 2048
_EMPTY_LEDGER = {}


class PickupReplyError(RuntimeError):
    """The engine has not identified the result of this command."""


class PickupRefused(party.RuleError):
    """A typed refusal from the current game-thread command."""


def _token(value):
    return isinstance(value, str) and value != "0" * 32 and party.REQUEST_ID.fullmatch(value) is not None


def source_map(source, class_path):
    # A critter marker identifies a live native actor for the current visit.
    if not isinstance(source, str) or not item_class_name(class_path):
        return None
    if source in native_dead_drop.BY_OCCURRENCE or class_path in native_dead_drop.ITEM_CLASSES:
        drop = native_dead_drop.BY_OCCURRENCE.get(source)
        return drop.map if drop and class_path == drop.class_path else None
    if source.startswith("critter:"):
        match = _CRITTER.fullmatch(source)
        return (match[1] if match and valid_campaign_package(match[1]) and int(match[2]) <= 65535
                and class_path in _CRITTER_ITEMS else None)
    if source.startswith(native_mushrooms.SOURCE_PREFIX):
        return None if class_path in native_loot.CASH_RANGES else native_mushrooms.placed_source_map(source)
    if "|" in source and class_path in native_loot.CASH_RANGES:
        return None
    return actor_source_map(source)


def parse_target(value):
    """Decode epoch@actor-occurrence@class; map comes from the exact occurrence."""
    if not isinstance(value, str) or len(value) > 858:
        raise party.RuleError("native_placed_pickup_invalid_target")
    fields = value.split("@", 2)
    if len(fields) != 3 or not _token(fields[0]) or not source_map(*fields[1:]):
        raise party.RuleError("native_placed_pickup_invalid_target")
    return tuple(fields)


def target(epoch, source, class_path):
    value = f"{epoch}@{source}@{class_path}"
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
    if action == ACTION and len(request) == 9:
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
    if action == VIEW and len(rows) == 1:
        return {"status": status}
    if action != ACTION or len(rows) != (3 if status == "merged" else 2):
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
    if status == "merged":
        result["merge"] = _merge(rows[2])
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

    @property
    def key(self):
        return self.visit, self.owner, self.operation

    @property
    def owner_source(self):
        return self.pawn, self.source, self.class_path

    @property
    def fingerprint(self):
        return [ACTION, target(self.visit[1], self.source, self.class_path), None]


class HostClaims:
    """Keep the placed source and its typed receipt together until the native outcome is known."""

    def __init__(self):
        self.pending = None
        self._replays = OrderedDict()
        self._lock = asyncio.Lock()
        self._retry_at = 0.0
        self._last_deferred = None
        self._publication = None
        self._stock_visit = None
        self._stock_revision = 0
        self._stock_respawns = {}
        self._streamed_scope = None
        self._streamed_claims = OrderedDict()
        self._next_stock_probe = 0.0

    def _stock_available(self, visit, source, class_path):
        return self._stock_visit == visit and self._stock_respawns.get(source) == (class_path, True)

    async def refresh_respawns(self, host, bridge):
        visit = _host_visit(host)
        if not visit or host.transitioning or host.native_checkpoint_unsafe or not bridge.local_bridge:
            return
        if self._stock_visit != visit:
            self._stock_visit, self._stock_revision, self._stock_respawns = visit, 0, {}
            self._next_stock_probe = 0.0
            self._publication = None
        now = time.monotonic()
        if now < self._next_stock_probe:
            return
        session, epoch, area, scope = visit
        pawn = native_loot._scope(host, "host")
        if not named_actor(area, pawn, "Player_FP_C"):
            return
        if self._streamed_scope != (visit, pawn):
            self._streamed_scope = visit, pawn
            self._streamed_claims = OrderedDict(
                (source, row["class_path"])
                for source, row in host.party.get(native_loose_pickup.STATE, _EMPTY_LEDGER).items()
                if "|" in source and row.get("resident") and row["mode"] == 2 and row["map"] == area
                and source_map(source, row["class_path"]) == area
            )
        self._next_stock_probe = now + 1
        if self._streamed_claims:
            source, class_path = next(iter(self._streamed_claims.items()))
            try:
                retired = await bridge.command(VIEW, session, epoch, scope, area, pawn, source, class_path,
                                               "retire-streamed-host", timeout=.25, update_status=False,
                                               skip_if_busy=True)
            except (OSError, RuntimeError, ValueError):
                retired = {}
            if _host_visit(host) != visit or host.transitioning or native_loot._scope(host, "host") != pawn:
                return
            if retired.get("status") == "retired":
                self._streamed_claims.pop(source, None)
            else:
                self._streamed_claims.move_to_end(source)
        try:
            observed = await bridge.command(RESPAWNS, scope, area, pawn, str(self._stock_revision),
                                            timeout=1, update_status=False, skip_if_busy=True)
        except (OSError, RuntimeError, ValueError):
            return
        if _host_visit(host) != visit or self._stock_visit != visit or host.transitioning:
            return
        if observed["rows"] is not None:
            self._stock_respawns = observed["rows"]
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
        items = ({source: class_path for source, (class_path, available) in self._stock_respawns.items() if not available}
                 if self._stock_visit == visit else {})
        for source, row in ledger.items():
            if row["map"] != area or source_map(source, row["class_path"]) != area:
                continue
            if (row["mode"] in (0, 1) and row["epoch"] == epoch or row["mode"] == 2 and row.get("resident")):
                items[source] = row["class_path"]
        frame = {"session": session, "epoch": epoch, "map": area, "items": items}
        self._publication = visit, ledger, frame
        return frame

    async def claim(self, host, bridge, owner, value, operation):
        async with self._lock:
            epoch, source, class_path = parse_target(value)
            visit = _host_visit(host)
            player = host.party["players"].get(owner)
            if (not visit or epoch != visit[1] or source_map(source, class_path) != visit[2] or not _token(operation)
                    or not bridge.local_bridge or host.transitioning or host.native_checkpoint_unsafe or not player):
                raise party.RuleError("native_placed_pickup_visit_unavailable")
            pawn = native_loot._scope(host, owner)
            claim = Claim(visit, owner, pawn, operation, source, class_path, host.last_game)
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
            if self.pending and self.pending.visit != visit:
                self.pending = None
            if self.pending and self.pending != claim:
                if self.pending.key == claim.key:
                    raise party.RuleError("operation_id_conflict")
                raise party.RuleError(PENDING)
            previous = host.party.get(native_loose_pickup.STATE, {}).get(source)
            if previous and (previous["epoch"] == epoch or previous["mode"] == 2
                             or previous["mode"] == 1 and not self._stock_available(visit, source, class_path)):
                raise party.RuleError("native_placed_pickup_already_claimed")
            return await self._dispatch(host, bridge, claim)

    async def reconcile(self, host, bridge):
        async with self._lock:
            claim = self.pending
            if not claim:
                return
            if _host_visit(host) != claim.visit:
                self.pending = None
                return
            if host.transitioning or host.native_checkpoint_unsafe or time.monotonic() < self._retry_at:
                return
            try:
                await self._dispatch(host, bridge, claim)
            except party.RuleError:
                # Either the refusal settled the pending claim or the same command can be retried.
                return

    async def _dispatch(self, host, bridge, claim):
        _, epoch, area, scope = claim.visit
        uncertain = self.pending is not None
        if not uncertain:
            self._last_deferred = None
        self.pending = claim
        self._retry_at = time.monotonic() + .25
        try:
            receipt = await bridge.command(ACTION, scope, area, claim.owner, claim.pawn,
                                           claim.operation, claim.source, claim.class_path,
                                           timeout=2, update_status=False)
            row = self._read_receipt(receipt, claim.class_path)
            mushroom = claim.source.startswith(native_mushrooms.SOURCE_PREFIX)
            dynamic = mushroom or claim.source.startswith("critter:")
            if dynamic and row["mode"] != 0:
                raise PickupReplyError("Invalid native runtime pickup persistence mode")
            if "|" in claim.source and row["mode"] != 2:
                raise PickupReplyError("Invalid native streamed pickup persistence mode")
            if claim.source in native_dead_drop.BY_OCCURRENCE and (row["mode"], row["status"]) != (2, "claimed"):
                raise PickupReplyError("Invalid native single-claim quest placement receipt")
        except PickupRefused as error:
            if not str(error).startswith("mutation_unverified_"):
                self.pending = None
                raise
            self._deferred(host, claim, error)
            raise party.RuleError(PENDING) from error
        except LocalCommandNotSubmitted as error:
            if not uncertain:
                self.pending = None
                raise party.RuleError("native_placed_pickup_bridge_busy") from error
            raise party.RuleError(PENDING) from error
        except (OSError, RuntimeError, ValueError) as error:
            self._deferred(host, claim, error)
            raise party.RuleError(PENDING) from error
        if _host_visit(host) != claim.visit:
            self.pending = None
            raise party.RuleError("native_placed_pickup_visit_unavailable")

        owner = claim.owner
        record = {"actor": claim.source, "class_path": claim.class_path, "map": area, "epoch": epoch,
                  "owner": owner, "mode": row["mode"], "resident": True}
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
                result, owner, area, row["guid"])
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
            host.queue_guest_save(owner, claim.pawn, game=claim.game)
        if candidate is not None:
            host.party = candidate
        self._replays[claim.key] = claim.owner_source, result
        if len(self._replays) > _MAX_REPLAYS:
            self._replays.popitem(last=False)
        self.pending = None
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

    def _deferred(self, host, claim, error):
        reason = str(error)[:160]
        if reason != self._last_deferred:
            self._last_deferred = reason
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
        self._quest_view = None

    def _observe(self, client, scope):
        if not scope or client.stock_interaction_scope() != scope:
            return False
        save = client.last_game.get("save_scope")
        if not _token(save):
            return False
        binding = (*scope, save)
        if self.scope != binding:
            self.scope = binding
            self.confirmed.clear()
            self.hidden.clear()
            self.pending.clear()
            self.retry_at.clear()
            self._frame = None
            self._quest_view = None
        return True

    @staticmethod
    def _published(scope, frame):
        if (not isinstance(frame, dict) or (frame.get("session"), frame.get("epoch"), frame.get("map")) != scope[:3]
                or not isinstance(rows := frame.get("items"), dict) or len(rows) > 4096):
            return {}
        return {source: item for source, item in rows.items() if source_map(source, item) == scope[2]}

    async def _command(self, client, scope, source, class_path, verb, *args):
        if source_map(source, class_path) != scope[2] or not self._observe(client, scope):
            raise party.RuleError("native_placed_pickup_guest_scope_unavailable")
        session, epoch, area, pawn, save = self.scope
        reply = await client.bridge.command(VIEW, session, epoch, save, area, pawn, source, class_path, verb,
                                            *args, timeout=1.5, update_status=False)
        status = reply.get("status") if isinstance(reply, dict) else None
        if status not in _VIEW_RESULTS[verb]:
            raise PickupReplyError("Invalid native placed pickup guest outcome")
        if not self._observe(client, scope) or self.scope[-1] != save:
            raise party.RuleError("native_placed_pickup_guest_scope_unavailable")
        return status

    async def project(self, client, frame):
        scope = client.stock_interaction_scope()
        if not self._observe(client, scope):
            return
        if self._frame is not frame:
            self._frame = frame
            for source, class_path in self._published(scope, frame).items():
                self.confirmed[source] = class_path
                if self.hidden.get(source) != class_path:
                    self.pending[source] = class_path
        now = time.monotonic()
        ready = ((source, item) for source, item in self.pending.items() if now >= self.retry_at.get(source, 0))
        for source, class_path in tuple(islice(ready, _VIEW_BATCH)):
            if not self._observe(client, scope):
                break
            try:
                await self.retire(client, scope, source, class_path)
            except (OSError, RuntimeError, ValueError):
                if self._observe(client, scope) and source in self.pending:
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
        self._quest_view = now, transform
        axes = (*transform["position"], *transform["rotation"], *transform["scale"])
        try:
            await self._command(client, scope, drop.occurrence, drop.class_path, "place",
                                ",".join(f"{axis:.6f}" for axis in axes))
        except (OSError, RuntimeError, ValueError):
            # A missing stock copy can still initialize while the visit is loading.
            return

    async def retire(self, client, scope, source, class_path):
        if not self._observe(client, scope) or source_map(source, class_path) != scope[2]:
            return False
        self.confirmed[source] = class_path
        self.pending[source] = class_path
        if self.hidden.get(source) != class_path:
            await self._command(client, scope, source, class_path, "retire")
            self.hidden[source] = class_path
        self.pending.pop(source, None)
        self.retry_at.pop(source, None)
        return True

    async def present_claim(self, client, scope, claim, *, inventory):
        source, class_path = claim.get("actor"), claim.get("class_path")
        if (not self._observe(client, scope) or len(inventory) != 4
                or source_map(source, class_path) != scope[2] or inventory[1] != class_path
                or (claim.get("map"), claim.get("epoch"), claim.get("owner")) !=
                   (scope[2], scope[1], client.invite.get("character_id"))):
            return None
        self.confirmed[source] = class_path
        guid, _, text, prior = inventory
        status = await self._command(client, scope, source, class_path, "apply", guid, text, prior)
        self.hidden[source] = class_path
        self.pending.pop(source, None)
        self.retry_at.pop(source, None)
        return {"pickup_inventory_result": status}

    async def restore(self, client, scope, source, class_path):
        if (not self._observe(client, scope) or source_map(source, class_path) != scope[2]
                or source in self.confirmed or source in self._published(scope, client.gameplay.get(FRAME))):
            return False
        await self._command(client, scope, source, class_path, "restore")
        return True

"""Read stock NPC barter and settle its exact inventory transfer through the resident bridge."""

import asyncio
import base64
from collections import OrderedDict
from dataclasses import dataclass
from hashlib import sha256
import json
import re
import time
import zlib

from . import native_finite_shop, native_guest_inventory, native_inventory, native_npc_barter, party
from .content_paths import actor_package, item_class_name
from .local_bridge import LocalCommandNotSubmitted
from .native_gold import valid_guid
from .native_trade_screen import MAX_SEQUENCE, valid_sequence


CATALOG = "native-resident-barter-catalog"
EXCHANGE = "native-resident-barter-exchange"
ACTIONS = (CATALOG, EXCHANGE)
REPLY = "native-resident-barter-reply"
RESULT = "native_resident_barter"
PENDING = "native_resident_barter_verification_required"
STOCK_VERSION = "native_resident_barter_stock_version"
MAX_LOCAL_REPLY = 512 * 1024
MAX_BODY = 512 * 1024
CHUNK_BYTES = native_guest_inventory.CHUNK_BYTES
MAX_COMPRESSED = MAX_BODY + 64 * 1024
_MAX_CATALOGS = 24
_MAX_RECEIPTS = 64
_MAX_OPERATIONS = 1024
_REPLICATED_NPC = re.compile(r"npc:([1-9][0-9]{0,4})")
_REFUSAL = re.compile(r"(?:barter_refused_|native_resident_barter_|mutation_unverified_)[a-z0-9_]{1,90}")
_CHUNK = re.compile(r"chunk:([1-9][0-9]?)")
_VERB = dict(zip(ACTIONS, ("catalog", "exchange"), strict=True))
_RECOVER = "recover"
_NO_RECEIPT = "barter_refused_receipt_unavailable"


class BarterReplyError(RuntimeError):
    """The game reply could not verify the requested scope or stock outcome."""


def _token(value):
    return isinstance(value, str) and party.REQUEST_ID.fullmatch(value) is not None


def response_continuation(target):
    if isinstance(target, str) and len(target) <= 2000:
        parts = target.split("@", 4)
        if len(parts) == 4 and (chunk := _CHUNK.fullmatch(parts[3])):
            return (*parts[:3], int(chunk[1]))
    return None


def valid_owner(owner, area):
    if not isinstance(owner, str) or not owner or len(owner) > 256:
        return False
    if match := _REPLICATED_NPC.fullmatch(owner):
        return int(match[1]) <= 65535
    # The native registry verifies exact world membership for both placed and streamed NPCs.
    return isinstance(area, str) and actor_package(owner) is not None


def _catalog(rows, proof):
    if not rows or len(rows[0]) != 8 or rows[0][0] != "catalog":
        raise ValueError("Missing stock NPC barter catalog")
    _, stock_id, cash, accepts, seed, minimum, count, pref_count = rows[0]
    count = native_npc_barter.integer(count, 0, native_npc_barter.MAX_ITEMS)
    pref_count = native_npc_barter.integer(pref_count, 0, 256)
    if len(rows) != 1 + count + pref_count:
        raise ValueError("Incomplete stock NPC barter catalog")
    stock, preferences = rows[1:1 + count], rows[1 + count:]
    if (any(len(row) != 9 or row[0] != "item" for row in stock)
            or any(len(row) != 3 or row[0] != "pref" for row in preferences)):
        raise ValueError("Invalid stock NPC barter catalog row")
    summary = [REPLY, proof["map"], stock_id, proof["pawn"], cash, accepts, str(count), "-", seed, minimum]
    catalog = native_npc_barter.parse(summary, [row[:-1] for row in stock], [], preferences)
    used = 0
    for offer, row in zip(catalog["stock"], stock, strict=True):
        typed = native_finite_shop.parse_purchased_row([row[0], row[1], row[2], row[-1]])
        used += len(typed["text"].encode("utf-8"))
        if used > 128 * 1024:
            raise ValueError("The typed NPC barter catalog exceeded its stock limit")
        offer["text"] = typed["text"]
    catalog.pop("trader")
    return {**catalog, "stock_id": stock_id}


def _selection(give, receive):
    selected = {"give": native_npc_barter.selection(give), "receive": native_npc_barter.selection(receive)}
    if selected["give"].keys() & selected["receive"].keys():
        raise ValueError("The same item cannot be offered and requested")
    return selected


def _exchange(rows, request):
    if not rows or len(rows[0]) != 6 or rows[0][0] != "exchange":
        raise ValueError("Missing stock NPC barter exchange")
    _, operation, stock_id, before, after, count = rows[0]
    request_operation, request_stock, give, receive, cash = request
    if (operation, stock_id) != (request_operation, request_stock) or not valid_guid(stock_id):
        raise ValueError("The stock barter exchange named another operation or trader")
    integer = native_npc_barter.integer
    count = integer(count, 1, 24)
    before, after = (integer(value, 0, native_npc_barter.MAX_CASH) for value in (before, after))
    if len(rows) != count + 1 or before - after != integer(cash, 0, native_npc_barter.MAX_CASH):
        raise ValueError("The stock barter exchange did not match its wallet or transfer count")
    expected = _selection(give, receive)
    transfers, moved, source_ids, destination_ids = [], {"give": {}, "receive": {}}, set(), set()
    typed_bytes = 0
    for fields in rows[1:]:
        if len(fields) != 9 or fields[0] != "moved":
            raise ValueError("Invalid stock NPC barter transfer")
        _, direction, source, destination, item_class, units, source_units, source_ammo, text = fields
        units = integer(units, 1, 1000000)
        source_units = integer(source_units, units, native_npc_barter.MAX_CASH)
        source_ammo = integer(source_ammo, -(2**31), 2**31 - 1)
        partial = units < source_units
        if (direction not in moved or not valid_guid(source) or not valid_guid(destination)
                or not item_class_name(item_class, 512) or source in source_ids or destination in destination_ids
                or partial != (source != destination) or (partial and source_units != source_ammo)):
            raise ValueError("Invalid stock NPC barter transfer identity")
        guest_guid = destination if direction == "receive" else source
        expects_text = direction == "receive" or partial
        if expects_text != (text != "-"):
            raise ValueError("Missing or unexpected guest barter inventory row")
        guest_row = native_finite_shop.parse_purchased_row([fields[0], guest_guid, item_class, text]) if expects_text else None
        if guest_row:
            typed_bytes += len(guest_row["text"].encode("utf-8"))
        if typed_bytes > 32 * 1024:
            raise ValueError("The typed NPC barter exchange exceeded its transfer limit")
        moved[direction][source] = units
        source_ids.add(source)
        destination_ids.add(destination)
        transfers.append(dict(direction=direction, source_guid=source, guid=destination, class_path=item_class,
                              quantity=units, source_units=source_units, source_ammo=source_ammo, guest_row=guest_row))
    if moved != expected or any(row["guid"] in source_ids and row["guid"] != row["source_guid"] for row in transfers):
        raise ValueError("The stock barter exchange did not settle the exact requested rows")
    return dict(operation_id=operation, stock_id=stock_id, cash_before=before, cash=after, transfers=transfers)


def parse_reply(raw: str, fields: tuple[str, ...]) -> dict:
    action = fields[1] if len(fields) >= 2 else None
    required = 6 if action == CATALOG else 11
    recovering = action == EXCHANGE and len(fields) == required + 1 and fields[-1] == _RECOVER
    if len(fields) == required + 1:
        if not recovering:
            try:
                native_npc_barter.integer(fields[-1], 1, MAX_SEQUENCE)
            except (TypeError, ValueError) as error:
                raise BarterReplyError("Invalid native NPC barter window sequence") from error
        # The native command uses the sequence to arbitrate access. Its reply
        # uses the command ID and the original catalog or exchange fields.
        fields = fields[:-1]
    if (action not in ACTIONS or len(fields) != required
            or not isinstance(raw, str) or len(raw) > MAX_LOCAL_REPLY or not raw.endswith("\n")
            or len(raw.encode("utf-8")) > MAX_LOCAL_REPLY):
        raise BarterReplyError("Invalid native NPC barter reply bounds")
    bridge_id, _, area, pawn, character, owner, *request = fields
    rows = [row.split("\t") for row in raw[:-1].split("\n")]
    header = rows[0]
    if (len(header) != 10 or tuple(header[:8]) != (REPLY, "1", bridge_id, _VERB[action], area, pawn, character, owner)
            or not valid_owner(owner, area) or not native_npc_barter.pawn_in_map(pawn, area)):
        raise BarterReplyError("The native NPC barter reply belonged to another command or visit")
    accepted, reason = header[8:]
    result = dict(verb=_VERB[action], map=area, pawn=pawn, character=character, owner=owner, status=accepted)
    if accepted == "error" and len(rows) == 1 and _REFUSAL.fullmatch(reason):
        return {**result, "reason": reason}
    if accepted != "accepted" or reason != "-":
        raise BarterReplyError("Invalid native NPC barter reply status")
    try:
        if recovering:
            wallet = rows.pop()
            if len(wallet) != 2 or wallet[0] != "wallet":
                raise ValueError("Missing current stock wallet")
            result["cash_current"] = native_npc_barter.integer(
                wallet[1], -native_npc_barter.MAX_CASH - 1, native_npc_barter.MAX_CASH)
        payload = _catalog(rows[1:], result) if action == CATALOG else _exchange(rows[1:], request)
    except ValueError as error:
        raise BarterReplyError("The native NPC barter reply did not verify its stock rows") from error
    return {**result, **payload}


@dataclass(frozen=True)
class _Response:
    stock_version: str | None
    chunks: tuple[str, ...] = ()
    digest: str = ""
    raw_bytes: int = 0
    compressed_bytes: int = 0

    @classmethod
    def build(cls, report, version=None):
        raw = json.dumps(report, separators=(",", ":"), ensure_ascii=False, allow_nan=False).encode("utf-8")
        if len(raw) > MAX_BODY:
            raise BarterReplyError(f"The NPC barter reply exceeded its {MAX_BODY}-byte body limit")
        compressed = zlib.compress(raw, level=1)
        chunks = tuple(base64.b64encode(compressed[start:start + CHUNK_BYTES]).decode("ascii")
                       for start in range(0, len(compressed), CHUNK_BYTES))
        return cls(version, chunks, sha256(raw).hexdigest(), len(raw), len(compressed))

    def frame(self, operation, owner, index=0):
        result = {STOCK_VERSION: self.stock_version} if self.stock_version else {}
        if not self.chunks and index == 0:
            return result
        if not 0 <= index < len(self.chunks):
            raise party.RuleError("native_resident_barter_chunk_unavailable")
        result[RESULT] = dict(schema=1, operation=operation, owner=owner, ordinal=index, count=len(self.chunks),
                              raw_bytes=self.raw_bytes, compressed_bytes=self.compressed_bytes, digest=self.digest,
                              payload=self.chunks[index])
        return result


def _chunk(frame, operation, owner):
    metadata = frame.get(RESULT) if isinstance(frame, dict) else None
    if not isinstance(metadata, dict) or set(metadata) != {"schema", "operation", "owner", "ordinal", "count", "raw_bytes",
                                                            "compressed_bytes", "digest", "payload"}:
        raise BarterReplyError("Invalid NPC barter response chunk")
    ordinal, count, raw, compressed = (metadata[key] for key in ("ordinal", "count", "raw_bytes", "compressed_bytes"))
    if (type(metadata["schema"]) is not int or metadata["schema"] != 1
            or (metadata["operation"], metadata["owner"]) != (operation, owner)
            or any(type(number) is not int for number in (ordinal, count, raw, compressed))
            or not 0 < raw <= MAX_BODY or not 0 < compressed <= MAX_COMPRESSED
            or count != (compressed + CHUNK_BYTES - 1) // CHUNK_BYTES or not 0 <= ordinal < count
            or not isinstance(metadata["digest"], str) or not native_npc_barter.STOCK_DIGEST.fullmatch(metadata["digest"])
            or not isinstance(metadata["payload"], str) or len(metadata["payload"]) > 4 * ((CHUNK_BYTES + 2) // 3)):
        raise BarterReplyError("Invalid scoped NPC barter chunk bounds")
    return metadata


def decode_response(frames, operation, owner) -> dict:
    """Decode and verify an ordered set of response chunks from the same request."""
    if not isinstance(frames, (tuple, list)) or not 1 <= len(frames) <= (MAX_COMPRESSED + CHUNK_BYTES - 1) // CHUNK_BYTES:
        raise BarterReplyError("Invalid NPC barter response size")
    chunks = [_chunk(frame, operation, owner) for frame in frames]
    if not chunks or len(chunks) != chunks[0]["count"]:
        raise BarterReplyError("Incomplete NPC barter response")
    first = chunks[0]
    keys = ("count", "raw_bytes", "compressed_bytes", "digest")
    signature = tuple(first[key] for key in keys)
    compressed = bytearray()
    try:
        for index, chunk in enumerate(chunks):
            if chunk["ordinal"] != index or tuple(chunk[key] for key in keys) != signature:
                raise ValueError("NPC barter response crossed requests")
            payload = base64.b64decode(chunk["payload"], validate=True)
            if len(payload) != min(CHUNK_BYTES, first["compressed_bytes"] - len(compressed)):
                raise ValueError("Invalid NPC barter chunk size")
            compressed.extend(payload)
        decoder = zlib.decompressobj()
        raw = decoder.decompress(compressed, first["raw_bytes"] + 1)
        if (len(raw) != first["raw_bytes"] or not decoder.eof or decoder.unused_data or decoder.unconsumed_tail
                or sha256(raw).hexdigest() != first["digest"]):
            raise ValueError("NPC barter response did not verify")
        result = json.loads(raw)
        if not isinstance(result, dict) or result.get("owner") != owner or result.get("status") != "accepted":
            raise ValueError("Invalid NPC barter proof scope")
        return result
    except (ValueError, zlib.error, RecursionError) as error:
        raise BarterReplyError("Could not verify the bounded native NPC barter response") from error


async def read_response(client, action, target, operation, initial):
    """Fetch the rest of a catalog or settled exchange without rerunning the action."""
    session, visit, owner, *extra = target.split("@")
    if RESULT not in initial:
        version = initial.get(STOCK_VERSION)
        if (action == CATALOG and len(extra) == 1 and isinstance(version, str)
                and native_npc_barter.STOCK_DIGEST.fullmatch(version) and extra[0] == version):
            return initial
        raise BarterReplyError("Missing native NPC barter response")
    count = _chunk(initial, operation, owner)["count"]
    frames = [initial]
    for index in range(1, count):
        frames.append(await client.gameplay_action(action, operation, f"{session}@{visit}@{owner}@chunk:{index}"))
    result = decode_response(frames, operation, owner)
    if (result.get("verb"), result.get("session"), result.get("visit")) != (_VERB[action], session, visit) or (
            action == EXCHANGE and result.get("operation_id") != operation):
        raise BarterReplyError("The native NPC barter proof belonged to another operation")
    return {**initial, RESULT: result}


@dataclass
class _PendingExchange:
    visit: native_guest_inventory.Visit
    save_scope: str | None
    owner: str
    operation: str
    fingerprint: tuple
    arguments: tuple[str, ...]
    next_retry: float = 0.0

    @property
    def key(self):
        return self.visit.character, self.operation

    def current(self, host):
        # A disconnected player can still have a retained receipt. Only
        # publish it into the host save and world that submitted the trade.
        game = host.last_game
        return (host.control.generation, host.zone_epoch, game.get("map"), game.get("state"), game.get("save_scope")) == (
            self.visit.session, self.visit.epoch, self.visit.area, "hosting", self.save_scope)


class HostBarter:
    """Hold settled stock receipts in memory for the active campaign visit."""

    def __init__(self):
        self.lock = asyncio.Lock()
        self.visit = None
        self.catalogs = OrderedDict()
        self.receipts = OrderedDict()
        self.operations = {}
        self.pending: _PendingExchange | None = None

    @staticmethod
    def _current(host, guest_id, character, session, epoch, *, replay=False):
        visit = native_guest_inventory.HostSnapshots.visit(host, guest_id, character, session, epoch)
        player = host.party["players"].get(character)
        if (not host.resident_native_host or visit is None
                or time.monotonic() - host.last_seen > 3 or host.party.get("wipe") or not player
                or (player["downed"] and not replay) or character in host.party["pending_spawns"]):
            raise party.RuleError("native_resident_barter_owner_unavailable")
        return visit

    def read_chunk(self, host, guest_id, character, action, operation, continuation):
        session, epoch, owner, index = continuation
        if not all(_token(value) for value in (operation, session, epoch)):
            raise party.RuleError("native_resident_barter_invalid_request")
        visit = self._current(host, guest_id, character, session, epoch, replay=action == EXCHANGE)
        if not valid_owner(owner, visit.area):
            raise party.RuleError("native_resident_barter_invalid_trader")
        cache = self.catalogs if action == CATALOG else self.receipts
        found = cache.get((character, operation)) if self.visit == (session, epoch) else None
        if not found or found[0][:4] != (visit, action, owner, host.last_game.get("save_scope")):
            raise party.RuleError("native_resident_barter_chunk_unavailable")
        return found[1].frame(operation, owner, index)

    @staticmethod
    async def _command(bridge, arguments, visit, owner, action, timeout):
        result = await bridge.command(action, *arguments, timeout=timeout, update_status=False)
        if (not isinstance(result, dict)
                or (result.get("map"), result.get("pawn"), result.get("character"),
                    result.get("owner"), result.get("verb")) !=
                (visit.area, visit.pawn, visit.character, owner, _VERB[action])
                or result.get("status") not in ("accepted", "error")):
            raise BarterReplyError("The stock NPC barter result did not match the admitted view")
        return result

    def _record(self, cache, maximum, key, fingerprint, response):
        cache[key] = fingerprint, response
        if len(cache) > maximum:
            # Prefer an older exchange from an active shopper over the only
            # receipt a disconnected guest can use to finish their exchange.
            if cache is self.receipts:
                latest = {entry[0]: entry for entry in cache}
                for entry in cache:
                    if entry != latest[entry[0]]:
                        del cache[entry]
                        return
            cache.popitem(last=False)

    async def perform(self, host, bridge, guest_id, character, action, target, operation, *, screen=None):
        if (action not in ACTIONS or not _token(operation) or not isinstance(target, str) or len(target) > 2000
                or screen is not None and not valid_sequence(screen)):
            raise party.RuleError("native_resident_barter_invalid_request")
        if bridge.local_bridge is None:
            raise party.RuleError("native_resident_barter_owner_unavailable")
        if continuation := response_continuation(target):
            return self.read_chunk(host, guest_id, character, action, operation, continuation)
        parts = target.split("@")
        if len(parts) not in (3, 4, 7) or not all(_token(part) for part in parts[:2]):
            raise party.RuleError("native_resident_barter_invalid_request")
        session, epoch, owner, *proposal = parts
        async with self.lock:
            visit = self._current(host, guest_id, character, session, epoch, replay=action == EXCHANGE)
            if not valid_owner(owner, visit.area):
                raise party.RuleError("native_resident_barter_invalid_trader")
            if self.visit != (session, epoch):
                self.visit = session, epoch
                self.catalogs.clear()
                self.receipts.clear()
                self.operations.clear()
            cache = self.catalogs if action == CATALOG else self.receipts
            key = character, operation
            if action == CATALOG:
                known = proposal[0] if len(proposal) == 1 else None
                if len(proposal) > 1 or known is not None and not native_npc_barter.STOCK_DIGEST.fullmatch(known):
                    raise party.RuleError("native_resident_barter_invalid_stock_version")
                extra = ()
            else:
                if len(proposal) != 4 or not valid_guid(proposal[0]):
                    raise party.RuleError("native_resident_barter_invalid_exchange")
                stock_id, give, receive, cash = proposal
                try:
                    selected = _selection(give, receive)
                    payment = native_npc_barter.integer(cash, 0, native_npc_barter.MAX_CASH)
                except ValueError as error:
                    raise party.RuleError("native_resident_barter_invalid_exchange") from error
                if not selected["give"] and not (selected["receive"] and payment):
                    raise party.RuleError("native_resident_barter_invalid_exchange")
                extra = operation, stock_id, give or "-", receive or "-", cash
            save_scope = host.last_game.get("save_scope")
            fingerprint = visit, action, owner, save_scope, tuple(proposal), screen
            if found := cache.get(key):
                if found[0] != fingerprint:
                    raise party.RuleError("operation_id_conflict")
                return found[1].frame(operation, owner)
            if action == EXCHANGE and key in self.operations:
                previous, refusal = self.operations[key]
                if previous != fingerprint:
                    raise party.RuleError("operation_id_conflict")
                raise party.RuleError(refusal or "native_resident_barter_receipt_expired")
            if action == EXCHANGE:
                # A downed guest can read an exact settled receipt, but only
                # a guest who can still trade may submit a new exchange.
                self._current(host, guest_id, character, session, epoch)
                if self.pending:
                    if self.pending.key == key and self.pending.fingerprint != fingerprint:
                        raise party.RuleError("operation_id_conflict")
                    raise party.RuleError(PENDING)
                if len(self.operations) >= _MAX_OPERATIONS:
                    raise party.RuleError("barter_refused_operation_capacity")
                retained = await native_inventory.retain_guest_save(host, bridge, character, visit.pawn)
                if (not retained or bridge.local_bridge is None or host.last_game.get("save_scope") != save_scope
                        or self._current(host, guest_id, character, session, epoch) != visit):
                    raise party.RuleError("native_resident_barter_guest_scope_changed")
            arguments = visit.area, visit.pawn, character, owner, *extra
            if screen is not None:
                arguments = (*arguments, str(screen))
            if action == EXCHANGE:
                pending = _PendingExchange(visit, save_scope, owner, operation, fingerprint, (*arguments[:9], _RECOVER))
                return await self._perform_exchange(host, bridge, arguments, pending)
            try:
                report = await self._command(bridge, arguments, visit, owner, action, 4.0)
            except LocalCommandNotSubmitted as error:
                raise party.RuleError("native_resident_barter_bridge_busy") from error
            if report["status"] == "error":
                raise party.RuleError(report["reason"])
            if (host.last_game.get("save_scope") != save_scope
                    or self._current(host, guest_id, character, session, epoch) != visit):
                raise party.RuleError("native_resident_barter_guest_scope_changed")
            report = {**report, "session": session, "visit": epoch}
            version = native_npc_barter.stock_version(report)
            response = _Response(version) if version == known else _Response.build(report, version)
            self._record(cache, _MAX_CATALOGS, key, fingerprint, response)
            return response.frame(operation, owner)

    async def _perform_exchange(self, host, bridge, arguments, pending):
        self.pending = pending
        try:
            report = await self._command(bridge, arguments, pending.visit, pending.owner, EXCHANGE, 1.0)
        except LocalCommandNotSubmitted as error:
            self.pending = None
            raise party.RuleError("native_resident_barter_bridge_busy") from error
        except (OSError, RuntimeError, ValueError):
            await self._recover(host, bridge, pending)
        else:
            if not pending.current(host):
                raise party.RuleError(PENDING)
            if report["status"] == "accepted":
                try:
                    self._settle(host, pending, report)
                except (RuntimeError, ValueError, KeyError, TypeError):
                    pass
            elif (reason := report.get("reason", "")).startswith("barter_refused_"):
                self.operations[pending.key] = pending.fingerprint, reason
                self.pending = None
                raise party.RuleError(reason)
        if self.pending:
            host.control.event("native_resident_barter_unverified", character_id=pending.visit.character,
                               owner=pending.owner, operation_id=pending.operation)
            raise party.RuleError(PENDING)
        _, refusal = self.operations[pending.key]
        if refusal:
            raise party.RuleError(refusal)
        return self.receipts[pending.key][1].frame(pending.operation, pending.owner)

    async def reconcile(self, host, bridge):
        pending = self.pending
        if pending is None or pending.next_retry > time.monotonic():
            return
        async with self.lock:
            if self.pending is pending:
                await self._recover(host, bridge, pending)

    async def _recover(self, host, bridge, pending):
        if not pending.current(host):
            return
        pending.next_retry = time.monotonic() + 1.0
        try:
            report = await self._command(bridge, pending.arguments, pending.visit, pending.owner, EXCHANGE, 0.75)
            if not pending.current(host):
                return
            if report["status"] == "accepted":
                self._settle(host, pending, report, recovered=True)
            elif report.get("reason") == _NO_RECEIPT:
                self.operations[pending.key] = pending.fingerprint, _NO_RECEIPT
                self.pending = None
        except (OSError, RuntimeError, ValueError, KeyError, TypeError):
            return
        if self.pending is None:
            host.control.event("native_resident_barter_receipt_recovered", character_id=pending.visit.character,
                               owner=pending.owner, operation_id=pending.operation, status=report["status"])

    def _settle(self, host, pending, report, *, recovered=False):
        visit = pending.visit
        proof = {**report, "session": visit.session, "visit": visit.epoch}
        wallet = proof.pop("cash_current") if recovered else proof["cash"]
        response = _Response.build(proof)
        self._publish_exchange(host, visit, proof, wallet)
        self.operations[pending.key] = pending.fingerprint, None
        self._record(self.receipts, _MAX_RECEIPTS, pending.key, pending.fingerprint, response)
        self.pending = None

    @staticmethod
    def _publish_exchange(host, visit, report, wallet):
        inventory = host.party["players"][visit.character].get("native_inventory", {})
        for transfer in report["transfers"]:
            guid = transfer["source_guid"] if transfer["direction"] == "give" else transfer["guid"]
            inventory.pop(guid, None)
            host.native_pickup.forget_committed_row(visit.character, guid)
        host.party["economy"].update(wallet=wallet, native_wallet_active=True)
        if host.last_game.get("map") == visit.area and host.zone_epoch == visit.epoch:
            host.last_game = {**host.last_game, "native_wallet": wallet}

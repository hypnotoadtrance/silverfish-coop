"""Use the stock Sewer Thing menus with detached guest barter receipts."""

import asyncio
from collections import OrderedDict
import contextlib
from dataclasses import dataclass
import re
import uuid

from . import native_inventory_grant, native_loot, party
from .content_paths import named_actor
from .native_gold import valid_guid
from .travel import CISTERN


ACTION = "native-resident-sewer"
AUTHORITY = ACTION + "-authority"
VIEW = ACTION + "-view"
SETTLE = ACTION + "-settle"
INPUT = (ACTION + "-input").encode()
REPLY = ACTION + "-reply"
KEY = "native_resident_sewer"
MAX_BODY = 14 * 1024
_ORDINAL = re.compile(r"(?:[1-9]|1[0-9]|2[0-6])")
_MASK = re.compile(r"[01]{26}")
_WORD = re.compile(r"[a-z][a-z0-9_]{1,95}")
_NUMBER = re.compile(r"0|[1-9][0-9]{0,9}")


def token(value):
    return isinstance(value, str) and value != "0" * 32 and party.REQUEST_ID.fullmatch(value) is not None


def inventory_changes(rows):
    if not isinstance(rows, list) or not 2 <= len(rows) <= 33 or not all(isinstance(row, str) for row in rows):
        raise ValueError("sewer_trade_invalid_inventory_receipt")
    seen = set()
    rewards = 0
    for row in rows:
        parts = row.split("\t")
        if len(parts) != 6:
            raise ValueError("sewer_trade_invalid_inventory_receipt")
        kind, guid, item_class, before, after, text = parts
        if (kind != "change" or not valid_guid(guid) or guid in seen or
                not _NUMBER.fullmatch(before) or not _NUMBER.fullmatch(after) or before == after):
            raise ValueError("sewer_trade_invalid_inventory_receipt")
        preimage, outcome = int(before), int(after)
        if max(preimage, outcome) >= 2**31 or (outcome == 0) != (text == "-"):
            raise ValueError("sewer_trade_invalid_inventory_receipt")
        native_inventory_grant.parse_item(f"{guid}@{item_class}@{text if outcome else '(Ammo=0)'}")
        seen.add(guid)
        rewards += outcome > preimage
    encoded = ("\n".join(rows) + "\n").encode("utf-8")
    if rewards != 1 or len(encoded) > MAX_BODY:
        raise ValueError("sewer_trade_invalid_inventory_receipt")
    return encoded


def parse_reply(raw, request):
    if not isinstance(raw, str) or not raw.endswith("\n") or len(raw.encode("utf-8")) > MAX_BODY + 512:
        raise RuntimeError("sewer_trade_invalid_native_reply")
    header, *rows = raw[:-1].split("\n")
    fields = header.split("\t")
    if len(fields) != 4 or tuple(fields[:3]) != (REPLY, *request[:2]):
        raise RuntimeError("sewer_trade_invalid_native_reply")
    state = fields[3]
    if state.startswith(("sewer_trade_refused_", "sewer_exchange_projection_", "mutation_unverified_")):
        if rows or not _WORD.fullmatch(state):
            raise RuntimeError("sewer_trade_invalid_native_reply")
        raise party.RuleError(state)
    action = request[1]
    if action == AUTHORITY and len(request) == 9:
        verb = request[7]
        if verb == "offer" and state == "exchanged":
            inventory_changes(rows)
            return {"status": state, "rows": rows}
        if not rows and ((verb == "enter" and state in ("first", "repeat")) or
                         (verb == "catalog" and _MASK.fullmatch(state))):
            return {"status": state}
    if not rows and ((action == VIEW and state in ("shown", "closed")) or
                     (action == SETTLE and state in ("applied", "already"))):
        return {"status": state}
    raise RuntimeError("sewer_trade_invalid_native_reply")


@dataclass(frozen=True)
class Input:
    session: str
    visit: str
    scope: str
    pawn: str
    serial: str
    kind: str
    ordinal: str

    def matches(self, stock, save_scope):
        return stock == (self.session, self.visit, CISTERN, self.pawn) and self.scope == save_scope

    @property
    def arguments(self):
        return self.session, self.visit, self.scope, self.pawn, self.serial

    def operation(self, verb):
        return uuid.uuid5(uuid.NAMESPACE_OID, f"{self.session}:{self.visit}:{self.scope}:sewer:{self.serial}:{verb}").hex


def parse_input(raw):
    data = raw.decode("utf-8").split("\t")
    if len(data) != 8 or data[0] != INPUT.decode():
        raise ValueError("sewer_trade_invalid_stock_input")
    _, session, visit, scope, pawn, serial, kind, ordinal = data
    if (not all(map(token, (session, visit, scope))) or not named_actor(CISTERN, pawn, "Player_FP_C") or
            not serial.isascii() or not serial.isdigit() or len(serial) > 16 or not 0 < int(serial) < 2**53 or
            not ((kind == "enter" and ordinal == "0") or (kind == "response" and ordinal in ("1", "2")) or
                 (kind == "offer" and _ORDINAL.fullmatch(ordinal)))):
        raise ValueError("sewer_trade_invalid_stock_input")
    return Input(session, visit, scope, pawn, serial, kind, ordinal)


class HostSewer:
    def __init__(self):
        self.replies = OrderedDict()
        self.lock = asyncio.Lock()

    async def perform(self, host, bridge, character, operation, target):
        async with self.lock:
            return await self._perform(host, bridge, character, operation, target)

    async def _perform(self, host, bridge, character, operation, target):
        fields = target.split("@") if isinstance(target, str) and len(target) <= 43 else ()
        if len(fields) != 3 or not token(operation):
            raise party.RuleError("sewer_trade_refused_request")
        visit, verb, ordinal = fields
        game = host.last_game
        scope = game.get("save_scope")
        if (visit != host.zone_epoch or not token(visit) or not token(scope) or host.stopping or host.transitioning or
                host.native_checkpoint_unsafe or (game.get("state"), game.get("map")) != ("hosting", CISTERN) or
                (verb == "offer" and not _ORDINAL.fullmatch(ordinal)) or
                (verb in ("enter", "catalog") and ordinal != "-") or verb not in ("enter", "catalog", "offer")):
            raise party.RuleError("sewer_trade_refused_visit")
        pawn = native_loot._scope(host, character)
        if not named_actor(CISTERN, pawn, "Player_FP_C"):
            raise party.RuleError("sewer_trade_refused_owner")
        key = visit, character, operation
        if prior := self.replies.get(key):
            if prior[0] != target:
                raise party.RuleError("operation_id_conflict")
            return prior[1]
        for prior in host.party["receipts"].get(character, ()):
            if prior["id"] == operation:
                raise party.RuleError("sewer_trade_receipt_expired" if prior["request"] == [ACTION, target, None]
                                      else "operation_id_conflict")

        proof = await bridge.command(AUTHORITY, scope, visit, character, pawn, operation, verb, ordinal,
                                     update_status=False, timeout=2)
        result = {KEY: proof}
        if proof["status"] == "first":
            host.pending_host_save = True
        if proof["status"] == "exchanged":
            host.queue_guest_save(character, pawn, game=game)
            receipts = host.party["receipts"].setdefault(character, [])
            receipts.append({"id": operation, "request": [ACTION, target, None],
                             "result": {KEY: {"status": "exchanged"}}})
            del receipts[:-party.RECENT_ACTIONS]
            with contextlib.suppress(OSError, RuntimeError):
                host.control.event("native_resident_sewer_trade", actor=character, ordinal=int(ordinal))
        self.replies[key] = target, result
        if len(self.replies) > 64:
            self.replies.popitem(last=False)
        return result


class GuestSewer:
    def __init__(self):
        self.task = None
        self.pending = None

    async def close(self):
        self.pending = None
        task, self.task = self.task, None
        if task:
            task.cancel()
            try:
                await task
            except asyncio.CancelledError:
                pass

    async def sync(self, client, events):
        stock, save = client.stock_interaction_scope(), client.last_game.get("save_scope")
        if self.pending and not self.pending.matches(stock, save):
            self.pending = None
        if self.pending is None:
            self.pending = next((event for event in events if event.matches(stock, save)), None)
        if self.task:
            if not self.task.done():
                return
            await self.task
            self.task = None
        if self.pending:
            event, self.pending = self.pending, None
            self.task = asyncio.create_task(self._run(client, event))

    async def _run(self, client, event):
        def current():
            return event.matches(client.stock_interaction_scope(), client.last_game.get("save_scope"))

        async def authority(verb, ordinal="-"):
            target = f"{event.visit}@{verb}@{ordinal}"
            for attempt in range(3):
                if not current():
                    raise party.RuleError("sewer_trade_refused_view_scope")
                try:
                    response = await client.gameplay_action(ACTION, event.operation(verb), target)
                    return response[KEY]
                except party.RuleError as error:
                    if attempt == 2 or str(error) != "sewer_trade_refused_guest_scope":
                        raise
                except (OSError, RuntimeError):
                    if attempt == 2:
                        raise
                await asyncio.sleep(.1)

        async def local(action, *args, body=None):
            if current():
                return await client.bridge.command(action, *event.arguments, *args, catalog_body=body,
                                                   update_status=False, timeout=1.5)
            raise party.RuleError("sewer_trade_refused_view_scope")

        try:
            if event.kind == "enter":
                result = await authority("enter")
                await local(VIEW, result["status"])
            elif event.kind == "response" and event.ordinal == "2":
                await local(VIEW, "close")
            else:
                if event.kind == "offer":
                    settled = await authority("offer", event.ordinal)
                    body = inventory_changes(settled["rows"])
                    await local(SETTLE, body=body)
                catalog = await authority("catalog")
                await local(VIEW, catalog["status"])
        except (OSError, RuntimeError, ValueError, KeyError) as error:
            with contextlib.suppress(OSError, RuntimeError):
                client.control.event("native_resident_sewer_unavailable", stage=event.kind, reason=str(error)[:160])
            if current():
                try:
                    await local(VIEW, "close")
                except (OSError, RuntimeError, ValueError):
                    pass

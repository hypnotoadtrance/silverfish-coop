"""Settle the stock Missing Contact package and its shared failure in one visit."""

import re
import time
import uuid
from collections import OrderedDict, deque
from dataclasses import dataclass, field

from . import native_finite_shop, native_guest_inventory, native_host_dig_live, native_inventory
from . import native_inventory_layout, native_rewards, native_shop_view, party
from .content_paths import named_actor
from .local_bridge import INPUT_CAPACITY, LocalCommandReplyUnavailable, command_with_receipt
from .native_gold import valid_guid


ACTION = "native-resident-sealed-package"
RECOVER = ACTION + "-recover"
INPUT = ACTION.encode("ascii") + b"\t"
HOST_INPUT = ACTION.encode("ascii") + b"-host\t"
RESULT = "native_resident_sealed_package"
CLASS = "/Game/Classes/Items/Key_Items/Package_Item_FarmHouse.Package_Item_FarmHouse_C"
QUEST = "Note_Farmhouse"
REPLY_UNAVAILABLE = "native_sealed_package_reply_unavailable"
RECEIPT_MISSING = "guest_missing_contact_package_refused_receipt_unavailable"
SCOPE_UNAVAILABLE = "guest_missing_contact_package_refused_scope"
_INTEGER = re.compile(r"0|-?[1-9][0-9]{0,9}")
_REFUSAL = re.compile(r"(?:guest_missing_contact_package_refused_|mutation_unverified_guest_missing_contact_package_)[a-z_]+")


def _scope(value):
    return isinstance(value, str) and value != "0" * 32 and party.REQUEST_ID.fullmatch(value) is not None


def _fields(body):
    fields = body.split("|") if isinstance(body, str) and len(body) <= 38 else ()
    if len(fields) != 3 or not valid_guid(fields[0]) or fields[1] not in ("-1", "0", "1") or fields[2] not in ("0", "1"):
        raise ValueError("Invalid sealed package confirmation")
    return tuple(fields)


def _awards(values, source):
    if not isinstance(values, list) or not 1 <= len(values) <= 16:
        raise ValueError("Invalid sealed package contents")
    seen = {source}
    rows = []
    for item in values:
        if not isinstance(item, dict) or set(item) != {"guid", "class_path", "text"}:
            raise ValueError("Invalid sealed package content row")
        row = native_finite_shop.parse_purchased_row(("", item["guid"], item["class_path"], item["text"]))
        if row["guid"] in seen or row["class_path"] == CLASS:
            raise ValueError("Duplicate sealed package content row")
        seen.add(row["guid"])
        rows.append(row)
    return rows


@dataclass(frozen=True)
class SealedInput(native_inventory_layout.PersonalInput):
    action = ACTION
    result_key = RESULT
    body_key = "package"
    affects_quest_journal = True
    _confirmed_awards: list[tuple[str, str, str]] = field(default_factory=list, init=False, compare=False, repr=False)

    def verifies(self, proof, character, operation):
        if not super().verifies(proof, character, operation) or proof.get("step") != -7:
            return False
        try:
            _awards(proof.get("awards"), _fields(self.body)[0])
        except (TypeError, ValueError):
            return False
        return True

    async def project(self, client, proof):
        session, visit, save, area, pawn = self.scope
        guid, count, _ = _fields(self.body)
        common = (session, visit, area, save, pawn)
        awards = [(item["guid"], item["class_path"], item["text"]) for item in proof["awards"]]
        confirmed = len(self._confirmed_awards)
        if awards[:confirmed] != self._confirmed_awards:
            raise ValueError("The sealed package's confirmed awards changed during retry")
        for award in awards[confirmed:]:
            if native_inventory_layout.GuestPersonalActions.current_scope(client) != self.scope:
                return
            identity, item_class, text = award
            await client.bridge.command(native_shop_view.PROJECT_ITEM, *common, "receive", identity,
                item_class, "1", "0", text, timeout=1.0, update_status=False, skip_if_busy=True)
            self._confirmed_awards.append(award)
        if native_inventory_layout.GuestPersonalActions.current_scope(client) == self.scope:
            await client.bridge.command(native_shop_view.PROJECT_ITEM, *common, "remove", guid, CLASS,
                "1", count, timeout=1.0, update_status=False, skip_if_busy=True)


def parse_input(record):
    if parts := native_inventory_layout.scoped_input(record, INPUT):
        try:
            _fields(parts[2])
        except ValueError:
            return None
        return SealedInput(*parts)
    return None


def parse_host_input(record):
    if not record.startswith(HOST_INPUT) or len(record) > 720:
        return None
    try:
        _, save, area, pawn, sequence, body = record.decode("ascii").split("\t")
        _fields(body)
    except (UnicodeError, ValueError):
        return None
    if (not _scope(save) or not named_actor(area, pawn, "Player_FP_C") or not sequence.isdecimal()
            or len(sequence) > 16 or not 0 < int(sequence) < 2**53):
        return None
    return save, area, pawn, int(sequence), body


def parse_reply(raw, request):
    rows = [line.split("\t") for line in raw[:-1].split("\n")] if len(raw) <= 70_000 and raw.endswith("\n") else []
    if (len(request) != 10 or not rows or len(rows[0]) != 12 or
            tuple(rows[0][:-1]) != (ACTION + "-reply", "1", request[0], *request[2:])):
        raise LocalCommandReplyUnavailable("The sealed package receipt did not match the exact request")
    status = rows[0][-1]
    if status != "used":
        if len(rows) != 1 or not _REFUSAL.fullmatch(status):
            raise LocalCommandReplyUnavailable("Invalid sealed package refusal")
        if request[1] == RECOVER and status == SCOPE_UNAVAILABLE:
            raise LocalCommandReplyUnavailable("The sealed package recovery scope is unavailable")
        return {"status": status}
    wallet = {}
    if request[1] == RECOVER:
        current = rows.pop()
        if (len(current) != 2 or current[0] != "current-wallet" or not _INTEGER.fullmatch(current[1])
                or not -2**31 <= int(current[1]) < 2**31):
            raise LocalCommandReplyUnavailable("The sealed package receipt did not verify the current wallet")
        wallet["current_wallet"] = int(current[1])
    if (not 3 <= len(rows) <= 18 or len(rows[1]) != 4 or rows[1][:2] != ["failure", "-7"]
            or not all(_INTEGER.fullmatch(value) and -2**31 <= int(value) < 2**31 for value in rows[1][2:])
            or any(len(row) != 3 for row in rows[2:])):
        raise LocalCommandReplyUnavailable("Invalid sealed package failure or contents")
    items = ({"guid": guid, "class_path": item_class, "text": text} for guid, item_class, text in rows[2:])
    try:
        awards = _awards(list(items), request[7])
    except ValueError as error:
        raise LocalCommandReplyUnavailable("Invalid sealed package contents") from error
    return {"status": status, "step": -7, "wallet": int(rows[1][2]), "reputation": int(rows[1][3]),
            "awards": awards, **wallet}


@dataclass
class UnverifiedOpen:
    visit: tuple
    arguments: tuple
    command_id: str
    recipients: tuple
    retry_at: float
    last_status: str | None = None


class HostPackages:
    def __init__(self):
        self.receipts = OrderedDict()
        self.receipt_visit = None
        self.host_inputs = deque()
        self.host_visit = None
        self.next_try = 0.
        self.opening = False
        self.unverified = None

    @property
    def pending(self):
        return bool(self.host_inputs) or self.opening or self.unverified is not None

    @staticmethod
    def _current(host):
        game = host.last_game
        scope = game.get("save_scope")
        area = game.get("map")
        pawn = game.get("pawns", {}).get("local", {}).get("name")
        if (not host.resident_native_host or game.get("state") != "hosting" or not _scope(scope)
                or not named_actor(area, pawn, "Player_FP_C") or host.transitioning or host.stopping
                or host.party.get("wipe") or host.native_checkpoint_unsafe or time.monotonic() - host.last_seen > 2):
            return None
        return scope, area, pawn

    async def _resolve(self, host, bridge, scope, character, pawn, operation, body):
        guid, count, confirmed = _fields(body)
        save, area, _ = scope
        visit = host.control.generation, host.zone_epoch, save, area
        if visit != self.receipt_visit:
            self.receipt_visit = visit
            self.receipts.clear()
        key = pawn, character, operation
        if settled := self.receipts.get(key):
            if settled[0] != body:
                raise party.RuleError("guest_missing_contact_package_refused_operation_conflict")
            return settled[1]
        if self.opening or self.unverified is not None:
            raise party.RuleError(REPLY_UNAVAILABLE)
        if not native_host_dig_live.may_open_package(host.party, guid, character):
            raise party.RuleError("guest_missing_contact_package_refused_custody")
        args = save, area, pawn, character, operation, guid, count, confirmed
        command_id = uuid.uuid4().hex
        recipients = tuple(sorted(set(host.roles().values()) & host.party["players"].keys()))
        self.opening = True
        try:
            receipt = await command_with_receipt(
                bridge, (ACTION, *args), (RECOVER, *args), timeout=.85, command_id=command_id)
        except LocalCommandReplyUnavailable as error:
            if getattr(bridge, "local_bridge", None) is not None:
                self.unverified = UnverifiedOpen(visit, args, command_id, recipients, time.monotonic() + .25)
            raise party.RuleError(REPLY_UNAVAILABLE) from error
        except (OSError, RuntimeError, ValueError) as error:
            raise party.RuleError(REPLY_UNAVAILABLE) from error
        finally:
            self.opening = False
        if receipt["status"] == RECEIPT_MISSING:
            raise party.RuleError(REPLY_UNAVAILABLE)
        if receipt["status"] != "used":
            if receipt["status"].startswith("mutation_unverified_"):
                host.control.event("native_sealed_package_unverified", reason=receipt["status"], character_id=character)
            raise party.RuleError(receipt["status"])
        current = self._current(host)
        if current is None or (host.control.generation, host.zone_epoch, *current[:2]) != visit:
            if getattr(bridge, "local_bridge", None) is not None:
                self.unverified = UnverifiedOpen(visit, args, command_id, recipients, time.monotonic() + .25)
            raise party.RuleError(REPLY_UNAVAILABLE)
        return self._commit(host, visit, args, recipients, receipt)

    def _commit(self, host, visit, args, recipients, receipt):
        _, _, pawn, character, operation, guid, count, confirmed = args
        key = pawn, character, operation
        body = "|".join((guid, count, confirmed))
        if self.receipt_visit == visit and (settled := self.receipts.get(key)):
            if settled[0] != body:
                raise party.RuleError("guest_missing_contact_package_refused_operation_conflict")
            return settled[1]
        actor = host.party["players"][character]
        actor.get("native_inventory", {}).pop(guid, None)
        if character != "host":
            host.native_pickup.forget_committed_row(character, guid)
        native_host_dig_live.opened_package(host.party, guid, character)
        recipients = [recipient for recipient in recipients if recipient in host.party["players"]]
        for recipient in recipients:
            member = host.party["players"][recipient]
            member["quest_xp"] = member.get("quest_xp", 0) + 1
            if recipient != "host":
                native_rewards.queue(member, 1)
        host.party["economy"].update(wallet=receipt.get("current_wallet", receipt["wallet"]), native_wallet_active=True)
        host.party.setdefault("native_quests", {})[QUEST] = {"quest_id": QUEST, "actor": character,
            "step": -7, "consumed_package": guid, "wallet": receipt["wallet"], "reputation": {"8": receipt["reputation"]},
            "recipients": recipients, "xp": 1}
        host.pending_host_save = True
        if self.receipt_visit == visit:
            self.receipts[key] = body, receipt
            if len(self.receipts) > 32:
                self.receipts.popitem(last=False)
        return receipt

    async def _recover(self, host, bridge, visit):
        pending = self.unverified
        if pending.visit != visit:
            self.unverified = None
            return
        if time.monotonic() < pending.retry_at:
            return
        pending.retry_at = time.monotonic() + .5
        try:
            receipt = await bridge.command(RECOVER, *pending.arguments, command_id=pending.command_id,
                                           timeout=.5, update_status=False)
        except (OSError, RuntimeError, ValueError):
            return
        scope = self._current(host)
        if (self.unverified is not pending or scope is None
                or (host.control.generation, host.zone_epoch, *scope[:2]) != visit):
            return
        status = receipt["status"]
        if status == "used":
            self._commit(host, visit, pending.arguments, pending.recipients, receipt)
        elif status != RECEIPT_MISSING:
            if status.startswith("mutation_unverified_") and pending.last_status != status:
                pending.last_status = status
                host.control.event("native_sealed_package_unverified", reason=status,
                                   character_id=pending.arguments[3])
            return
        self.unverified = None

    async def guest(self, host, bridge, guest_id, character, operation, target):
        parts = native_inventory_layout.scoped_target(target, 38)
        if not parts or not _scope(operation):
            raise party.RuleError("guest_missing_contact_package_refused_arguments")
        token, epoch, sequence, body = parts
        _fields(body)
        scope = self._current(host)
        lookup = native_guest_inventory.HostSnapshots.visit
        visit = lookup(host, guest_id, character, token, epoch)
        player = host.party["players"].get(character)
        if not scope or not visit or not player or player.get("downed") or character in host.party["pending_spawns"]:
            raise party.RuleError("native_sealed_package_owner_unavailable")
        try:
            pinned = await native_inventory.retain_guest_save(host, bridge, character, visit.pawn, timeout=.5)
        except (OSError, RuntimeError, ValueError) as error:
            raise party.RuleError("native_sealed_package_owner_unavailable") from error
        if not pinned or lookup(host, guest_id, character, token, epoch) != visit or self._current(host) != scope:
            raise party.RuleError("native_sealed_package_owner_unavailable")
        receipt = await self._resolve(host, bridge, scope, character, visit.pawn, operation, body)
        return {RESULT: {"session": token, "visit": epoch, "map": visit.area, "character": character,
            "sequence": sequence, "operation_id": operation, "package": body, "step": -7, "status": "applied",
            "awards": receipt["awards"]}}

    async def poll_host(self, host, bridge):
        game = host.last_game
        visit = (host.control.generation, host.zone_epoch, game.get("save_scope"), game.get("map"),
                 game.get("pawns", {}).get("local", {}).get("name"))
        if visit != self.host_visit:
            self.host_inputs.clear()
            self.next_try = 0.
            self.host_visit = visit
        scope = self._current(host)
        if not scope or self.opening:
            return
        if self.unverified is not None:
            await self._recover(host, bridge, visit[:4])
            if self.unverified is not None:
                return
        room = INPUT_CAPACITY - len(self.host_inputs)
        if room:
            self.host_inputs.extend(row for row in bridge.resident_sealed_host_inputs(limit=room) if row[:3] == scope)
        if not self.host_inputs or time.monotonic() < self.next_try:
            return
        _, _, pawn, sequence, body = self.host_inputs[0]
        operation = uuid.uuid5(uuid.NAMESPACE_OID, f"{visit[0]}:{visit[1]}:{pawn}:seal:{sequence}").hex
        try:
            await self._resolve(host, bridge, scope, "host", pawn, operation, body)
        except party.RuleError as error:
            if str(error) == REPLY_UNAVAILABLE:
                self.next_try = time.monotonic() + .5
                return
            host.control.event("native_sealed_package_refused", reason=str(error), character_id="host")
        self.host_inputs.popleft()
        self.next_try = 0.

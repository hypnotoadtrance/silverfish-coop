"""Relay ordered changes to a resident guest's own stock inventory."""

import asyncio
from collections import deque
import contextlib
from dataclasses import dataclass
import re
import time
from typing import ClassVar
import uuid

from . import native_guest_inventory, native_inventory, party
from .content_paths import item_class_name, named_actor
from .local_bridge import (
    INPUT_CAPACITY, INPUT_LIMIT, LocalCommandInvalidPayload, LocalCommandNotSubmitted,
    LocalCommandReplyUnavailable, command_with_receipt,
)
from .travel import OBSERVATORY


ACTION = "native-resident-inventory-layout"
RECOVER = ACTION + "-recover"
LOCAL_COMMANDS = (ACTION, RECOVER)
INPUT = ACTION.encode("ascii") + b"\t"
REPLY = ACTION + "-reply"
RESULT = "native_resident_inventory_layout"
MAX_DELTA_BYTES = 699
MAX_STASH_BYTES = 16_000
_STASH_INDEX = re.compile(r"(?:0|[1-9][0-9]{0,3})")
_PACK_QUANTITY = re.compile(r"(?:0|[1-9][0-9]{0,9})")
_STASH_TEXT = re.compile(r"(?:[0-9A-F]{2}){1,7000}")
_WORKBENCH_SCRAP = "/Game/Classes/Items/Item_ElectronicScrap.Item_ElectronicScrap_C"
_RESIDENT_GUEST = "native_resident_guest_status"
_PERSONAL_BACKLOG_LIMIT = 4 * INPUT_CAPACITY
_PERSONAL_RETRY_DELAY = .75
_PERSONAL_RECOVERY_SECONDS = 10.
_PERSONAL_DEFERRED_RETRY_DELAY = 4.
_EQUIPMENT_WAIT_SECONDS = 2.0
_ROOM_CONTACT_RETRY_DELAY = .05
_QUEST_TEMPLATE_ATTEMPTS = 3
_SEQUENCE = re.compile(r"[1-9][0-9]{0,15}")
_GUID = re.compile(r"(?:-|[0-9A-F]{32})")
_REFUSAL = re.compile(r"(?:native_inventory_layout_|mutation_unverified_)[a-z0-9_]{1,72}")
ACCEPTED = {"applied", "already-applied"}
_RETRYABLE = {
    "game_snapshot_unavailable", "game_connection_unavailable", "native_actions_busy", "guest_not_active",
    "native_inventory_layout_host_unavailable", "native_inventory_layout_owner_unavailable",
    "native_inventory_layout_owner", "native_inventory_layout_reply_unavailable",
    "native_guest_save_scope_changed",
    "native_personal_consumable_host_unavailable", "native_personal_consumable_reply_unavailable",
    "native_personal_consumable_scope", "native_personal_consumable_container_scope",
    "native_personal_consumable_mail_scope",
    "native_passive_tick_host_unavailable", "native_passive_tick_owner", "native_passive_tick_reply_unavailable",
    "native_weapon_shot_owner_unavailable", "native_weapon_shot_reply_unavailable",
    "native_weapon_contact_owner_unavailable",
    "native_melee_contact_owner_unavailable", "stock_guest_dig_owner_unqualified",
    "native_guest_flare_owner_unavailable", "native_guest_flare_receipt_unavailable",
    "stock_photo_owner_unavailable", "stock_photo_reply_unavailable", "stock_photo_scope_unavailable",
    "stock_dialogue_reply_unavailable", "stock_dialogue_scope_unavailable",
    "native_board_bridge_busy", "native_board_contract_pending",
    "native_sealed_package_owner_unavailable", "native_sealed_package_reply_unavailable",
}
_UNSUBMITTED_RETRIES = {
    "game_snapshot_unavailable", "game_connection_unavailable", "native_actions_busy", "guest_not_active",
    "native_melee_contact_owner_unavailable",
}


def _token(value: str) -> bool:
    return bool(party.REQUEST_ID.fullmatch(value) and value != "0" * 32)


def _sequence(value: str) -> int:
    return int(value) if _SEQUENCE.fullmatch(value) and int(value) < 2**53 else 0


def valid_delta(value: str) -> bool:
    if not 0 < len(value) <= MAX_DELTA_BYTES or not value.isascii():
        return False
    before_seen, after_seen = set(), set()
    previous = ""
    for change in value.split(","):
        slot, separator, guids = change.partition(":")
        before, colon, after = guids.partition(":")
        if (not separator or not colon or len(slot) != 1 or slot not in "0123456789" or slot <= previous
                or not _GUID.fullmatch(before) or not _GUID.fullmatch(after) or before == after
                or "0" * 32 in (before, after) or before in before_seen or after in after_seen):
            return False
        if before != "-":
            before_seen.add(before)
        if after != "-":
            after_seen.add(after)
        previous = slot
    return True


def valid_stash_delta(value: str) -> bool:
    if not 0 < len(value) <= MAX_STASH_BYTES or not value.isascii():
        return False
    fields = value.split("|")
    if (len(fields) != 4 or fields[0] != "stash" or fields[1] in {"-", "0" * 32}
            or not _GUID.fullmatch(fields[1]) or fields[2] not in {"0", "1"}):
        return False
    seen, destinations = set(), set()
    changes_stash = False
    for record in fields[3].split(";"):
        row = record.split(",")
        if len(row) != 6:
            return False
        guid, source, dest, index, item, payload = row
        if (guid in seen or guid in {"-", "0" * 32} or not _GUID.fullmatch(guid)
                or source not in {"-1", "0", "1"} or dest not in {"-1", "0", "1"}):
            return False
        if dest == "-1":
            if source == "-1" or (index, item, payload) != ("-1", "-", "-"):
                return False
        elif (not _STASH_INDEX.fullmatch(index) or int(index) >= 4096 or (dest, index) in destinations
              or ((item, payload) == ("-", "-") and source == "-1")
              or ((item, payload) != ("-", "-")
                  and (not item_class_name(item, 512) or not _STASH_TEXT.fullmatch(payload)))):
            return False
        if dest != "-1":
            destinations.add((dest, index))
        seen.add(guid)
        changes_stash |= "1" in (source, dest)
    return changes_stash


def valid_pack_delta(value: str) -> bool:
    kind, separator, body = value.partition("|")
    if not separator or kind not in {"pack", "bench"} or len(value) > MAX_STASH_BYTES or not value.isascii():
        return False
    records = body.split(";")
    if kind == "bench":
        if len(records) != 2:
            return False
        payment, reward = (record.split(",") for record in records)
        if (len(payment) != 5 or len(reward) != 5 or payment[1:] != ["1", "-1", "-", "-"]
                or reward[2] == "-1" or reward[3] != _WORKBENCH_SCRAP):
            return False
    seen, positions = set(), set()
    for record in records:
        row = record.split(",")
        if len(row) != 5:
            return False
        guid, before, index, item, payload = row
        if (guid in seen or guid in {"-", "0" * 32} or not _GUID.fullmatch(guid)
                or not _PACK_QUANTITY.fullmatch(before) or int(before) > 2147483647):
            return False
        if index == "-1":
            if before == "0" or (item, payload) != ("-", "-"):
                return False
        elif (not _STASH_INDEX.fullmatch(index) or int(index) >= 4096 or index in positions
              or not item_class_name(item, 512) or not _STASH_TEXT.fullmatch(payload)):
            return False
        else:
            positions.add(index)
        seen.add(guid)
    return len(seen) >= 2 and bool(positions)


def valid_body(value: str) -> bool:
    if value.startswith("stash|"):
        return valid_stash_delta(value)
    if value.startswith(("pack|", "bench|")):
        return valid_pack_delta(value)
    if value.startswith("fuel|"):
        if len(value) != 41 or value[37] != "|" or value[39] != "|":
            return False
        guid, before, after = value[5:37], value[38], value[40]
        return (bool(_GUID.fullmatch(guid)) and guid != "0" * 32 and
                (before, after) in {("3", "2"), ("2", "1"), ("1", "0")})
    return valid_delta(value)


@dataclass(frozen=True)
class PersonalInput:
    action: ClassVar[str]
    result_key: ClassVar[str]
    body_key: ClassVar[str]
    first_retry_delay: ClassVar[float] = _PERSONAL_RETRY_DELAY
    affects_health: ClassVar[bool] = False
    affects_quest_journal: ClassVar[bool] = False
    journal_note: ClassVar[bool] = False
    quest_activation: ClassVar[bool] = False
    template_wait: ClassVar[str | None] = None
    combat_lane: ClassVar[str | None] = None
    expires_unsubmitted: ClassVar[str | None] = None
    scope: tuple[str, str, str, str, str]
    sequence: int
    body: str

    def operation(self, namespace: uuid.UUID) -> str:
        session, visit, save_scope, _, pawn = self.scope
        kind = self.action.removeprefix("native-resident-")
        return uuid.uuid5(namespace, f"{session}:{visit}:{save_scope}:{pawn}:{kind}:{self.sequence}").hex

    @property
    def required_equipment(self) -> str | None:
        return None

    @property
    def combat_items(self) -> tuple[str, ...]:
        return ()

    @property
    def target(self) -> str:
        return f"{self.scope[0]}@{self.scope[1]}@{self.sequence}@{self.body}"

    @property
    def event(self) -> str:
        return self.result_key.replace("native_resident_", "native_", 1)

    def verifies(self, proof, character, operation) -> bool:
        session, visit, _, area, _ = self.scope
        return (isinstance(proof, dict) and (proof.get("session"), proof.get("visit"), proof.get("map"),
                proof.get("character"), proof.get("sequence"), proof.get(self.body_key), proof.get("operation_id")) == (
                    session, visit, area, character, self.sequence, self.body, operation)
                and proof.get("status") in ACCEPTED)


class LayoutInput(PersonalInput):
    action = ACTION
    result_key = RESULT
    body_key = "delta"

    @property
    def delta(self) -> str:
        return self.body


def scoped_input(record: bytes, prefix: bytes, *, record_limit=INPUT_LIMIT) -> tuple | None:
    if len(record) > record_limit or not record.startswith(prefix):
        return None
    try:
        fields = record.decode("ascii").split("\t")
    except UnicodeError:
        return None
    if len(fields) != 8:
        return None
    _, session, visit, save_scope, area, pawn, sequence, body = fields
    if (all(_token(value) for value in (session, visit, save_scope)) and len(pawn) <= 512
            and named_actor(area, pawn, "Player_FP_C") and (index := _sequence(sequence))):
        return (session, visit, save_scope, area, pawn), index, body
    return None


def parse_input(record: bytes) -> LayoutInput | None:
    if (parts := scoped_input(record, INPUT, record_limit=MAX_STASH_BYTES + 1024)) and valid_body(parts[2]):
        if not parts[2].startswith("bench|") or parts[0][3] == OBSERVATORY:
            return LayoutInput(*parts)
    return None


def scoped_target(target: str | None, max_body: int) -> tuple[str, str, int, str] | None:
    fields = target.split("@") if isinstance(target, str) and len(target) <= max_body + 83 else ()
    if (len(fields) != 4 or not _token(fields[0]) or not _token(fields[1])
            or not (index := _sequence(fields[2]))):
        return None
    return fields[0], fields[1], index, fields[3]


def parse_target(target: str | None) -> tuple[str, str, int, str]:
    parts = scoped_target(target, MAX_STASH_BYTES)
    if parts is None or not valid_body(parts[3]):
        raise party.RuleError("native_inventory_layout_invalid_request")
    return parts


class LayoutReceiptError(LocalCommandReplyUnavailable):
    """The game reply could not verify the inventory operation."""


def parse_reply(raw: str, fields: tuple[str, ...]) -> dict:
    row = raw[:-1].split("\t") if len(raw) <= 1024 and raw.endswith("\n") and raw.isascii() else ()
    if len(row) != 8 or len(fields) != 6:
        raise LayoutReceiptError("The native inventory layout receipt was malformed")
    tag, version, nonce, area, pawn, character, bound_operation, status = row
    if ((tag, version, nonce, pawn, character, bound_operation) != (
            REPLY, "1", fields[0], fields[2], fields[3], fields[5])
            or len(pawn) > 512 or status in ACCEPTED and not named_actor(area, pawn, "Player_FP_C")
            or status not in ACCEPTED and not _REFUSAL.fullmatch(status)):
        raise LayoutReceiptError("The native inventory layout receipt did not match the request")
    return {"map": area, "pawn": pawn, "character": character, "status": status}


class HostLayouts:
    """Verify the admitted visitor and retain only their latest settled layout receipt."""

    def __init__(self):
        self.completed = {}

    async def apply(self, host, bridge, guest_id: str, character: str, operation: str, target: str | None) -> dict:
        if not isinstance(operation, str) or not _token(operation):
            raise party.RuleError("invalid_operation_id")
        session, epoch, sequence, delta = parse_target(target)
        lookup = native_guest_inventory.HostSnapshots.action_owner
        owner = lookup(host, guest_id, character, session, epoch)
        if (not host.resident_native_host or bridge.local_bridge is None or owner is None
                or time.monotonic() - host.last_seen > 3 or host.party.get("wipe")):
            raise party.RuleError("native_inventory_layout_host_unavailable")
        visit = owner[0]
        if delta.startswith("bench|") and visit.area != OBSERVATORY:
            raise party.RuleError("native_inventory_layout_host_unavailable")
        if prior := self.completed.get(character):
            prior_owner, prior_sequence, prior_operation, prior_delta, result = prior
            if prior_owner == owner and sequence <= prior_sequence:
                if (sequence, operation, delta) == (prior_sequence, prior_operation, prior_delta):
                    return result
                raise party.RuleError("native_inventory_layout_sequence_conflict")

        retained = await native_inventory.retain_guest_save(host, bridge, character, visit.pawn)
        if not retained or lookup(host, guest_id, character, session, epoch) != owner:
            raise party.RuleError("native_inventory_layout_host_unavailable")

        arguments = (visit.pawn, character, delta, f"op:{operation}")
        host.native_checkpoint_unsafe = True
        try:
            try:
                receipt = await command_with_receipt(
                    bridge, (ACTION, *arguments), (RECOVER, *arguments), timeout=.75)
                if (receipt.get("status") in ACCEPTED
                        and (receipt.get("map"), receipt.get("pawn"), receipt.get("character")) != (
                            visit.area, visit.pawn, character)):
                    raise LayoutReceiptError("The native inventory layout receipt did not match the admitted guest")
            except LocalCommandInvalidPayload as error:
                host.native_checkpoint_unsafe = False
                raise party.RuleError("native_inventory_layout_invalid_request") from error
            except (TimeoutError, LocalCommandNotSubmitted, LocalCommandReplyUnavailable) as error:
                host.native_checkpoint_unsafe = False
                with contextlib.suppress(OSError):
                    host.control.event("native_inventory_layout_receipt_unavailable", character_id=character,
                                       operation_id=operation, reason=str(error)[:160])
                raise party.RuleError("native_inventory_layout_reply_unavailable") from error
            status = receipt.get("status")
            if status not in ACCEPTED:
                if isinstance(status, str) and status.startswith("native_inventory_layout_"):
                    host.native_checkpoint_unsafe = False
                raise party.RuleError(status or "native_inventory_layout_reply_unavailable")
            host.native_checkpoint_unsafe = False
            if lookup(host, guest_id, character, session, epoch) != owner:
                raise party.RuleError("native_inventory_layout_host_unavailable")
            result = {RESULT: {
                "session": session, "visit": epoch, "map": visit.area, "character": character,
                "sequence": sequence, "operation_id": operation, "delta": delta, "status": status,
            }}
            for departed in self.completed.keys() - host.guest_lease_ids().keys():
                self.completed.pop(departed)
            self.completed[character] = owner, sequence, operation, delta, result
            return result
        finally:
            if host.native_checkpoint_unsafe:
                host.stopping = True


@dataclass
class PersonalReportAttempt:
    queued_at: float
    retry_at: float = 0.
    reason: str = ""
    could_have_applied: bool = False
    deferred: bool = False
    template_attempts: int = 0
    waiting_for_template: bool = False
    equipment_until: float = 0.
    projection: dict | None = None


class GuestPersonalActions:
    """Keep dependent stock reports ordered while independent combat lanes can retry separately."""

    def __init__(self):
        self.scope = None
        self.pending = deque()
        self.task = None
        self._running = None
        self._attempts = {}
        self.last_sequences = {}
        self._template_bypass = None
        self.health_after = 0
        self.last_vitals_use = 0

    def progress(self):
        if not self.pending:
            return None
        first = self.pending[0]
        attempt = self._attempts.get(first)
        return dict(count=len(self.pending), first=first.action, sequence=first.sequence,
                    running=self._running.action if self._running else None,
                    wait_seconds=round(time.monotonic() - attempt.queued_at, 1) if attempt else None,
                    deferred=bool(attempt and attempt.deferred), reason=attempt.reason if attempt else None)

    @staticmethod
    def current_scope(client):
        game = client.last_game
        if game.get(_RESIDENT_GUEST) is True and (visit := client.stock_interaction_scope()):
            session, epoch, area, pawn = visit
            return session, epoch, game.get("save_scope"), area, pawn
        return None

    async def close(self) -> None:
        if self.task is not None:
            self.task.cancel()
            with contextlib.suppress(asyncio.CancelledError):
                await self.task
        self.__init__()

    @property
    def inventory_pending(self) -> bool:
        if not self.pending:
            return False
        first = self._attempts.get(self.pending[0])
        return (first is None or not first.waiting_for_template
                or any(not record.affects_quest_journal for record in self.pending))

    def permits_equipment_selection(self, client, guid: str) -> bool:
        if not self.inventory_pending:
            return True
        first = self._template_bypass or self.pending[0]
        if first.required_equipment == guid and self.current_scope(client) == first.scope:
            return True
        if first is self.pending[0] and first.combat_lane is not None:
            return any(record.required_equipment == guid and self.current_scope(client) == record.scope
                       and self._attempts[record].reason == "stock_guest_dig_equipment_changed"
                       for record in self._combat_candidates() if record in self._attempts)
        return False

    def _waiting_for_equipment(self, client, record: PersonalInput, attempt: PersonalReportAttempt) -> bool:
        if not record.required_equipment or self.current_scope(client) != record.scope:
            return False
        selection = client.last_game.get("native_guest_equipment_selection", {})
        if (selection.get("map"), selection.get("pawn"), selection.get("guid")) != (
                *record.scope[3:], record.required_equipment):
            return False
        now = time.monotonic()
        if not attempt.equipment_until:
            attempt.equipment_until = now + _EQUIPMENT_WAIT_SECONDS
        return now < attempt.equipment_until

    def _attempt(self, record):
        attempt = self._attempts.get(record)
        if attempt is None:
            attempt = self._attempts[record] = PersonalReportAttempt(time.monotonic())
        return attempt

    def _combat_candidates(self):
        # The host and native bridge keep a sequence high-water mark for each
        # combat lane. Inventory or journal work is a fence because it may
        # affect items, equipment, or quest progress in more than one lane.
        lanes, items = set(), set()
        for record in self.pending:
            lane = record.combat_lane
            if lane is None:
                return
            touched = record.combat_items
            if lane not in lanes and items.isdisjoint(touched):
                yield record
            lanes.add(lane)
            items.update(touched)

    def _next_report(self, now):
        if self._template_bypass is not None:
            # A later turn-in can depend on the inventory change already sent.
            return self._template_bypass if self._attempt(self._template_bypass).retry_at <= now else None
        first = self.pending[0]
        attempt = self._attempt(first)
        if attempt.retry_at <= now:
            return first
        if attempt.waiting_for_template:
            self._template_bypass = next((record for record in self.pending if not record.affects_quest_journal), None)
            return self._template_bypass
        return next((record for record in self._combat_candidates()
                     if self._attempt(record).retry_at <= now), None)

    async def poll(self, client, active: bool) -> bool:
        scope = self.current_scope(client) if active else None
        if scope is None or client.bridge.local_bridge is None:
            return False
        if scope != self.scope:
            await self.close()
            self.scope = scope
        if self.task is not None and self.task.done():
            retry = self.task.result()
            self.task = None
            finished, self._running = self._running, None
            if not retry:
                self.pending.remove(finished)
                self._attempts.pop(finished, None)
                if finished is self._template_bypass:
                    self._template_bypass = None
        room = _PERSONAL_BACKLOG_LIMIT - len(self.pending)
        if room:
            # A delayed receipt must not leave personal inputs clogging the shared native queue.
            for record in client.bridge.resident_personal_inputs(limit=room):
                if record.scope == scope and record.sequence > self.last_sequences.get(record.action, 0):
                    self.pending.append(record)
                    self._attempt(record)
                    self.last_sequences[record.action] = record.sequence
                    if record.affects_health and record.action == "native-resident-personal-consumable":
                        self.last_vitals_use = record.sequence
        if self.task is None and self.pending and (record := self._next_report(time.monotonic())) is not None:
            self._running = record
            self.task = asyncio.create_task(self._send_with_backoff(client, record))
            self.task.add_done_callback(lambda _: client.bridge.wake_guest_update())
        return bool(self.pending)

    async def flush(self, client) -> None:
        """Send unfinished personal state before an intentional guest checkpoint."""
        if self.current_scope(client) is None or client.bridge.local_bridge is None:
            return
        try:
            async with asyncio.timeout(7):
                while True:
                    native = client.bridge.snapshot() or {}
                    pending = await self.poll(client, True)
                    if not pending and native.get("native_resident_consumable_waiting") is not True:
                        break
                    if self.task is None:
                        now = time.monotonic()
                        deadline = min((attempt.retry_at for attempt in self._attempts.values()
                                        if attempt.retry_at > now), default=now)
                        await asyncio.sleep(max(.02, min(.15, deadline - now)))
                    else:
                        await asyncio.shield(self.task)
        except TimeoutError as error:
            if self.pending:
                record = self.pending[0]
                client.control.event("native_personal_checkpoint_pending", action=record.action,
                                     sequence=record.sequence, reason=self._attempt(record).reason)
            raise party.RuleError("native_personal_inventory_checkpoint_pending") from error

    def can_project_health(self, frame) -> bool:
        if any(record.affects_health for record in self.pending):
            return False
        return (not self.health_after or isinstance(frame, dict) and type(frame.get("sequence")) is int
                and frame["sequence"] > self.health_after)

    async def _send_with_backoff(self, client, record: PersonalInput) -> bool:
        attempt = self._attempt(record)
        retry = await self._send(client, record)
        if not retry:
            return False
        now = time.monotonic()
        delay = (_PERSONAL_RETRY_DELAY if attempt.retry_at else record.first_retry_delay) if retry is True else retry
        if now - attempt.queued_at >= _PERSONAL_RECOVERY_SECONDS:
            if record.expires_unsubmitted == attempt.reason and not attempt.could_have_applied:
                client.control.event(f"{record.event}_retry_expired", sequence=record.sequence,
                                     operation_id=record.operation(client.bridge.input_namespace), reason=attempt.reason)
                return False
            if not attempt.deferred:
                client.control.event(f"{record.event}_recovery_deferred", sequence=record.sequence,
                                     operation_id=record.operation(client.bridge.input_namespace), reason=attempt.reason)
                attempt.deferred = True
            # Preserve the exact operation and any confirmed proof for recovery.
            # Room waits have a short host deadline and still need their next tick.
            if retry is True:
                delay = _PERSONAL_DEFERRED_RETRY_DELAY
        attempt.retry_at = now + delay
        return True

    async def _send(self, client, record: PersonalInput) -> bool | float:
        attempt = self._attempt(record)
        if self.current_scope(client) != record.scope:
            attempt.reason = "native_personal_scope_unavailable"
            return True
        attempt.waiting_for_template = False
        operation = record.operation(client.bridge.input_namespace)
        if attempt.projection is not None:
            return await self._finish(client, record, operation, attempt.projection, attempt)
        try:
            reply = await client.gameplay_action(record.action, operation, record.target)
        except OSError as error:
            attempt.reason = str(error)[:160] or "native_personal_reply_unavailable"
            attempt.could_have_applied = True
            return True
        except (RuntimeError, ValueError) as error:
            reason = str(error)
            attempt.reason = reason[:160]
            if reason == "native_weapon_contact_room_pending":
                # Retry at the network tick interval while the host's room wait is active.
                attempt.could_have_applied = True
                return _ROOM_CONTACT_RETRY_DELAY
            if reason in _RETRYABLE or (reason == "stock_guest_dig_equipment_changed"
                                        and self._waiting_for_equipment(client, record, attempt)):
                attempt.could_have_applied |= reason not in _UNSUBMITTED_RETRIES
                return True
            if reason == record.template_wait:
                attempt.template_attempts += 1
                if attempt.template_attempts < _QUEST_TEMPLATE_ATTEMPTS:
                    # The host definitively declined before changing the journal.
                    attempt.waiting_for_template = True
                    return True
            if record.affects_quest_journal:
                client.stock_quest_journal.applied = None
            if record.quest_activation and self.current_scope(client) == record.scope:
                client.stock_quest_journal.settle_activation(client, record.sequence, 0)
            client.control.event(f"{record.event}_rejected", sequence=record.sequence,
                                 operation_id=operation, reason=reason[:160])
            return False
        attempt.could_have_applied = True
        if self.current_scope(client) != record.scope:
            attempt.reason = "native_personal_scope_unavailable"
            return True
        proof = reply.get(record.result_key) if isinstance(reply, dict) else None
        if not record.verifies(proof, client.invite["character_id"], operation):
            if attempt.reason != "native_personal_receipt_invalid":
                client.control.event(f"{record.event}_receipt_invalid", sequence=record.sequence,
                                     operation_id=operation)
            attempt.reason = "native_personal_receipt_invalid"
            return True
        return await self._finish(client, record, operation, proof, attempt)

    async def _finish(self, client, record: PersonalInput, operation: str, proof: dict,
                      attempt: PersonalReportAttempt) -> bool:
        if project := getattr(record, "project", None):
            try:
                await project(client, proof)
            except (OSError, RuntimeError, ValueError) as error:
                # The host already confirmed this operation. Retry the local
                # projection in the same visit without another network request.
                attempt.projection = proof
                attempt.reason = str(error)[:160] or "native_personal_projection_unavailable"
                return True
            attempt.projection = None
            if self.current_scope(client) != record.scope:
                return True
        if record.affects_health:
            self.health_after = max(self.health_after, proof["health_after"])
        if record.journal_note:
            client.stock_quest_journal.expect_note(client, proof["note_revision"])
        if record.quest_activation:
            client.stock_quest_journal.settle_activation(client, record.sequence, proof["activation_revision"])
        client.control.event(f"{record.event}_relayed", sequence=record.sequence, operation_id=operation,
                             status=proof["status"])
        return False

"""Relay changes to a resident guest's own stock inventory slots."""

import asyncio
from collections import deque
import contextlib
from dataclasses import dataclass
import re
import time
import uuid

from . import native_guest_inventory, native_inventory, party
from .content_paths import named_actor
from .local_bridge import INPUT_LIMIT, LocalCommandNotSubmitted, LocalCommandReplyUnavailable, combat_command


ACTION = "native-resident-inventory-layout"
INPUT = ACTION.encode("ascii") + b"\t"
REPLY = ACTION + "-reply"
RESULT = "native_resident_inventory_layout"
MAX_DELTA_BYTES = 699
_RESIDENT_GUEST = "native_resident_guest_status"
_SEQUENCE = re.compile(r"[1-9][0-9]{0,15}")
_GUID = re.compile(r"(?:-|[0-9A-F]{32})")
_REFUSAL = re.compile(r"(?:native_inventory_layout_|mutation_unverified_)[a-z0-9_]{1,72}")
_ACCEPTED = {"applied", "already-applied"}
_RETRYABLE = {
    "game_connection_unavailable", "native_actions_busy", "guest_not_active",
    "native_inventory_layout_host_unavailable", "native_inventory_layout_owner_unavailable",
    "native_inventory_layout_owner", "native_inventory_layout_reply_unavailable",
    "native_guest_save_scope_changed",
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


@dataclass(frozen=True)
class LayoutInput:
    scope: tuple[str, str, str, str, str]
    sequence: int
    delta: str

    def operation(self, namespace: uuid.UUID) -> str:
        session, visit, save_scope, _, pawn = self.scope
        return uuid.uuid5(namespace, f"{session}:{visit}:{save_scope}:{pawn}:inventory-layout:{self.sequence}").hex

    @property
    def target(self) -> str:
        return f"{self.scope[0]}@{self.scope[1]}@{self.sequence}@{self.delta}"


def parse_input(record: bytes) -> LayoutInput | None:
    if len(record) > INPUT_LIMIT or not record.startswith(INPUT):
        return None
    try:
        fields = record.decode("ascii").split("\t")
    except UnicodeError:
        return None
    if len(fields) != 8:
        return None
    _, session, visit, save_scope, area, pawn, sequence, delta = fields
    if (all(_token(value) for value in (session, visit, save_scope)) and len(pawn) <= 512
            and named_actor(area, pawn, "Player_FP_C") and (index := _sequence(sequence)) and valid_delta(delta)):
        return LayoutInput((session, visit, save_scope, area, pawn), index, delta)
    return None


def parse_target(target: str | None) -> tuple[str, str, int, str]:
    fields = target.split("@") if isinstance(target, str) and len(target) <= MAX_DELTA_BYTES + 83 else ()
    if (len(fields) != 4 or not _token(fields[0]) or not _token(fields[1])
            or not (index := _sequence(fields[2])) or not valid_delta(fields[3])):
        raise party.RuleError("native_inventory_layout_invalid_request")
    return fields[0], fields[1], index, fields[3]


def parse_reply(raw: str, fields: tuple[str, ...]) -> dict:
    row = raw[:-1].split("\t") if len(raw) <= 1024 and raw.endswith("\n") and raw.isascii() else ()
    if len(row) != 8 or len(fields) != 6:
        raise RuntimeError("The native inventory layout receipt was malformed")
    tag, version, nonce, area, pawn, character, bound_operation, status = row
    if ((tag, version, nonce, pawn, character, bound_operation) != (
            REPLY, "1", fields[0], fields[2], fields[3], fields[5])
            or len(pawn) > 512 or status in _ACCEPTED and not named_actor(area, pawn, "Player_FP_C")
            or status not in _ACCEPTED and not _REFUSAL.fullmatch(status)):
        raise RuntimeError("The native inventory layout receipt did not match the request")
    return {"map": area, "pawn": pawn, "character": character, "status": status}


class HostLayouts:
    """Verify the admitted visitor and retain only their latest settled layout receipt."""

    def __init__(self):
        self.completed = {}

    async def apply(self, host, bridge, guest_id: str, character: str, operation: str, target: str | None) -> dict:
        if not isinstance(operation, str) or not _token(operation):
            raise party.RuleError("invalid_operation_id")
        session, epoch, sequence, delta = parse_target(target)
        view = native_guest_inventory.HostSnapshots.visit
        visit = view(host, guest_id, character, session, epoch)
        if (not host.resident_native_host or bridge.local_bridge is None or visit is None
                or time.monotonic() - host.last_seen > 3 or host.party.get("wipe")):
            raise party.RuleError("native_inventory_layout_host_unavailable")
        if prior := self.completed.get(character):
            prior_visit, prior_sequence, prior_operation, prior_delta, result = prior
            if prior_visit == visit and sequence <= prior_sequence:
                if (sequence, operation, delta) == (prior_sequence, prior_operation, prior_delta):
                    return result
                raise party.RuleError("native_inventory_layout_sequence_conflict")

        retained = await native_inventory.retain_guest_save(host, bridge, character, visit.pawn)
        if not retained or view(host, guest_id, character, session, epoch) != visit:
            raise party.RuleError("native_inventory_layout_host_unavailable")
        host.native_checkpoint_unsafe = True
        try:
            try:
                receipt = await combat_command(bridge, (ACTION, visit.pawn, character, delta), operation, timeout=3)
            except (LocalCommandNotSubmitted, LocalCommandReplyUnavailable) as error:
                host.native_checkpoint_unsafe = False
                raise party.RuleError("native_inventory_layout_reply_unavailable") from error
            status = receipt.get("status")
            if status not in _ACCEPTED:
                if isinstance(status, str) and status.startswith("native_inventory_layout_"):
                    host.native_checkpoint_unsafe = False
                raise party.RuleError(status or "native_inventory_layout_reply_unavailable")
            if (receipt.get("map"), receipt.get("pawn"), receipt.get("character")) != (
                    visit.area, visit.pawn, character):
                raise RuntimeError("The native inventory layout receipt did not match the admitted guest")
            host.native_checkpoint_unsafe = False
            result = {RESULT: {
                "session": session, "visit": epoch, "map": visit.area, "character": character,
                "sequence": sequence, "operation_id": operation, "delta": delta, "status": status,
            }}
            for departed in self.completed.keys() - host.guest_lease_ids().keys():
                self.completed.pop(departed)
            self.completed[character] = visit, sequence, operation, delta, result
            return result
        finally:
            if host.native_checkpoint_unsafe:
                host.stopping = True


class GuestLayouts:
    """Send stock slot edits in order while input and snapshots continue independently."""

    def __init__(self):
        self.scope = None
        self.pending = deque()
        self.task = None
        self.last_sequence = 0
        self.next_retry = 0.0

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
            self.task = None
        self.pending.clear()
        self.scope = None
        self.last_sequence = 0
        self.next_retry = 0.0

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
            if retry:
                self.next_retry = time.monotonic() + .75
            else:
                self.pending.popleft()
                self.next_retry = 0.0
        if not self.pending:
            for record in client.bridge.resident_inventory_layouts():
                if record.scope == scope and record.sequence > self.last_sequence:
                    self.pending.append(record)
                    self.last_sequence = record.sequence
        if self.task is None and self.pending and time.monotonic() >= self.next_retry:
            self.task = asyncio.create_task(self._send(client, self.pending[0]))
            self.task.add_done_callback(lambda _: client.bridge.wake_guest_update())
        return bool(self.pending)

    async def flush(self, client) -> None:
        """Send unfinished personal state before an intentional guest checkpoint."""
        if self.current_scope(client) is None or client.bridge.local_bridge is None:
            return
        try:
            async with asyncio.timeout(7):
                while await self.poll(client, True):
                    if self.task is None:
                        await asyncio.sleep(max(.01, self.next_retry - time.monotonic()))
                    else:
                        await asyncio.shield(self.task)
        except TimeoutError as error:
            raise party.RuleError("native_inventory_layout_checkpoint_pending") from error

    @staticmethod
    async def _send(client, record: LayoutInput) -> bool:
        if GuestLayouts.current_scope(client) != record.scope:
            return True
        operation = record.operation(client.bridge.input_namespace)
        try:
            reply = await client.gameplay_action(ACTION, operation, record.target)
        except OSError:
            return True
        except (RuntimeError, ValueError) as error:
            if str(error) in _RETRYABLE:
                return True
            client.control.event("native_inventory_layout_rejected", sequence=record.sequence,
                                 operation_id=operation, reason=str(error)[:160])
            return False
        if GuestLayouts.current_scope(client) != record.scope:
            return True
        session, visit, _, area, _ = record.scope
        proof = reply.get(RESULT, {})
        if (not isinstance(proof, dict) or (proof.get("session"), proof.get("visit"), proof.get("map"),
                proof.get("character"), proof.get("sequence"), proof.get("delta"), proof.get("operation_id")) != (
                    session, visit, area, client.invite["character_id"], record.sequence, record.delta, operation)
                or proof.get("status") not in _ACCEPTED):
            client.control.event("native_inventory_layout_receipt_invalid", sequence=record.sequence,
                                 operation_id=operation)
            return True
        client.control.event("native_inventory_layout_relayed", sequence=record.sequence, operation_id=operation,
                             status=proof["status"])
        return False

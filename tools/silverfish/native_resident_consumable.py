"""Settle a stock personal consumable already used by a resident guest."""

import re
import time

from . import native_guest_consumable, native_guest_inventory, native_inventory, native_inventory_layout, party
from .content_paths import named_actor
from .local_bridge import LocalCommandNotSubmitted, LocalCommandReplyUnavailable, combat_command


ACTION = "native-resident-personal-consumable"
INPUT = ACTION.encode("ascii") + b"\t"
REPLY = ACTION + "-reply"
RESULT = "native_resident_personal_consumable"
MAX_BODY = 512
_STATUS_SEQUENCE = re.compile(r"0|[1-9][0-9]{0,15}")
_REFUSAL = re.compile(r"(?:native_personal_consumable_|mutation_unverified_)[a-z0-9_]{1,72}")


class ConsumableReceiptError(RuntimeError):
    """A claimed local command did not return the exact verified receipt."""


class ConsumableInput(native_inventory_layout.PersonalInput):
    action = ACTION
    result_key = RESULT
    body_key = "consumable"
    affects_health = True

    def verifies(self, proof, character, operation) -> bool:
        return (super().verifies(proof, character, operation)
                and type(proof.get("health_after")) is int and 0 < proof["health_after"] < 2**53)


def parse_body(body: str) -> tuple[str, str, int]:
    if not isinstance(body, str) or not 0 < len(body) <= MAX_BODY or not body.isascii():
        raise ValueError("Invalid resident personal consumable")
    guid, item_class, quantity, effects = body.split("|")
    before = native_guest_consumable._personal_identity(guid, item_class, quantity, allow_stock=True)
    values = effects.split(",")
    if len(values) != len(native_guest_consumable.PERSONAL_VITALS):
        raise ValueError("Invalid resident personal consumable vitals")
    native_guest_consumable._personal_values(values, delta=True)
    return guid, item_class, before


def parse_input(record: bytes) -> ConsumableInput | None:
    if parts := native_inventory_layout.scoped_input(record, INPUT):
        try:
            parse_body(parts[2])
        except ValueError:
            return None
        return ConsumableInput(*parts)
    return None


def parse_reply(raw: str, fields: tuple[str, ...]) -> dict:
    row = raw[:-1].split("\t") if len(raw) <= 1024 and raw.endswith("\n") and raw.isascii() else ()
    if len(row) != 9 or len(fields) != 6:
        raise ConsumableReceiptError("The native personal consumable receipt was malformed")
    tag, version, nonce, area, pawn, character, operation, status, raw_sequence = row
    if ((tag, version, nonce, pawn, character, operation) != (REPLY, "1", fields[0], fields[2], fields[3], fields[5])
            or len(pawn) > 512 or not _STATUS_SEQUENCE.fullmatch(raw_sequence)
            or not (0 <= (sequence := int(raw_sequence)) < 2**53)
            or status in native_inventory_layout.ACCEPTED and (not sequence or not named_actor(area, pawn, "Player_FP_C"))
            or status not in native_inventory_layout.ACCEPTED and not _REFUSAL.fullmatch(status)):
        raise ConsumableReceiptError("The native personal consumable receipt did not match the request")
    return {"map": area, "pawn": pawn, "character": character, "status": status, "health_after": sequence}


class HostConsumables:
    """Retain and verify only the admitted guest's exact typed save before settlement."""

    def __init__(self):
        self.completed = {}

    async def apply(self, host, bridge, guest_id: str, character: str, operation: str, target: str | None) -> dict:
        if not isinstance(operation, str) or not party.REQUEST_ID.fullmatch(operation) or operation == "0" * 32:
            raise party.RuleError("invalid_operation_id")
        parts = native_inventory_layout.scoped_target(target, MAX_BODY)
        if parts is None:
            raise party.RuleError("native_personal_consumable_invalid_request")
        session, epoch, sequence, body = parts
        try:
            guid, item_class, before = parse_body(body)
        except ValueError as error:
            raise party.RuleError("native_personal_consumable_invalid_request") from error

        lookup_visit = native_guest_inventory.HostSnapshots.visit
        visit = lookup_visit(host, guest_id, character, session, epoch)
        if (not host.resident_native_host or bridge.local_bridge is None or visit is None
                or time.monotonic() - host.last_seen > 3 or host.party.get("wipe")):
            raise party.RuleError("native_personal_consumable_host_unavailable")
        if prior := self.completed.get(character):
            prior_visit, prior_sequence, prior_operation, prior_body, result = prior
            if prior_visit == visit and sequence <= prior_sequence:
                if (sequence, operation, body) == (prior_sequence, prior_operation, prior_body):
                    return result
                raise party.RuleError("native_personal_consumable_sequence_conflict")

        player = host.party["players"].get(character)
        if not player or player.get("downed") or character in host.party["pending_spawns"]:
            raise party.RuleError("native_personal_consumable_player_unavailable")
        if (not await native_inventory.retain_guest_save(host, bridge, character, visit.pawn)
                or lookup_visit(host, guest_id, character, session, epoch) != visit):
            raise party.RuleError("native_personal_consumable_host_unavailable")

        async def read_settlement():
            receipt = await combat_command(bridge, (ACTION, visit.pawn, character, body), operation, timeout=3)
            if (receipt.get("status") in native_inventory_layout.ACCEPTED
                    and (receipt.get("map"), receipt.get("pawn"), receipt.get("character")) != (
                        visit.area, visit.pawn, character)):
                raise ConsumableReceiptError("The native personal consumable receipt did not match the admitted guest")
            return receipt

        host.native_checkpoint_unsafe = True
        try:
            try:
                try:
                    receipt = await read_settlement()
                except ConsumableReceiptError as error:
                    host.control.event("native_personal_consumable_receipt_retry", character_id=character,
                                       operation_id=operation, reason=str(error))
                    receipt = await read_settlement()
            except (LocalCommandNotSubmitted, LocalCommandReplyUnavailable) as error:
                host.native_checkpoint_unsafe = False
                raise party.RuleError("native_personal_consumable_reply_unavailable") from error
            status = receipt.get("status")
            if status not in native_inventory_layout.ACCEPTED:
                if isinstance(status, str) and status.startswith("native_personal_consumable_"):
                    host.native_checkpoint_unsafe = False
                raise party.RuleError(status or "native_personal_consumable_reply_unavailable")
            if before == 1:
                player.get("native_inventory", {}).pop(guid, None)
                host.native_pickup.forget_committed_row(character, guid)
            host.native_checkpoint_unsafe = False
        except (RuntimeError, ValueError) as error:
            if host.native_checkpoint_unsafe:
                host.control.event("native_personal_consumable_settlement_unverified", character_id=character,
                                   operation_id=operation, reason=str(error)[:160])
            raise
        finally:
            if host.native_checkpoint_unsafe:
                host.stopping = True

        result = {RESULT: {
            "session": session, "visit": epoch, "map": visit.area, "character": character,
            "sequence": sequence, "operation_id": operation, "consumable": body, "status": status,
            "health_after": receipt["health_after"],
        }}
        for departed in self.completed.keys() - host.guest_lease_ids().keys():
            self.completed.pop(departed)
        self.completed[character] = visit, sequence, operation, body, result
        host.control.event("native_personal_consumable_accepted", character_id=character, operation_id=operation,
                           item_class=item_class, guid=guid, quantity=before - 1)
        return result

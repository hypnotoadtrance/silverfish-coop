"""Relay the resident guest's stock timed passive effects to its detached save."""

from collections import OrderedDict
import re
import time

from . import native_guest_inventory, native_inventory_layout, party
from .content_paths import named_actor
from .local_bridge import LocalCommandNotSubmitted, LocalCommandReplyUnavailable, combat_command


ACTION = "native-resident-passive-tick"
INPUT = ACTION.encode("ascii") + b"\t"
RESULT = "native_resident_passive_tick"
MAX_BODY = 64
_INTEGER = re.compile(r"0|-?[1-9][0-9]{0,9}", re.ASCII)
_REFUSAL = re.compile(r"(?:native_passive_tick_|mutation_unverified_passive_tick_)[a-z0-9_]{1,64}")


class PassiveReceiptError(RuntimeError):
    """A claimed local command did not return the exact passive tick receipt."""


class PassiveInput(native_inventory_layout.PersonalInput):
    action = ACTION
    result_key = RESULT
    body_key = "tick"
    affects_health = True

    def verifies(self, proof, character, operation) -> bool:
        return (super().verifies(proof, character, operation) and type(proof.get("health_after")) is int
                and 0 < proof["health_after"] < 2**53)


def valid_body(body: str) -> bool:
    if not isinstance(body, str) or not 0 < len(body) <= MAX_BODY:
        return False
    fields = body.split(",")
    if len(fields) != 7 or not all(_INTEGER.fullmatch(part) for part in fields):
        return False
    before, after, intox_before, intox_after, fatigue_before, fatigue_after, severe = map(int, fields)
    illness = min(max(before, 0), 120)
    return (-2**31 <= before < 2**31 and after in (illness, illness - 1)
            and 0 <= intox_before <= 100 and intox_after == max(0, intox_before - 1)
            and 0 <= fatigue_before <= 100
            and (fatigue_after == fatigue_before or fatigue_before < 15 and fatigue_after == 15)
            and severe in (0, 1) and (not severe or illness >= 100)
            and (severe or (before, intox_before, fatigue_before) != (after, intox_after, fatigue_after)))


def parse_input(record: bytes) -> PassiveInput | None:
    parts = native_inventory_layout.scoped_input(record, INPUT)
    return PassiveInput(*parts) if parts and valid_body(parts[2]) else None


def parse_reply(raw: str, fields: tuple[str, ...]) -> dict:
    row = raw[:-1].split("\t") if len(raw) <= 1024 and raw.endswith("\n") and raw.isascii() else ()
    if len(row) != 9 or len(fields) != 6:
        raise PassiveReceiptError("The passive tick receipt was malformed")
    tag, version, nonce, area, pawn, character, operation, status, raw_sequence = row
    if ((tag, version, nonce, pawn, character, operation) != (ACTION + "-reply", "1", fields[0], fields[2], fields[3], fields[5])
            or len(pawn) > 512 or not raw_sequence.isdecimal() or len(raw_sequence) > 16
            or not 0 <= (sequence := int(raw_sequence)) < 2**53
            or status in native_inventory_layout.ACCEPTED and (not sequence or not named_actor(area, pawn, "Player_FP_C"))
            or status not in native_inventory_layout.ACCEPTED and not _REFUSAL.fullmatch(status)):
        raise PassiveReceiptError("The passive tick receipt did not match the request")
    return {"map": area, "pawn": pawn, "character": character, "status": status, "health_after": sequence}


class HostPassiveTicks:
    def __init__(self):
        self.completed = {}

    async def apply(self, host, bridge, guest_id: str, character: str, operation: str, target: str | None) -> dict:
        if not isinstance(operation, str) or not party.REQUEST_ID.fullmatch(operation) or operation == "0" * 32:
            raise party.RuleError("invalid_operation_id")
        parts = native_inventory_layout.scoped_target(target, MAX_BODY)
        if parts is None or not valid_body(parts[-1]):
            raise party.RuleError("native_passive_tick_invalid")
        session, epoch, sequence, body = parts
        lookup = native_guest_inventory.HostSnapshots.action_owner
        owner = lookup(host, guest_id, character, session, epoch)
        if (not host.resident_native_host or bridge.local_bridge is None or owner is None
                or time.monotonic() - host.last_seen > 3 or host.party.get("wipe")):
            raise party.RuleError("native_passive_tick_host_unavailable")

        visit = owner[0]
        previous_owner, receipts = self.completed.get(character, (None, None))
        if previous_owner != owner:
            receipts = OrderedDict()
            self.completed[character] = owner, receipts
        if sequence in receipts:
            request, result = receipts[sequence]
            if request == (operation, body):
                return result
            raise party.RuleError("native_passive_tick_sequence_conflict")
        if receipts and sequence <= next(reversed(receipts)):
            raise party.RuleError("native_passive_tick_sequence_expired")
        player = host.party["players"].get(character)
        if not player or player.get("downed"):
            raise party.RuleError("native_passive_tick_inactive")

        try:
            reply = await combat_command(bridge, (ACTION, visit.pawn, character, body), operation, timeout=3)
        except (LocalCommandNotSubmitted, LocalCommandReplyUnavailable, PassiveReceiptError):
            raise party.RuleError("native_passive_tick_reply_unavailable") from None
        if lookup(host, guest_id, character, session, epoch) != owner:
            raise party.RuleError("native_passive_tick_host_unavailable")
        status = reply["status"]
        if status not in native_inventory_layout.ACCEPTED:
            raise party.RuleError(status)
        if (reply["map"], reply["pawn"], reply["character"]) != (visit.area, visit.pawn, character):
            raise party.RuleError("native_passive_tick_reply_unavailable")

        result = {RESULT: {"session": session, "visit": epoch, "map": visit.area, "character": character,
                          "sequence": sequence, "operation_id": operation, "status": status, "tick": body,
                          "health_after": reply["health_after"]}}
        receipts[sequence] = (operation, body), result
        if len(receipts) > 16:
            receipts.popitem(last=False)
        for departed in self.completed.keys() - host.guest_lease_ids().keys():
            self.completed.pop(departed)
        return result

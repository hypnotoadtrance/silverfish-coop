"""Settle stock personal item use already completed by a resident guest."""

from collections import OrderedDict
from hashlib import sha256
import re
import time

from . import native_guest_consumable, native_guest_inventory, native_inventory, native_inventory_layout, party
from .content_paths import item_class_name, named_actor
from .local_bridge import (
    RESIDENT_ITEM_USE_INPUT_LIMIT, LocalCommandNotSubmitted, LocalCommandReplyUnavailable, command_with_receipt,
)
from .native_gold import valid_guid


ACTION = "native-resident-personal-consumable"
RECOVER = ACTION + "-recover"
LOCAL_COMMANDS = (ACTION, RECOVER)
INPUT = ACTION.encode("ascii") + b"\t"
REPLY = ACTION + "-reply"
RESULT = "native_resident_personal_consumable"
MAX_BODY = 8192
MAX_CONTAINER_BODY = 31_600
_CONTAINER_PREFIXES = ("kit|", "mail|")
_RECEIPTS_PER_VISIT = 64
_STATUS_SEQUENCE = re.compile(r"0|[1-9][0-9]{0,15}")
_REFUSAL = re.compile(r"(?:native_personal_consumable_|mutation_unverified_)[a-z0-9_]{1,96}")
_QUANTITY = re.compile(r"-1|0|[1-9][0-9]{0,9}")
_HEX_ROW = re.compile(r"(?:[0-9A-F]{2}){1,1800}")
_EFFECT_NAME = re.compile(r"(?:[0-9A-F]{2}){1,256}")
_EFFECT_TICKS = re.compile(r"-1|0|[1-9][0-9]{0,18}")


class ConsumableInput(native_inventory_layout.PersonalInput):
    action = ACTION
    result_key = RESULT
    body_key = "consumable"
    affects_health = True

    def verifies(self, proof, character, operation) -> bool:
        return (super().verifies(proof, character, operation)
                and type(proof.get("health_after")) is int and 0 < proof["health_after"] < 2**53)


class ContainerInput(ConsumableInput):
    affects_health = False

    @property
    def event(self) -> str:
        return "native_container_item_use"

    def verifies(self, proof, character, operation) -> bool:
        return (isinstance(proof, dict) and proof.get("container_sha256") == _digest(self.body)
                and native_inventory_layout.PersonalInput.verifies(
                    self, {**proof, self.body_key: self.body}, character, operation))


def _digest(body: str) -> str:
    return sha256(body.encode("ascii")).hexdigest()


def _quantity(text: str) -> int:
    if not _QUANTITY.fullmatch(text) or not -1 <= int(text) < 2**31:
        raise ValueError("Invalid stock container row quantity")
    return int(text)


def parse_container(body: str) -> tuple[str, str, int, tuple[str, ...]]:
    if not isinstance(body, str) or not 0 < len(body) <= MAX_CONTAINER_BODY or not body.isascii():
        raise ValueError("Invalid stock container use")
    kind, source, item_class, previous, output = body.split("|")
    if not valid_guid(source) or not item_class_name(item_class, 512):
        raise ValueError("Invalid stock container source")
    before = _quantity(previous)
    if before > 1:
        raise ValueError("Invalid stock container source count")
    if kind == "mail":
        # The game thread qualifies the exact inventory class and its inherited stock function.
        if output != "-":
            raise ValueError("Invalid shared mail package result")
        return source, item_class, before, ()
    rows = output.split(";")
    if kind != "kit" or not 1 <= len(rows) <= 8:
        raise ValueError("Invalid stock container output")
    seen = {source}
    merged = []
    for row in rows:
        guid, result_class, previous, current, typed = row.split(",")
        after = _quantity(current)
        if (not valid_guid(guid) or guid in seen or not item_class_name(result_class, 512)
                or not _HEX_ROW.fullmatch(typed)):
            raise ValueError("Invalid stock container output")
        if previous != "-":
            if not 0 <= _quantity(previous) < after:
                raise ValueError("Invalid stock container stack increase")
            merged.append(guid)
        seen.add(guid)
    return source, item_class, before, tuple(merged)


def _timed_effects(text: str) -> None:
    origin, tagged, changes = text.partition("~")
    if tagged:
        if not _EFFECT_TICKS.fullmatch(origin) or not 0 <= int(origin) < 2**63:
            raise ValueError("Invalid timed effect clock")
        text = changes
    effects = text.split(";")
    if not 1 <= len(effects) <= 12:
        raise ValueError("Invalid timed effect count")
    names = set()
    for effect in effects:
        encoded, _, raw_expiry = effect.partition(":")
        if not _EFFECT_NAME.fullmatch(encoded) or not _EFFECT_TICKS.fullmatch(raw_expiry) or int(raw_expiry) >= 2**63:
            raise ValueError("Invalid timed effect change")
        raw_name = bytes.fromhex(encoded)
        name = raw_name.decode("utf-8").lower()
        if name == "none" or name in names or any(byte < 32 or byte == 127 for byte in raw_name):
            raise ValueError("Invalid timed effect name")
        names.add(name)


def parse_body(body: str) -> tuple[str, str, int]:
    if not isinstance(body, str) or not 0 < len(body) <= MAX_BODY or not body.isascii():
        raise ValueError("Invalid resident personal consumable")
    guid, item_class, quantity, effects, *timed = body.split("|")
    if timed:
        if len(timed) != 1:
            raise ValueError("Invalid timed effects payload")
        _timed_effects(timed[0])
    before = native_guest_consumable._personal_identity(guid, item_class, quantity, allow_stock=True)
    values = effects.split(",")
    if len(values) != len(native_guest_consumable.PERSONAL_VITALS):
        raise ValueError("Invalid resident personal consumable vitals")
    native_guest_consumable._personal_values(values, delta=True)
    return guid, item_class, before


def parse_input(record: bytes) -> ConsumableInput | None:
    if parts := native_inventory_layout.scoped_input(record, INPUT, record_limit=RESIDENT_ITEM_USE_INPUT_LIMIT):
        try:
            if parts[2].startswith(_CONTAINER_PREFIXES):
                parse_container(parts[2])
                return ContainerInput(*parts)
            parse_body(parts[2])
        except ValueError:
            return None
        return ConsumableInput(*parts)
    return None


def parse_reply(raw: str, fields: tuple[str, ...]) -> dict:
    row = raw[:-1].split("\t") if len(raw) <= 1024 and raw.endswith("\n") and raw.isascii() else ()
    if len(row) != 9 or len(fields) != 6:
        raise LocalCommandReplyUnavailable("The native personal consumable receipt was malformed")
    tag, version, nonce, area, pawn, character, operation, status, raw_sequence = row
    if ((tag, version, nonce, pawn, character, operation) != (REPLY, "1", fields[0], fields[2], fields[3], fields[5])
            or len(pawn) > 512 or not _STATUS_SEQUENCE.fullmatch(raw_sequence)
            or not (0 <= (sequence := int(raw_sequence)) < 2**53)
            or status in native_inventory_layout.ACCEPTED and (not sequence or not named_actor(area, pawn, "Player_FP_C"))
            or status not in native_inventory_layout.ACCEPTED and not _REFUSAL.fullmatch(status)):
        raise LocalCommandReplyUnavailable("The native personal consumable receipt did not match the request")
    return {"map": area, "pawn": pawn, "character": character, "status": status, "health_after": sequence}


class HostConsumables:
    """Retain and verify only the admitted guest's exact typed save before settlement."""

    def __init__(self):
        self.completed = {}
        self.quarantined = {}

    async def apply(self, host, bridge, guest_id: str, character: str, operation: str, target: str | None) -> dict:
        if not isinstance(operation, str) or not party.REQUEST_ID.fullmatch(operation) or operation == "0" * 32:
            raise party.RuleError("invalid_operation_id")
        parts = native_inventory_layout.scoped_target(target, MAX_CONTAINER_BODY)
        if parts is None:
            raise party.RuleError("native_personal_consumable_invalid_request")
        session, epoch, sequence, body = parts
        container = body.startswith(_CONTAINER_PREFIXES)
        try:
            if container:
                guid, item_class, before, merged = parse_container(body)
            else:
                guid, item_class, before = parse_body(body)
                merged = ()
        except ValueError as error:
            raise party.RuleError("native_personal_consumable_invalid_request") from error

        lookup = native_guest_inventory.HostSnapshots.action_owner
        owner = lookup(host, guest_id, character, session, epoch)
        if (not host.resident_native_host or bridge.local_bridge is None or owner is None
                or time.monotonic() - host.last_seen > 3 or host.party.get("wipe")):
            raise party.RuleError("native_personal_consumable_host_unavailable")
        visit = owner[0]
        previous_owner, receipts = self.completed.get(character, (None, None))
        if previous_owner != owner:
            receipts = OrderedDict()
            self.completed[character] = owner, receipts
        if sequence in receipts:
            fingerprint, result = receipts[sequence]
            if fingerprint == (operation, body):
                return result
            raise party.RuleError("native_personal_consumable_sequence_conflict")
        if receipts and sequence < next(reversed(receipts)):
            raise party.RuleError("native_personal_consumable_sequence_expired")
        if self.quarantined.get(character) == owner:
            raise party.RuleError("native_personal_consumable_verification_required")

        player = host.party["players"].get(character)
        if not player or player.get("downed"):
            raise party.RuleError("native_personal_consumable_player_unavailable")
        if (character in host.party["pending_spawns"]
                or not await native_inventory.try_retain_guest_save(host, bridge, character, visit.pawn)
                or lookup(host, guest_id, character, session, epoch) != owner):
            raise party.RuleError("native_personal_consumable_host_unavailable")

        arguments = (visit.pawn, character, body, f"op:{operation}")
        try:
            receipt = await command_with_receipt(bridge, (ACTION, *arguments), (RECOVER, *arguments), timeout=.75)
        except (TimeoutError, LocalCommandNotSubmitted, LocalCommandReplyUnavailable) as error:
            raise party.RuleError("native_personal_consumable_reply_unavailable") from error
        if (lookup(host, guest_id, character, session, epoch) != owner
                or receipt.get("status") in native_inventory_layout.ACCEPTED
                and (receipt["map"], receipt["pawn"], receipt["character"]) != (visit.area, visit.pawn, character)):
            raise party.RuleError("native_personal_consumable_host_unavailable")
        status = receipt.get("status")
        if status not in native_inventory_layout.ACCEPTED:
            if isinstance(status, str) and status.startswith("mutation_unverified_"):
                self.quarantine(host, owner, operation, status)
            raise party.RuleError(status or "native_personal_consumable_reply_unavailable")
        settled_rows = (guid, *merged) if container or before == 1 else ()
        for settled in settled_rows:
            player.get("native_inventory", {}).pop(settled, None)
            host.native_pickup.forget_committed_row(character, settled)

        proof = {"container_sha256": _digest(body)} if container else {
            "consumable": body, "health_after": receipt["health_after"],
        }
        result = {RESULT: {
            "session": session, "visit": epoch, "map": visit.area, "character": character,
            "sequence": sequence, "operation_id": operation, "status": status, **proof,
        }}
        for departed in (self.completed.keys() | self.quarantined.keys()) - host.guest_lease_ids().keys():
            self.completed.pop(departed, None)
            self.quarantined.pop(departed, None)
        receipts[sequence] = (operation, body), result
        if len(receipts) > _RECEIPTS_PER_VISIT:
            receipts.popitem(last=False)
        host.control.event("native_personal_consumable_accepted", character_id=character, operation_id=operation,
                           item_class=item_class, guid=guid, quantity=0 if container else before - 1)
        return result

    def quarantine(self, host, owner, operation, reason):
        visit = owner[0]
        self.quarantined[visit.character] = owner
        host.control.event("native_personal_consumable_settlement_unverified", character_id=visit.character,
                           operation_id=operation, reason=reason[:160])

"""Settle stock weapon outcomes already observed on a resident guest."""

import asyncio
from collections import OrderedDict
from contextlib import suppress
import re
import time
import uuid

from . import (native_anomaly_effects, native_guest_inventory, native_guest_melee, native_guest_weapon, native_host_dig_live,
               native_inventory, native_inventory_layout, party)
from .content_paths import actor_package, item_class_name, named_actor
from .local_bridge import LocalCommandNotSubmitted, LocalCommandReplyUnavailable, command_with_receipt
from .native_gold import valid_guid


SHOT = "native-resident-weapon-shot"
CONTACT = "native-resident-weapon-contact"
MELEE = "native-resident-melee-contact"
DIG = "native-resident-dig-contact"
RELOAD = "native-resident-weapon-reload-result"
ACTIONS = (SHOT, CONTACT, MELEE, DIG, RELOAD)
RECOVER_SUFFIX = "-recover"
PROP_ACK = "native-resident-weapon-prop-ack"
LOCAL_COMMANDS = (*ACTIONS, *(action + RECOVER_SUFFIX for action in ACTIONS), PROP_ACK)
INPUTS = tuple(action.encode("ascii") + b"\t" for action in ACTIONS)
MAX_BODY = 640
MAX_CONTACT_BODY = 768
# A maximum-size actor, component, and bone plus exact native double values.
MAX_MELEE_BODY = 1280
MAX_RELOAD_BODY = 4096
_BODY_LIMITS = {CONTACT: MAX_CONTACT_BODY, MELEE: MAX_MELEE_BODY, RELOAD: MAX_RELOAD_BODY}
_RELOAD_COUNT = re.compile(r"0|[1-9][0-9]{0,9}")
_MAX_RECEIPTS = 64
_REFUSAL_NOTICE_INTERVAL = 5.
_RECOVERY_WAIT = .125
# Let a short owner or receipt gap clear before retrying the same impact.
_FIRST_IMPACT_RETRY = .15
_REPLY_UNAVAILABLE = "native_weapon_shot_reply_unavailable"
_ROUNDS = re.compile(r"0|[1-9][0-9]{0,4}")
_POINT = re.compile(r"-?[0-9]{1,8}(?:\.[0-9]{1,8})?")
_BONE = re.compile(r"[ -~]{1,127}")
_MAX_PROJECTILES = 32
_DETONATION = "!blast"
_PROP = "!prop"
_MAX_PROPS_PER_PROJECTILE = 4
_MAX_PENDING_PROP_ACKS = 192
_PROP_EFFECT = re.compile(r"prop:([1-9][0-9]{0,4})")
_PELLET_ORDINAL = re.compile(r"#(?:0|[1-9][0-9]?)")
_PELLET_EFFECT = re.compile(rf"pellets:[dikx]{{1,{_MAX_PROJECTILES}}}")
_REFUSAL = re.compile(r"(?:native_weapon_(?:shot|contact|reload)_|native_melee_|reported_contact_|stock_guest_dig_|mutation_unverified_)[a-z0-9_]{1,88}")


class CombatInput(native_inventory_layout.PersonalInput):
    combat_lane = SHOT

    @property
    def combat_items(self) -> tuple[str, ...]:
        return (self.body.partition("|")[0],)


class ShotInput(CombatInput):
    action = SHOT
    result_key = "native_resident_weapon_shot"
    body_key = "shot"


class ContactInput(CombatInput):
    action = CONTACT
    result_key = "native_resident_weapon_contact"
    body_key = "contact"
    first_retry_delay = _FIRST_IMPACT_RETRY

    @property
    def combat_items(self) -> tuple[str, ...]:
        return (self.body.split("|", 2)[1],)

    def verifies(self, proof, character, operation):
        return super().verifies(proof, character, operation) and _contact_effect(self.body, proof.get("effect"))


class ProjectilePropInput(ContactInput):
    async def project(self, client, proof):
        _, reference = proof["effect"].split(":", 1)
        client.projectile_prop_acks.queue(self.scope, self.sequence, reference)


class GuestProjectilePropAcks:
    """Match predicted props to confirmed host replicas outside inventory report ordering."""

    def __init__(self):
        self.scope = None
        self.pending = OrderedDict()
        self.task = None

    async def close(self):
        task, self.task = self.task, None
        self.scope = None
        self.pending.clear()
        if task is not None:
            task.cancel()
            with suppress(asyncio.CancelledError):
                await task

    def queue(self, scope, sequence, reference):
        if scope != self.scope:
            self.scope = scope
            self.pending.clear()
        self.pending[sequence] = reference, 0.
        if len(self.pending) > _MAX_PENDING_PROP_ACKS:
            self.pending.popitem(last=False)

    async def sync(self, client, active):
        if self.task is not None and self.task.done():
            await self.task
            self.task = None
        if not active or not self.pending or client.bridge.local_bridge is None:
            return
        scope = native_inventory_layout.GuestPersonalActions.current_scope(client)
        if scope is None:
            return
        if scope != self.scope:
            await self.close()
            return
        if self.task is not None:
            return
        now = time.monotonic()
        due = next((sequence for sequence, (_, retry_at) in self.pending.items() if retry_at <= now), None)
        if due is None:
            return
        self.task = asyncio.create_task(self._acknowledge(client, scope, due, self.pending[due]))
        self.task.add_done_callback(lambda _: client.bridge.wake_guest_update())

    async def _acknowledge(self, client, scope, sequence, attempt):
        if self.scope != scope or native_inventory_layout.GuestPersonalActions.current_scope(client) != scope:
            return
        reference, _ = attempt
        try:
            await client.bridge.command(PROP_ACK, *scope[:2], str(sequence), reference,
                                        timeout=.18, update_status=False, skip_if_busy=True)
        except (OSError, RuntimeError, ValueError):
            if self.scope == scope and self.pending.get(sequence) is attempt:
                self.pending[sequence] = reference, time.monotonic() + .25
                self.pending.move_to_end(sequence)
        else:
            if self.scope == scope and self.pending.get(sequence) is attempt:
                del self.pending[sequence]


class MeleeContactInput(CombatInput):
    action = MELEE
    result_key = "native_resident_melee_contact"
    body_key = "contact"
    first_retry_delay = _FIRST_IMPACT_RETRY
    combat_lane = MELEE
    expires_unsubmitted = "native_melee_contact_owner_unavailable"

    def verifies(self, proof, character, operation):
        return super().verifies(proof, character, operation) and proof.get("effect") in ("hit", "defeated")


class DigInput(CombatInput):
    action = DIG
    result_key = "native_resident_dig_contact"
    body_key = "contact"
    first_retry_delay = _FIRST_IMPACT_RETRY
    combat_lane = DIG

    @property
    def required_equipment(self) -> str:
        return self.body.partition("|")[0]


class ReloadInput(CombatInput):
    action = RELOAD
    result_key = "native_resident_weapon_reload_result"
    body_key = "reload"

    @property
    def combat_items(self) -> tuple[str, ...]:
        fields = self.body.split("|")
        return (fields[0], *(row.partition(",")[0] for rows in fields[6:10:3]
                            for row in rows.split(";") if row != "-"))


def pending_inventory_combat(client, action: dict) -> bool:
    mode = action["mode"]
    if mode not in {"drop", "quick-drop", "equip", "unequip", "unload", "split", "merge"}:
        return False
    items = {action["guid"]}
    if mode in ("equip", "merge") and (destination := action.get("layout_preview")):
        items.add(destination)
    return pending_item_combat(client, items, removing=mode in ("drop", "quick-drop"))


def pending_item_combat(client, items, *, removing: bool) -> bool:
    if not items or not client.last_game.get("save_scope"):
        return False
    scope = native_inventory_layout.GuestPersonalActions.current_scope(client)
    if scope is None:
        return False
    if client.bridge.resident_personal_input_pending():
        # The native queue can still contain a report behind a full worker backlog.
        return True
    for report in client.guest_personal_actions.pending:
        if report.scope != scope:
            continue
        uses_item = (isinstance(report, (ShotInput, ReloadInput))
                     or removing and isinstance(report, (MeleeContactInput, DigInput)))
        if uses_item and any(guid in items for guid in report.combat_items):
            return True
    return False


async def wait_for_item_combat(client, visit, items, *, removing: bool, screen_current):
    """Hold an exact stock menu transfer while its earlier item reports settle."""
    while screen_current():
        if (client.stock_interaction_scope() == visit
                and not pending_item_combat(client, items, removing=removing)):
            return True
        await asyncio.sleep(.05)
    return False


_REPORT = {SHOT: ShotInput, CONTACT: ContactInput, MELEE: MeleeContactInput, DIG: DigInput, RELOAD: ReloadInput}


def parse_body(action: str, body: str, sequence: int) -> tuple:
    limit = _BODY_LIMITS.get(action, MAX_BODY)
    if not isinstance(body, str) or not 0 < len(body) <= limit or not body.isascii():
        raise ValueError("Invalid native stock shot report")
    if action == MELEE:
        guid, _, contact = body.partition("|")
        if not valid_guid(guid) or not native_guest_melee.contact_payload(contact, resident=True):
            raise ValueError("Invalid native stock melee contact")
        return guid, contact
    if action == DIG:
        guid, _, contact = body.partition("|")
        ground = native_host_dig_live.ground_contact(contact)
        if not valid_guid(guid) or ground is None:
            raise ValueError("Invalid native stock shovel contact")
        return guid, *ground
    if action == RELOAD:
        return _parse_reload(body)
    if action == SHOT:
        guid, before, after, *round_id = body.split("|")
        if round_id and (len(round_id) != 1 or not re.fullmatch(r"(?:[1-9]|1[0-7])", round_id[0])):
            raise ValueError("Invalid stock projectile index")
        if (not valid_guid(guid) or not all(_ROUNDS.fullmatch(value) for value in (before, after))
                or not 0 <= int(after) == int(before) - 1 <= 32_767):
            raise ValueError("Invalid stock magazine debit")
        return guid, int(before), int(after)
    if action != CONTACT:
        raise ValueError("Unknown native stock shot report")
    firing, guid, impacts = body.split("|", 2)
    shot = native_inventory_layout._sequence(firing)
    if not 0 < shot < sequence or not valid_guid(guid):
        raise ValueError("Invalid native projectile contact")
    if impacts.startswith(_DETONATION + "|"):
        return shot, guid, _DETONATION, *_parse_detonation(impacts)
    if impacts.startswith(_PROP + "|"):
        return shot, guid, _PROP, *_parse_projectile_prop(impacts)
    if not impacts.startswith("#"):
        return shot, guid, *_parse_contact_geometry(impacts)

    ordinals = set()
    contacts = []
    for row in impacts.split(";"):
        ordinal, separator, geometry = row.partition("|")
        if not separator or not _PELLET_ORDINAL.fullmatch(ordinal):
            raise ValueError("Invalid native pellet ordinal")
        index = int(ordinal[1:])
        if index >= _MAX_PROJECTILES:
            raise ValueError("Invalid native pellet ordinal")
        if index in ordinals:
            raise ValueError("Duplicate native pellet ordinal")
        ordinals.add(index)
        contacts.append((index, *_parse_contact_geometry(geometry)))
    return shot, guid, tuple(contacts)


def _parse_reload(body: str) -> tuple:
    fields = body.split("|")
    if len(fields) not in (7, 10):
        raise ValueError("Invalid stock reload result")
    guid, ammo, *details = fields
    counts, stacks, switch = details[:4], details[4], details[5:]
    if (not valid_guid(guid) or any(not _RELOAD_COUNT.fullmatch(value) for value in counts)
            or any(row.startswith(guid + ",") for row in stacks.split(";"))):
        raise ValueError("Invalid stock reload result")
    before, after, reserve_before, reserve_after = map(int, counts)
    if switch and before == after == 0:
        if stacks != "-" or reserve_before != reserve_after or reserve_before >= 2**31:
            raise ValueError("Invalid stock ammunition switch reserve")
    else:
        native_guest_weapon.reload_transfer(dict(transfer=f"same@{ammo}@{stacks}",
            before=before, after=after, reserve_before=reserve_before, reserve_after=reserve_after),
            reflected_ammo=True)
    if switch:
        previous, loaded, returned = switch
        # The native command verifies the exact row, caliber, and mounted class.
        if (before != 0 or not item_class_name(ammo, 512) or not item_class_name(previous, 512) or previous == ammo
                or not _RELOAD_COUNT.fullmatch(loaded) or int(loaded) > 4096):
            raise ValueError("Invalid previous ammunition")
        used = {guid, *(row.partition(",")[0] for row in stacks.split(";"))}
        _check_reload_credits(returned, int(loaded), used)
    return guid, ammo, before, after, reserve_before, reserve_after, stacks, *switch


def _check_reload_credits(returned: str, loaded: int, used: set[str]) -> None:
    if returned == "-" and loaded == 0:
        return
    rows = returned.split(";")
    if not 1 <= len(rows) <= 64:
        raise ValueError("Invalid returned ammunition count")
    total = 0
    for row in rows:
        guid, before, after, stock_row = row.split(",", 3)
        if (not valid_guid(guid) or guid in used
                or not all(_RELOAD_COUNT.fullmatch(value) for value in (before, after))):
            raise ValueError("Invalid returned ammunition stack")
        prior, current = int(before), int(after)
        if not prior < current < 2**31:
            raise ValueError("Invalid returned ammunition units")
        if prior:
            if stock_row != "-":
                raise ValueError("Invalid returned ammunition merge")
        elif not re.fullmatch(r"(?:[0-9A-F]{2}){2,1800}", stock_row):
            raise ValueError("Invalid returned stock row")
        total += current - prior
        used.add(guid)
    if total != loaded:
        raise ValueError("Returned ammunition does not match the old magazine")


def _contact_vectors(rows):
    values = []
    for vector, bounds in rows:
        fields = vector.split(",")
        if len(fields) != len(bounds) or any(not _POINT.fullmatch(value) for value in fields):
            raise ValueError("Invalid stock projectile vector")
        parsed = tuple(map(float, fields))
        if any(not minimum <= value <= limit for value, (minimum, limit) in zip(parsed, bounds, strict=True)):
            raise ValueError("Invalid stock projectile vector bounds")
        values.append(parsed)
    return values


def _parse_detonation(body: str) -> tuple:
    _, ordinal, cue, center, presentation, flags, radius, maximum = body.split("|")
    if (not _ROUNDS.fullmatch(ordinal) or int(ordinal) >= _MAX_PROJECTILES
            or cue not in native_anomaly_effects.PROJECTILE_CUES or flags not in "01234567" or len(flags) != 1):
        raise ValueError("Invalid stock projectile detonation")
    values = _contact_vectors((
        (center, ((-1e7, 1e7),) * 3),
        (presentation, ((0, 10), (0, 10), (0, 100000), (0, 100))),
        (radius, ((0, 100000),) * 11),
        (maximum, ((0, 100000),) * 11),
    ))
    if values[1][0] <= 0:
        raise ValueError("Invalid stock projectile effect scale")
    return int(ordinal), cue, values[0], values[1], int(flags), values[2], values[3]


def _parse_projectile_prop(body: str) -> tuple:
    _, ordinal, child, path, point, rotation, scale, velocity, spin, landed = body.split("|")
    if (not _ROUNDS.fullmatch(ordinal) or int(ordinal) >= _MAX_PROJECTILES
            or not _ROUNDS.fullmatch(child) or int(child) >= _MAX_PROPS_PER_PROJECTILE
            or not item_class_name(path) or landed not in ("0", "1")):
        raise ValueError("Invalid stock projectile prop")
    pose = _contact_vectors((
        (point, ((-1e7, 1e7),) * 3), (rotation, ((-360, 360),) * 3), (scale, ((.05, 8),) * 3),
        (velocity, ((-24000, 24000),) * 3), (spin, ((-24000, 24000),) * 3),
    ))
    return int(ordinal), int(child), path, *pose, landed == "1"


def _parse_contact_geometry(body: str) -> tuple:
    fields = body.split("|")
    if len(fields) not in (3, 4, 5):
        raise ValueError("Invalid native projectile contact")
    actor, location, velocity, *details = fields
    player = native_guest_melee.player_identity(actor)
    dynamic = actor.startswith(("npc:", "runtime:")) and native_guest_melee.contact_identity(actor, resident=True)
    if details:
        bone = details[0]
        missing_bone = bone == "-" and len(details) == 2
        valid_bone = _BONE.fullmatch(bone) and bone.lower() not in ("-", "none") and not any(ch in bone for ch in ";|@")
        if player or actor.startswith("runtime:") or not (missing_bone or valid_bone):
            raise ValueError("Invalid native projectile hit bone")
    if len(details) == 2:
        health = details[1].split(",")
        if (len(health) != 2 or not all(_POINT.fullmatch(value) for value in health)
                or not (0 < float(health[0]) <= 1e7 and -1e7 <= float(health[1]) < float(health[0]))
                or (float(health[1]) > 0 and not actor.startswith("npc:"))):
            raise ValueError("Invalid native NPC health change")
    point, motion = location.split(","), velocity.split(",")
    if ((actor_package(actor) is None and not (player or dynamic)) or len(point) != 3
            or len(motion) != 3 or not all(_POINT.fullmatch(value) and -1e7 <= float(value) <= 1e7
                                            for value in (*point, *motion))):
        raise ValueError("Invalid native projectile contact")
    return actor, tuple(map(float, point)), tuple(map(float, motion)), *details


def _contact_effect(body: str, effect: str) -> bool:
    geometry = body.split("|", 2)[-1]
    if geometry.startswith(_DETONATION + "|"):
        return effect == "detonated"
    if geometry.startswith(_PROP + "|"):
        match = _PROP_EFFECT.fullmatch(effect) if isinstance(effect, str) else None
        return match is not None and int(match[1]) <= 65535
    if not geometry.startswith("#"):
        return effect in ("damaged", "defeated", "impacted")
    return (isinstance(effect, str) and _PELLET_EFFECT.fullmatch(effect) is not None
            and len(effect) - len("pellets:") == geometry.count(";") + 1)


def parse_input(record: bytes) -> native_inventory_layout.PersonalInput | None:
    for action, prefix in zip(ACTIONS, INPUTS, strict=True):
        limit = _BODY_LIMITS[action] + 1024 if action in (MELEE, RELOAD) else native_inventory_layout.INPUT_LIMIT
        if fields := native_inventory_layout.scoped_input(record, prefix, record_limit=limit):
            try:
                report = parse_body(action, fields[2], fields[1])
            except ValueError:
                return None
            record = ProjectilePropInput if action == CONTACT and report[2] == _PROP else _REPORT[action]
            return record(*fields)
    return None


class ShotReceiptError(LocalCommandReplyUnavailable):
    """A dispatch reply did not identify the specific shot or contact."""


def parse_reply(raw: str, fields: tuple[str, ...]) -> dict:
    row = raw[:-1].split("\t") if len(raw) <= 1100 and raw.endswith("\n") and raw.isascii() else ()
    if len(fields) == 6 and fields[1] == PROP_ACK:
        if tuple(row) != (PROP_ACK + "-reply", "1", fields[0], *fields[2:], "accepted"):
            raise ShotReceiptError("The projectile prop acknowledgment did not match the guest visit")
        return {"status": "accepted"}
    if len(row) != 11 or len(fields) != 8:
        raise ShotReceiptError("Invalid native stock shot receipt")
    tag, schema, nonce, area, pawn, character, visit, sequence, operation, status, effect = row
    action = fields[1].removesuffix(RECOVER_SUFFIX)
    expected = action + "-reply", "1", fields[0], *fields[2:6], fields[7]
    accepted = status in native_inventory_layout.ACCEPTED
    if accepted and action == CONTACT:
        effect_matches = _contact_effect(fields[6], effect)
    elif accepted and action == MELEE:
        effect_matches = effect in ("hit", "defeated")
    else:
        effect_matches = effect == "-"
    if ((tag, schema, nonce, pawn, character, visit, sequence, operation) != expected
            or accepted and not named_actor(area, pawn, "Player_FP_C")
            or not accepted and not _REFUSAL.fullmatch(status) or not effect_matches):
        raise ShotReceiptError("Native stock shot receipt did not match the active operation")
    return dict(map=area, pawn=pawn, character=character, status=status, effect=effect)


class HostCombat:
    """Pair ordered ammo and impact reports with the authenticated guest visit."""

    def __init__(self):
        self.completed = {}
        self.melee_completed = {}
        self.dig_completed = {}
        self.quarantined = {}
        self.recoveries = {}
        self.refusal_notices = OrderedDict()

    def _note_refusal(self, host, character, visit, action, sequence, status):
        # Live resident control retains this bounded fault in memory until the
        # normal session status is saved. Transient reply/room retries are separate.
        if action not in (SHOT, CONTACT, MELEE) or status in {
            "native_weapon_contact_room_pending", _REPLY_UNAVAILABLE,
        } or not isinstance(status, str) or not _REFUSAL.fullmatch(status):
            return
        control = getattr(host, "control", None)
        if control is None:
            return
        now = time.monotonic()
        key = character, visit.area, action, status
        if now < self.refusal_notices.get(key, 0.):
            return
        self.refusal_notices[key] = now + _REFUSAL_NOTICE_INTERVAL
        self.refusal_notices.move_to_end(key)
        if len(self.refusal_notices) > _MAX_RECEIPTS:
            self.refusal_notices.popitem(last=False)
        control.event("native_combat_refused", retain_fault=True, character_id=character,
                      map=visit.area, action=action, sequence=sequence, reason=status)

    @staticmethod
    def _remember(receipts, sequence, fingerprint, result):
        receipts[sequence] = fingerprint, result
        if len(receipts) > _MAX_RECEIPTS:
            receipts.popitem(last=False)

    async def apply(self, host, bridge, guest_id, character, operation, target, action):
        parts = native_inventory_layout.scoped_target(target, _BODY_LIMITS.get(action, MAX_BODY))
        if (action not in ACTIONS or parts is None or not isinstance(operation, str)
                or not native_inventory_layout._token(operation)):
            raise party.RuleError("native_weapon_shot_invalid_report")
        session, epoch, sequence, body = parts
        try:
            parse_body(action, body, sequence)
        except ValueError as error:
            raise party.RuleError("native_weapon_shot_invalid_report") from error
        lookup = native_guest_inventory.HostSnapshots.action_owner
        owner = lookup(host, guest_id, character, session, epoch)
        if (not host.resident_native_host or not bridge.local_bridge or owner is None
                or time.monotonic() - host.last_seen > 3 or host.party.get("wipe")):
            raise party.RuleError("native_weapon_shot_owner_unavailable")
        visit, lease, runtime = owner
        # Authored targets can belong to a streamed sublevel. Native settlement
        # verifies the exact actor and its visible level against this visit's live world.
        player = host.party["players"].get(character)
        if player is None or action == DIG and player.get("downed") is not False:
            raise party.RuleError("native_weapon_shot_player_unavailable")
        if character in host.party["pending_spawns"]:
            raise party.RuleError("native_weapon_shot_owner_unavailable")

        # Contacts are ordered with their shots and reloads on the guest.
        record = _REPORT[action]
        lane = record.combat_lane
        history = {MELEE: self.melee_completed, DIG: self.dig_completed}.get(lane, self.completed)
        recorded_owner, receipts = history.get(character, (None, None))
        if recorded_owner != owner:
            receipts = OrderedDict()
            history[character] = owner, receipts
        fingerprint = action, operation, body
        if sequence in receipts:
            recorded_fingerprint, result = receipts[sequence]
            if recorded_fingerprint == fingerprint:
                if error := result.get("error"):
                    raise party.RuleError(error)
                return result
            raise party.RuleError("native_weapon_shot_sequence_conflict")
        if self.quarantined.get(character, {}).get(lane) == owner:
            raise party.RuleError("native_weapon_shot_verification_required")
        if receipts and sequence < next(reversed(receipts)):
            raise party.RuleError("native_weapon_shot_sequence_expired")
        recoveries = self.recoveries.get(character, {})
        pending = recoveries.get(lane)
        if pending and (pending[0] != owner or pending[1] < sequence):
            del recoveries[lane]
            pending = None
        if pending and pending[1] != sequence:
            raise party.RuleError("native_weapon_shot_sequence_expired")
        if pending and pending[2] != fingerprint:
            raise party.RuleError("native_weapon_shot_sequence_conflict")

        if (not await native_inventory.try_retain_guest_save(host, bridge, character, visit.pawn)
                or lookup(host, guest_id, character, session, epoch) != owner):
            raise party.RuleError("native_weapon_shot_owner_unavailable")

        # Native combat uses this field to group the shot and its contacts. A
        # replacement game can restart the counter in the same campaign visit.
        receipt_scope = uuid.uuid5(uuid.UUID(epoch), f"{lease}:{runtime}").hex if runtime else epoch
        arguments = (visit.pawn, character, receipt_scope, str(sequence), body, f"op:{operation}")
        read = (action + RECOVER_SUFFIX, *arguments)
        nonce = pending[3] if pending else uuid.uuid4().hex
        try:
            if pending:
                receipt = await bridge.command(*read, timeout=_RECOVERY_WAIT, command_id=nonce, update_status=False)
            else:
                receipt = await command_with_receipt(
                    bridge, (action, *arguments), read, timeout=.75, command_id=nonce, read_timeout=_RECOVERY_WAIT)
        except LocalCommandNotSubmitted as error:
            raise party.RuleError(_REPLY_UNAVAILABLE) from error
        except (TimeoutError, LocalCommandReplyUnavailable) as error:
            # Later retries can read the same native outcome while the other
            # guests continue using the shared host command lane.
            self.recoveries.setdefault(character, {})[lane] = owner, sequence, fingerprint, nonce
            raise party.RuleError(_REPLY_UNAVAILABLE) from error
        if (lookup(host, guest_id, character, session, epoch) != owner
                or receipt.get("status") in native_inventory_layout.ACCEPTED
                and (receipt["map"], receipt["pawn"], receipt["character"]) != (visit.area, visit.pawn, character)):
            raise party.RuleError("native_weapon_shot_owner_unavailable")
        status = receipt.get("status")
        if status == _REPLY_UNAVAILABLE and not pending:
            self.recoveries.setdefault(character, {})[lane] = owner, sequence, fingerprint, nonce
            raise party.RuleError(status)
        # A completed read can confirm that the native cache has no receipt.
        # The existing stock operation ID still protects a subsequent apply.
        recoveries.pop(lane, None)
        if not recoveries:
            self.recoveries.pop(character, None)
        if status not in native_inventory_layout.ACCEPTED:
            if isinstance(status, str) and status.startswith("mutation_unverified_"):
                if action in (CONTACT, MELEE, DIG):
                    # Native settlement records each uncertain contact by operation.
                    # Later contacts can settle without repeating the same mutation.
                    self._remember(receipts, sequence, fingerprint, {"error": status})
                else:
                    self.quarantined.setdefault(character, {})[lane] = owner
                host.control.event("native_weapon_shot_unverified", character_id=character, action=action,
                                   operation_id=operation, reason=status[:160])
            else:
                self._note_refusal(host, character, visit, action, sequence, status)
            raise party.RuleError(status or _REPLY_UNAVAILABLE)

        result = {record.result_key: {
            "session": session, "visit": epoch, "map": visit.area, "character": character,
            "sequence": sequence, "operation_id": operation, record.body_key: body, "status": status,
            "effect": receipt["effect"],
        }}
        self._remember(receipts, sequence, fingerprint, result)
        histories = (self.completed, self.melee_completed, self.dig_completed, self.quarantined, self.recoveries)
        active = host.guest_lease_ids()
        for candidates in histories:
            for departed in candidates.keys() - active.keys():
                candidates.pop(departed, None)
        return result

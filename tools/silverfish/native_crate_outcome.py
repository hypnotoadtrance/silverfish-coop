"""Adopt a player's stock container result without running another roll."""

import json
import re
import time
from hashlib import sha256

from . import native_host_save, native_inventory_grant, native_loot, party
from .authored_loot import KEYED_LOCK_CLASSES, crate_area, valid_item_transform
from .content_paths import actor_package, item_class_name
from .local_bridge import LocalCommandInvalidPayload, LocalCommandNotSubmitted, command_with_receipt


LOCAL_ROLL = "native-loot-roll-local"
ADOPT = "native-loot-adopt-outcome"
RECOVER = "native-loot-recover-outcome"
REPORT = "native-loot-report-outcome"
REPLY = "native-loot-outcome-reply"
RECEIPT_UNAVAILABLE = "native_loot_outcome_receipt_unavailable"
MAX_REPORT_BYTES = 24 * 1024
TRAITS = {"temporary", "permanent", "backpack", "armor", "helmet", "equipment"}
JUNK_FIELD = "junk="
JUNK_ROW = "loot-junk"
JUNK_CLASS = re.compile(r"[A-Za-z_][A-Za-z0-9_]{0,61}_C", re.ASCII)


class Refused(RuntimeError):
    """The local bridge returned an explicit refusal for the exact command."""


def supported(crate, area, *, resident=False):
    if resident and isinstance(crate, str) and native_loot.resident_vehicle(crate, area):
        return True
    return (isinstance(crate, str) and isinstance(area, str) and crate_area(crate) == area
            and (not resident or native_loot.resident_placed_crate(crate) or native_loot.runtime_crate(crate))
            and (not native_loot.lockable_container(crate, area)
                 or resident and crate.partition(" ")[0] in KEYED_LOCK_CLASSES)
            and (not native_loot.random_lid(crate) or resident and native_loot.resident_dumpster(crate, area))
            and not crate.startswith("ElectronicLocker_01_BP_C "))


def report_body(epoch, crate, outcome):
    return json.dumps({"epoch": epoch, "crate": crate, **outcome}, ensure_ascii=False,
                      separators=(",", ":"), allow_nan=False)


def valid_junk(junk, crate, typed_count):
    capacity = native_loot.loot_capacity(crate)
    if not isinstance(junk, list) or not 0 < len(junk) <= capacity - typed_count:
        return False
    previous = -1
    for row in junk:
        if (not isinstance(row, list) or len(row) != 2 or type(row[0]) is not int
                or not previous < row[0] < capacity or not isinstance(row[1], str)
                or not JUNK_CLASS.fullmatch(row[1])):
            return False
        previous = row[0]
    return True


def decode_report(target, area, *, resident=False):
    if not isinstance(target, str) or len(target.encode("utf-8")) > MAX_REPORT_BYTES:
        raise party.RuleError("native_loot_outcome_size")
    try:
        report = json.loads(target)
        if not isinstance(report, dict):
            raise ValueError("Unexpected stock crate result")
        crate, epoch = report.get("crate"), report.get("epoch")
        fields = {"epoch", "crate", "lucky_looter", "trait_source", "trait_calls", "items", "typed"}
        if resident and isinstance(crate, str) and native_loot.resident_vehicle(crate, area):
            fields.add("lid_roll")
            if not native_loot.valid_lid_angle(native_loot.random_lid(crate), report.get("lid_roll")):
                raise ValueError("Unqualified stock vehicle lid")
        if resident and "junk" in report:
            fields.add("junk")
        if report.keys() != fields:
            raise ValueError("Unexpected stock crate result")
        if not supported(crate, area, resident=resident) or not isinstance(epoch, str) or not party.REQUEST_ID.fullmatch(epoch):
            raise ValueError("Unqualified stock crate result")
        lucky, source, calls = report["lucky_looter"], report["trait_source"], report["trait_calls"]
        if (type(lucky) is not bool or not isinstance(source, str) or (source not in TRAITS if lucky else source != "none")
                or not native_loot.valid_loot_trait_calls(crate, calls)):
            raise ValueError("Invalid trait results")
        items, typed = report["items"], report["typed"]
        if not isinstance(items, list) or not isinstance(typed, list) or len(items) != len(typed) or len(items) > native_loot.loot_capacity(crate):
            raise ValueError("Invalid item count")
        if "junk" in report and not valid_junk(report["junk"], crate, len(items)):
            raise ValueError("Invalid stock physics loot slots")
        ids, actors = set(), set()
        _, _, sublevel = crate.partition("|")
        sublevel_world = sublevel.partition(":")[0]
        streamed = bool(sublevel_world)
        for item, text in zip(items, typed, strict=True):
            if not isinstance(item, dict) or item.keys() != {"actor", "guid", "class_path", "ammo", "transform"}:
                raise ValueError("Invalid stock item result")
            actor, guid, item_class, ammo, transform = (item[key] for key in ("actor", "guid", "class_path", "ammo", "transform"))
            family = item_class_name(item_class, 256)
            if (not native_loot.valid_guid(guid) or guid in ids or not family
                    or not isinstance(actor, str) or len(actor) > 512 or actor in actors
                    or not (actor.startswith(f"{family} {area}.")
                            or sublevel_world and actor.startswith(f"{family} {sublevel_world}:PersistentLevel."))
                    or streamed and actor_package(actor.partition(" ")[2]) is None
                    or type(ammo) is not int or not -1 <= ammo < 2**31 or not valid_item_transform(transform)
                    or not isinstance(text, str) or not text.startswith("(")):
                raise ValueError("Unqualified stock item result")
            native_inventory_grant.parse_item(f"{guid}@{item_class}@{text}")
            ids.add(guid)
            actors.add(actor)
        return report
    except (ValueError, TypeError, RecursionError, OverflowError) as error:
        raise party.RuleError("native_loot_outcome_invalid") from error


def observed_roll(crate, area, character, operation, outcome):
    roll = {"id": operation, "map": area, "crate": crate, "opener": character,
            **{key: outcome[key] for key in ("lucky_looter", "trait_source", "trait_calls", "items")}}
    if "lid_roll" in outcome:
        roll["lid_roll"] = outcome["lid_roll"]
    return roll


def remember_outcome(candidate, character, operation, fingerprint, result):
    receipts = candidate["receipts"][character]
    receipts.append({"id": operation, "request": fingerprint, "result": result})
    del receipts[:-party.RECENT_ACTIONS]


async def accept(host, bridge, character, target, operation, *, resident=False):
    area = host.last_game.get("map")
    outcome = decode_report(target, area, resident=resident)
    crate = outcome["crate"]
    pawn = native_loot._scope(host, character)
    if (outcome["epoch"] != host.zone_epoch or character == "host" or not pawn or not host.native_loot_input
            or bridge.local_bridge is None or not host.native_profile or host.last_game.get("state") != "hosting"
            or not isinstance(operation, str) or not party.REQUEST_ID.fullmatch(operation) or host.stopping or host.transitioning
            or host.native_checkpoint_unsafe or host.party["wipe"] or character in host.party["pending_spawns"]
            or host.party["players"].get(character, {}).get("downed") is not False):
        raise party.RuleError("native_loot_outcome_scope_unavailable")
    fingerprint = [REPORT, crate, sha256(target.encode("utf-8")).hexdigest()]
    if operation in host.party.get(native_loot.RETIRED, {}):
        raise party.RuleError("native_loot_roll_replenished")
    existing = host.party.get(native_loot.STATE_KEY, {}).get(crate)
    if native_loot.runtime_ended(host, crate, existing):
        raise party.RuleError("native_loot_runtime_crate_ended")
    for receipt in host.party["receipts"].get(character, ()):
        if receipt["id"] == operation:
            if receipt["request"] != fingerprint:
                raise party.RuleError("operation_id_conflict")
            return receipt["result"]

    rollover = None
    scope = native_loot._replenishment_scope(host) if resident else None
    if resident and existing:
        status = None
        if "|" in crate and not native_loot.runtime_crate(crate) and all(scope):
            status = await native_loot.read_streamed_roll_status(bridge, scope, crate)
        replenish = getattr(host, "resident_crate_replenishment", None)
        if status != "expired" and replenish is not None:
            await replenish.require_resolved(host, bridge, crate)
        if (host.stopping or host.transitioning or host.native_checkpoint_unsafe or host.party["wipe"]
                or native_loot._replenishment_scope(host) != scope or native_loot._scope(host, character) != pawn):
            raise party.RuleError("native_loot_outcome_scope_unavailable")
        if operation in host.party.get(native_loot.RETIRED, {}):
            raise party.RuleError("native_loot_roll_replenished")
        current = host.party.get(native_loot.STATE_KEY, {}).get(crate)
        if current and current["id"] == existing["id"]:
            if status == "unavailable":
                raise party.RuleError(native_loot.REPLENISHMENT_PENDING)
            if status == "expired":
                rollover = current
    rolls = host.party.get(native_loot.STATE_KEY, {})
    if native_loot.runtime_ended(host, crate, rolls.get(crate)):
        raise party.RuleError("native_loot_runtime_crate_ended")
    if any(roll["id"] == operation and key != crate for key, roll in rolls.items()):
        raise party.RuleError("operation_id_conflict")
    if rollover is not None and rollover["id"] == operation:
        raise party.RuleError("native_loot_roll_replenished")
    if (existing := rolls.get(crate)) and rollover is None:
        if crate in native_loot._replenished(host.last_game, rolls):
            raise party.RuleError(native_loot.REPLENISHMENT_PENDING)
        result = {"native_loot_roll": native_loot.public_roll(existing)}
        candidate = native_loot.copy_pending_loot(host.party, character=character)
        remember_outcome(candidate, character, operation, fingerprint, result)
        host.party = candidate
        return result
    slot = native_host_save.new_slot()
    arguments = tuple(value for item, text in zip(outcome["items"], outcome["typed"], strict=True)
                      for value in (item["guid"], item["class_path"], text))
    if resident:
        lid = (f"lid={outcome['lid_roll']:.6f}",) if "lid_roll" in outcome else ()
        junk = (JUNK_FIELD + ";".join(f"{index}:{stock}" for index, stock in outcome["junk"]),) if "junk" in outcome else ()
        generation = ("rollover",) if rollover is not None else ()
        arguments = (character, *generation, *lid, *junk, *arguments)
    host.native_checkpoint_unsafe = True
    try:
        request = ADOPT, pawn, crate, slot, *arguments
        if resident:
            read = RECOVER, pawn, crate, slot, character
            proof = await command_with_receipt(bridge, request, read, timeout=2)
        else:
            try:
                proof = await bridge.command(*request, timeout=2, update_status=False)
            except TimeoutError as uncertain:
                try:
                    proof = await bridge.command(*request, timeout=2, update_status=False)
                except LocalCommandNotSubmitted:
                    raise uncertain
    except LocalCommandInvalidPayload as error:
        host.native_checkpoint_unsafe = False
        raise party.RuleError("native_loot_outcome_invalid") from error
    except LocalCommandNotSubmitted as error:
        host.native_checkpoint_unsafe = False
        raise party.RuleError("native_loot_bridge_busy") from error
    except Refused as error:
        if not str(error).startswith("mutation_unverified_"):
            host.native_checkpoint_unsafe = False
        raise party.RuleError(str(error)) from error
    if (proof.get("map"), proof.get("state"), proof.get("crate"), proof.get("scope"), proof.get("message")) != (
            area, "hosting", crate, slot, "adopted"):
        raise RuntimeError("The stock crate outcome adoption did not verify")
    roll = observed_roll(crate, area, character, operation, outcome)
    copies = (native_loot.STATE_KEY, native_loot.RETIRED) if rollover is not None else (native_loot.STATE_KEY,)
    candidate = native_loot.copy_pending_loot(host.party, *copies, character=character)
    if rollover is not None:
        removed, slots = native_loot.remove_replenished_rolls(candidate, {crate: rollover})
    retained = {**roll, "escrow": {"slot": slot, "map": area, "pending": True}}
    if native_loot.runtime_crate(crate):
        retained["runtime_visit"] = host.zone_epoch
    candidate.setdefault(native_loot.STATE_KEY, {})[crate] = retained
    result = {"native_loot_roll": roll}
    remember_outcome(candidate, character, operation, fingerprint, result)
    host.party = candidate
    host.last_seen = time.monotonic()
    try:
        if rollover is not None:
            await native_loot.release_replenished_rolls(host, bridge, removed, slots, scope=scope, resident=True)
    finally:
        host.native_checkpoint_unsafe = False
    host.control.event("native_loot_roll_accepted", **roll, origin="player")
    return result

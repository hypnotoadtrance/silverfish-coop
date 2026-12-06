"""Commit a stock throwable from the guest's equipped stack."""

import re
import time
import uuid

from . import native_gold, native_guest_inventory, native_inventory, native_inventory_layout, party
from .content_paths import item_class_name, named_actor
from .local_bridge import LocalCommandNotSubmitted, LocalCommandReplyUnavailable, command_with_receipt


ACTION = "native-guest-flare-throw"
INPUT = "native-guest-flare-input"
PROOF = "native_guest_flare_throw"
INTENT = "native_guest_flare_intent"
RESIDENT = "native-resident-throwable"
RECOVER = RESIDENT + "-recover"
LOCAL_COMMANDS = (RESIDENT, RECOVER)
RESIDENT_INPUT = RESIDENT.encode("ascii") + b"\t"
RESIDENT_RESULT = "native_resident_throwable"
_BODY_LIMIT = 720
_AXIS = re.compile(r"-?(?:0|[1-9][0-9]{0,7})\.[0-9]{3}")
_REFUSAL = re.compile(r"(?:native_guest_flare_refused_|mutation_unverified_)[a-z0-9_]{1,100}")
PIPE_BOMB = "/Game/Classes/Equipment/Gren_PipeBomb.Gren_PipeBomb_C"
CLASSES = {
    f"/Game/Classes/Equipment/{item}.{item}_C": projectile
    for item, projectile in (
        ("Eqp_Flare", "Flare_Projectile_BP_C"),
        ("Eqp_Flare_Blue", "Blue_Flare_Projectile_BP_C"),
        ("Eqp_Flare_Yellow", "Yellow_Flare_Projectile_BP_C"),
        ("Eqp_Bolt", "Bolt_Projectile_BP_C"),
        ("Gren_PipeBomb", "PipeBomb_Projectile_BP_C"),
    )
}


def _parse_fuse(raw):
    if not isinstance(raw, str) or not re.fullmatch(r"0|[1-9][0-9]{0,4}", raw) or int(raw) > 60_000:
        raise ValueError("Invalid stock grenade fuse")
    return int(raw)


def _fuse_field(item_class, extra):
    if len(extra) == 1 and (item_class == PIPE_BOMB or item_class not in CLASSES):
        return {"fuse_ms": _parse_fuse(extra[0])}
    if item_class == PIPE_BOMB or extra:
        raise ValueError("Wrong fuse field for stock throwable")
    return {}


def parse(fields, phase, area):
    if len(fields) < 2 or not area or fields[1] != area:
        raise ValueError("The flare action belongs to a different map")
    if fields[0] == INPUT and phase == "connected" and len(fields) in (7, 8):
        _, _, pawn, serial, guid, toss, item_class, *extra = fields
        sequence = int(serial)
        if (not 0 < sequence < 2**53 or not native_gold.valid_guid(guid) or toss not in ("0", "1")
                or not item_class_name(item_class, 512)):
            raise ValueError("Invalid stock flare input")
        return dict(map=area, pawn=pawn, sequence=sequence, guid=guid, toss=toss, class_path=item_class,
                    **_fuse_field(item_class, extra))
    if fields[0] == ACTION and phase == "hosting" and len(fields) in (9, 10):
        _, _, pawn, guid, toss, raw_before, raw_after, item_class, projectile, *extra = fields
        before, after = int(raw_before), int(raw_after)
        leaf = projectile.rsplit(":", 1)[-1].removeprefix("PersistentLevel.")
        projectile_class = CLASSES.get(item_class, leaf.rpartition("_")[0])
        if (not native_gold.valid_guid(guid) or toss not in ("0", "1") or not 1 <= before < 2**31 or after != before - 1
                or not item_class_name(item_class, 512) or not re.fullmatch(r"[A-Za-z0-9_-]+_C", projectile_class)
                or not named_actor(area, f"{projectile_class} {projectile}", projectile_class)):
            raise ValueError("Invalid stock flare throw receipt")
        return dict(map=area, pawn=pawn, guid=guid, toss=toss, before=before, after=after,
                    class_path=item_class, projectile=projectile, **_fuse_field(item_class, extra))
    raise ValueError("Invalid stock flare scope")


class ThrowableInput(native_inventory_layout.PersonalInput):
    action = RESIDENT
    result_key = RESIDENT_RESULT
    body_key = "throw"


def _pose_vector(text, limit):
    axes = text.split(",")
    return len(axes) == 3 and all(_AXIS.fullmatch(axis) and abs(float(axis)) <= limit for axis in axes)


def _resident_body(body):
    guid, item, quantity, toss, fuse, location, rotation = body.split("|")
    if (not native_gold.valid_guid(guid) or not item_class_name(item, 512) or toss not in ("0", "1")
            or not re.fullmatch(r"[1-9][0-9]{0,9}", quantity) or int(quantity) >= 2**31):
        raise ValueError("Invalid stock throwable debit")
    if (location, rotation) != ("-", "-") and (
            not _pose_vector(location, 1.0e7) or not _pose_vector(rotation, 360.0)):
        raise ValueError("Invalid stock throwable launch pose")
    extra = () if fuse == "-1" else (fuse,)
    _fuse_field(item, extra)
    return guid, item, int(quantity), toss, None if not extra else _parse_fuse(fuse)


def parse_resident_input(record):
    if fields := native_inventory_layout.scoped_input(record, RESIDENT_INPUT):
        try:
            _resident_body(fields[2])
        except ValueError:
            return None
        return ThrowableInput(*fields)
    return None


def parse_resident_reply(raw, fields):
    if (len(fields) != 9 or len(raw) > 2200 or not raw.isascii() or not raw.endswith("\n")):
        raise RuntimeError("Invalid native stock throw receipt")
    rows = [line.split("\t") for line in raw[:-1].split("\n")]
    header = rows[0]
    _, _, _, area, owner, pawn, sequence, body, operation = fields
    if len(header) != 9 or tuple(header[:8]) != (
            RESIDENT + "-reply", "1", fields[0], area, pawn, owner, sequence, operation):
        raise RuntimeError("Unmatched native stock throw receipt")
    status = header[8]
    if len(rows) == 1 and _REFUSAL.fullmatch(status):
        return {"status": status}
    if (len(rows) != 2 or len(rows[1]) != 8 or rows[1][0] != "throw"
            or status != "accepted" or not named_actor(area, pawn, "Player_FP_C")):
        raise RuntimeError("Incomplete native stock throw receipt")
    _, guid, raw_before, raw_after, item, projectile, raw_fuse, toss = rows[1]
    wanted_guid, wanted_item, before, wanted_toss, fuse = _resident_body(body)
    if (guid, item, raw_before, raw_after, toss, raw_fuse) != (
            wanted_guid, wanted_item, str(before), str(before - 1), wanted_toss, str(-1 if fuse is None else fuse)):
        raise RuntimeError("The native stock throw receipt did not match the reported inventory debit")
    proof = parse([ACTION, area, pawn, guid, toss, raw_before, raw_after, item, projectile,
                   *(() if fuse is None else (raw_fuse,))], "hosting", area)
    return {"status": status, **proof}


async def perform_resident(host, bridge, guest_id, character, operation, selection):
    parts = native_inventory_layout.scoped_target(selection, _BODY_LIMIT)
    if not parts or not isinstance(operation, str) or not party.REQUEST_ID.fullmatch(operation):
        raise party.RuleError("native_guest_flare_refused_arguments")
    session, epoch, sequence, body = parts
    try:
        _resident_body(body)
    except ValueError as error:
        raise party.RuleError("native_guest_flare_refused_arguments") from error
    lookup = native_guest_inventory.HostSnapshots.visit
    visit = lookup(host, guest_id, character, session, epoch)
    member = host.party["players"].get(character)
    if (not host.resident_native_host or not bridge.local_bridge or visit is None or member is None
            or character in host.party["pending_spawns"]):
        raise party.RuleError("native_guest_flare_owner_unavailable")
    if host.party.get("wipe") or member.get("downed", True):
        raise party.RuleError("native_guest_flare_refused_owner")
    scope = host.last_game.get("save_scope")
    arguments = (scope, visit.area, character, visit.pawn, str(sequence), body, f"op:{operation}")
    try:
        evidence = await command_with_receipt(bridge, (RESIDENT, *arguments), (RECOVER, *arguments), timeout=.75)
    except (OSError, LocalCommandNotSubmitted, LocalCommandReplyUnavailable) as error:
        raise party.RuleError("native_guest_flare_receipt_unavailable") from error
    except (RuntimeError, ValueError) as error:
        raise party.RuleError("native_guest_flare_receipt_invalid") from error
    if evidence["status"] == "native_guest_flare_refused_scope":
        raise party.RuleError("native_guest_flare_owner_unavailable")
    if evidence["status"] != "accepted":
        raise party.RuleError(evidence["status"])
    if lookup(host, guest_id, character, session, epoch) != visit:
        # The native receipt remains available for the original operation.
        raise party.RuleError("native_guest_flare_owner_unavailable")
    host.queue_guest_save(character, visit.pawn)
    if evidence["after"] == 0:
        host.native_pickup.forget_committed_row(character, evidence["guid"])
    return {RESIDENT_RESULT: {**evidence, "status": "applied", "session": session, "visit": epoch, "character": character,
                              "sequence": sequence, "operation_id": operation, "throw": body}}


async def perform(host, bridge, character, selection, operation):
    fields = selection.split("@") if isinstance(selection, str) and len(selection) <= 72 else []
    if (len(fields) not in (3, 4) or not native_gold.valid_guid(fields[1]) or fields[2] not in ("0", "1")
            or not isinstance(operation, str) or not party.REQUEST_ID.fullmatch(operation)):
        raise party.RuleError("native_guest_flare_exact_slot_required")
    epoch, guid, toss, *fuse = fields
    try:
        fuse_ms = _parse_fuse(fuse[0]) if fuse else None
    except ValueError as error:
        raise party.RuleError("native_guest_flare_refused_fuse") from error
    if (not host.native_guest or not host.native_profile or host.stopping or host.transitioning
            or host.native_checkpoint_unsafe or host.party.get("wipe") or epoch != host.zone_epoch
            or host.last_game.get("state") != "hosting" or time.monotonic() - host.last_seen > 3
            or host.party["players"].get(character, {}).get("downed", True)
            or character in host.party["pending_spawns"]):
        raise party.RuleError("native_guest_flare_unavailable")
    owner = host.native_recipients().get(character, {})
    pawn = owner.get("pawn") if owner.get("connected") else None
    if not pawn:
        raise party.RuleError("native_guest_flare_refused_owner")
    fingerprint = [ACTION, selection, None]
    for receipt in host.party["receipts"].get(character, ()):
        if receipt["id"] == operation:
            if receipt["request"] != fingerprint:
                raise party.RuleError("operation_id_conflict")
            return receipt["result"]
    area = host.last_game.get("map")
    deferred = await native_inventory.retain_guest_save(host, bridge, character, pawn)
    host.native_checkpoint_unsafe = True
    try:
        try:
            snapshot = await bridge.command(ACTION, pawn, guid, toss, *fuse, timeout=4)
        except RuntimeError as error:
            if str(error).startswith("native_guest_flare_refused_"):
                host.native_checkpoint_unsafe = False
                raise party.RuleError(str(error)) from error
            raise
        proof = snapshot.get(PROOF, {})
        if (snapshot.get("state"), snapshot.get("map"), proof.get("map"), proof.get("pawn"), proof.get("guid"),
                proof.get("toss"), proof.get("fuse_ms")) != ("hosting", area, area, pawn, guid, toss, fuse_ms):
            raise RuntimeError("The stock throw did not verify the exact guest slot")
        result = {PROOF: dict(proof, owner=character)}
        candidate = party.load_party(host.party)
        receipts = candidate["receipts"].setdefault(character, [])
        receipts.append({"id": operation, "request": fingerprint, "result": result})
        del receipts[:-party.RECENT_ACTIONS]
        host.last_game, host.last_seen = snapshot, time.monotonic()
        revision = None
        if not deferred:
            revision = await host.checkpoint_native(bridge, candidate, require_guest_frames=frozenset({character}),
                                                    typed_inventory=True)
        host.party = candidate
        host.native_checkpoint_unsafe = False
    finally:
        if host.native_checkpoint_unsafe:
            host.stopping = True
    event = "native_guest_flare_accepted" if deferred else "native_guest_flare_committed"
    host.control.event(event, operation_id=operation, revision=revision, **result[PROOF])
    return result


async def service_input(client, active):
    proof = client.last_game.get(INTENT, {})
    sequence = proof.get("sequence")
    if (not active or client.stopping or not client.host_session or not client.zone_epoch
            or type(sequence) is not int or not client.last_flare_intent < sequence < 2**53
            or proof.get("map") != client.last_game.get("map")
            or proof.get("pawn") != client.last_game.get("pawns", {}).get("local", {}).get("name")):
        return
    client.last_flare_intent = sequence
    operation = uuid.uuid5(client.bridge.input_namespace, f"flare:{client.zone_epoch}:{sequence}").hex
    try:
        selection = f"{client.zone_epoch}@{proof['guid']}@{proof['toss']}"
        if "fuse_ms" in proof:
            selection += f"@{proof['fuse_ms']}"
        result = await client.gameplay_action(ACTION, operation, selection)
        client.control.event("native_guest_flare_input", operation_id=operation, **result)
    except (OSError, ValueError, RuntimeError) as error:
        client.control.event("native_guest_flare_input_rejected", operation_id=operation, reason=str(error))
        return
    receipt = result.get(PROOF, {})
    if receipt.get("guid") == proof["guid"] and receipt.get("class_path") == proof["class_path"]:
        try:
            client.last_game = await client.bridge.command("native-guest-flare-complete", str(sequence), proof["guid"],
                str(receipt["before"]), str(receipt["after"]), timeout=2)
        except (OSError, ValueError, RuntimeError) as error:
            client.control.event("native_guest_flare_local_charge_unverified", operation_id=operation, reason=str(error))

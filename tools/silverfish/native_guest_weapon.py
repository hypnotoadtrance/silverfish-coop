"""Scope exact stock weapon operations to a connected guest's native save."""

import asyncio
import re
import time
import uuid

from . import guest_weapon_profiles, native_guest_melee, native_inventory, party
from .content_paths import actor_package, asset_name, item_class_name
from .local_bridge import REPLY_RECOVERED, LocalCommandNotSubmitted, LocalCommandReplyUnavailable, combat_command

GUEST_ACTIONS = ("native-guest-weapon-inspect", "native-guest-weapon-equip", "native-guest-weapon-fire",
                 "native-guest-weapon-reload")
SELECT_EQUIPMENT = "native-guest-weapon-select"
COMPACT_ACTIONS = frozenset({SELECT_EQUIPMENT, "native-guest-weapon-equip", "native-guest-weapon-fire",
                             "native-guest-weapon-reload"})
# These bridge refusals qualify the operation before stock equipment is changed.
_PREFLIGHT_REFUSALS = frozenset({
    "A native weapon operation needs an exact guest and item GUID",
    "native_guest_weapon_fixtures_disabled",
    "The matched native weapon add-on is unavailable",
    "guest_weapon_refused_detached_save",
    "native_guest_weapon_operation_conflict",
})
_RETRYABLE_WEAPON_REPORTS = frozenset({
    "game_connection_unavailable", "game_snapshot_unavailable", "guest_not_active", "native_actions_busy",
    "guest_weapon_refused_detached_save", "native_guest_save_scope_changed", "native_guest_weapon_reply_unavailable",
})
_RELOAD_RETRY_DELAY = .15
_RELOAD_RECONNECT_WINDOW = 4.
REPLY_HEADER = "native-guest-weapon-reply\t1\n"
REPLY_BYTES = "native_guest_weapon_reply_bytes"
EQUIPPED = "native_guest_equipped_weapons"
RELOAD = "native-guest-weapon-reload"
RELOAD_PROJECT = "native-guest-reload-project"
RELOAD_PROJECTION = "native_guest_reload_projection"
RELOAD_PROJECTION_REPLY = "native-guest-reload-projection"
SAME_AMMO = "same-ammo"
GUID = re.compile(r"[0-9A-F]{32}\Z")
SHOT_DIRECTION = re.compile(r"-?[01]\.[0-9]{6}(?:,-?[01]\.[0-9]{6}){2}")
SHOT_POSITION = re.compile(r"-?[0-9]{1,7}\.[0-9]{3}(?:,-?[0-9]{1,7}\.[0-9]{3}){2}")
SHOT_NPC_REFERENCE = re.compile(r"npc:([1-9][0-9]{0,4})")
# A native actor path (up to 384 characters), direction, and four positions.
SHOT_VIEW_LIMIT = 576
SET_FIRE_MODE = "native-guest-weapon-mode-store"
FIRE_MODES = ("auto", "semi")
BARREL_MODES = ("loki-primary", "loki-underbarrel")
READBACK_STATES = {"backpack", "equipped", "stored_equipment"}
CAMERA_READBACK_STATES = {"camera_backpack", "camera_stored_equipment", "camera_equipped"}
CAMERA_PATH = "/Game/Classes/Equipment/Eqp_Camera.Eqp_Camera_C"
BLOWTORCH_PATH = "/Game/Classes/Equipment/Eqp_BlowTorch.Eqp_BlowTorch_C"
BLOWTORCH_STATES = {"blowtorch_backpack", "blowtorch_stored_equipment", "blowtorch_equipped"}
CROWBAR_PATH = "/Game/Classes/Weapons/MeleeWeapons/MeleeWep_Crowbar.MeleeWep_Crowbar_C"
CROWBAR_STATES = {"crowbar_backpack", "crowbar_stored_equipment", "crowbar_equipped"}
SPADE_PATH = "/Game/Classes/Equipment/MeleeWep_Spade.MeleeWep_Spade_C"
SPADE_STATES = {"spade_backpack", "spade_stored_equipment", "spade_equipped"}
OLD_PIPE = "/Game/Classes/Weapons/MeleeWeapons/MeleeWep_OldPipe.MeleeWep_OldPipe_C"
OLD_PIPE_STATES = {"old_pipe_backpack", "old_pipe_stored_equipment", "old_pipe_equipped"}
FIRE_CLASSES = {firearm.kind: firearm.path for firearm in guest_weapon_profiles.FIREARMS}
LOKI_KINDS = {firearm.kind for firearm in guest_weapon_profiles.LOKI_RECEIVERS}
LOKI_AMMO = {ammo.item_path: ammo for ammo in guest_weapon_profiles.SHOTGUN_AMMO}
CLASS_PATHS = {*FIRE_CLASSES.values(), CAMERA_PATH, OLD_PIPE, BLOWTORCH_PATH, CROWBAR_PATH, SPADE_PATH}
PRIMARY_KINDS = frozenset((*FIRE_CLASSES, "camera", "blowtorch", "crowbar", "spade", *native_guest_melee.KINDS))
SEED_KINDS = frozenset(firearm.kind for firearm in guest_weapon_profiles.FIREARMS if firearm.headless_seed) | {
    "blowtorch", "crowbar", "smg-standard-full", "stock-flare", "stock-flare-blue", "stock-flare-yellow",
    "stock-bolt",
}
PROJECTILES_PER_ROUND = {
    firearm.kind: firearm.magazine.ammo.projectile_count
    for firearm in guest_weapon_profiles.FIREARMS
    if firearm.magazine
}


def reload_transfer(weapon: dict, *, reflected_ammo=False) -> tuple[str, ...]:
    def known_round(path):
        return path in guest_weapon_profiles.AMMO_BY_PATH or reflected_ammo and item_class_name(path, 512)

    transfer = weapon.get("transfer")
    if not isinstance(transfer, str) or len(transfer) > 12800:
        raise ValueError("The stock reload transfer is unavailable")
    parts = transfer.split("@", 6)
    if (len(parts) < 3 or (parts[0], len(parts)) not in {("same", 3), ("switch", 7)}
            or not known_round(parts[1]) or len(parts[2]) > 4096):
        raise ValueError("The stock reload transfer has an unrecognized round")
    kind, ammo, rows, *previous = parts
    stacks = rows.split(";")
    if not 1 <= len(stacks) <= 64:
        raise ValueError("The stock reload transfer has an invalid stack count")
    identities = set()
    debit = 0
    for stack in stacks:
        match = re.fullmatch(r"([0-9A-F]{32}),(\d{1,10}),(\d{1,10})", stack, re.ASCII)
        if not match:
            raise ValueError("The stock reload transfer has an invalid stack")
        guid, before, after = match.groups()
        before, after = int(before), int(after)
        if guid in identities or guid == "0" * 32 or not 0 <= after < before < 2**31:
            raise ValueError("The stock reload transfer has conflicting stack units")
        identities.add(guid)
        debit += before - after
    before, after, reserve_before, reserve_after = (
        weapon.get(key) for key in ("before", "after", "reserve_before", "reserve_after"))
    if (any(type(count) is not int for count in (before, after, reserve_before, reserve_after))
            or not 0 <= before < after <= 4096 or not 0 <= reserve_after < reserve_before < 2**31
            or debit != after - before or debit != reserve_before - reserve_after):
        raise ValueError("The stock reload transfer does not match the settled magazine")
    if kind == "switch":
        old_ammo, old_count, returned_guid, returned_row = previous
        if (not known_round(old_ammo) or old_ammo == ammo or before != 0
                or not re.fullmatch(r"(?:0|[1-9][0-9]{0,3})", old_count) or int(old_count) > 4096):
            raise ValueError("The stock reload transfer has an invalid previous load")
        if old_count == "0":
            if (returned_guid, returned_row) != ("-", "-"):
                raise ValueError("An empty magazine cannot return an ammunition stack")
        elif (not GUID.fullmatch(returned_guid) or returned_guid == "0" * 32 or returned_guid in identities
              or len(returned_row.encode("utf-8")) > 8192 or not returned_row.startswith("(")
              or not returned_row.endswith(")") or any(ord(value) < 32 or ord(value) == 127 for value in returned_row)):
            raise ValueError("The returned stock ammunition row is invalid")
    return (ammo, rows, *previous)


def parse_reload_projection(raw: str, fields: tuple[str, ...]) -> dict:
    row = raw.rstrip("\n").split("\t")
    if (len(row) != 16 or row[:2] != [RELOAD_PROJECTION_REPLY, "1"]
            or tuple(row[2:11]) != (fields[0], *fields[2:9], fields[11])):
        raise LocalCommandReplyUnavailable("The native reload projection reply belongs to another guest or operation")
    if row[11] != "accepted":
        raise RuntimeError(row[12] or "The native reload projection was refused")
    replay = row[12] == "stock guest ammunition already projected"
    if ((not replay and row[12] != "stock guest ammunition projected") or (row[13], row[14]) != (fields[13], fields[15])
            or row[15] != "-" and (replay or not asset_name(row[15]))):
        raise LocalCommandReplyUnavailable("The native reload projection could not verify its stock result")
    return {RELOAD_PROJECTION: {"operation": row[8], "guid": row[9], "revision": int(row[10]),
                                "rounds": int(row[13]), "reserve": int(row[14]),
                                "clip": None if row[15] == "-" else row[15]}}


async def project_ordinary_reload(client, visit, operation, revision, weapon):
    session, epoch, area, pawn = visit
    guid = weapon.get("guid")
    if (visit != client.stock_interaction_scope() or weapon.get("map") != area or not isinstance(guid, str)
            or not GUID.fullmatch(guid) or weapon.get("status") not in {"equipped", "underbarrel_equipped"}):
        raise ValueError("The stock reload result belongs to another guest or visit")
    ammo, stacks, *previous = reload_transfer(weapon)
    token = uuid.UUID(client.invite["character_id"]).hex
    barrel = "loki" if weapon["status"] == "underbarrel_equipped" else "primary"
    arguments = (
        RELOAD_PROJECT, area, session, epoch, token, pawn, operation, guid, ammo, barrel, str(revision),
        *(str(weapon[key]) for key in ("before", "after", "reserve_before", "reserve_after")),
        stacks, *previous,
    )
    try:
        result = await client.bridge.command(*arguments, timeout=1.5, update_status=False)
    except (LocalCommandNotSubmitted, LocalCommandReplyUnavailable, TimeoutError):
        if visit != client.stock_interaction_scope() or client.last_game.get("save_scope") != token:
            return None
        # A replay returns the exact verified receipt without another ammo update.
        result = await client.bridge.command(*arguments, timeout=1.5, update_status=False)
    if visit != client.stock_interaction_scope():
        return None
    proof = result.get(RELOAD_PROJECTION)
    if not isinstance(proof, dict):
        raise RuntimeError("The native reload projection has no stock receipt")
    return proof


def valid_mounted_ammo(kind: str, ammo: str | None) -> bool:
    return isinstance(ammo, str) and ammo in guest_weapon_profiles.AMMO_BY_KIND.get(kind, ())


def valid_shot_direction(value: str) -> bool:
    return (isinstance(value, str) and SHOT_DIRECTION.fullmatch(value) is not None
            and abs(sum(float(axis) ** 2 for axis in value.split(",")) - 1.0) <= .002)

def valid_shot_view(value: str) -> bool:
    if not isinstance(value, str) or len(value) > SHOT_VIEW_LIMIT:
        return False
    geometry, *contact = value.split("|")
    direction, *positions = geometry.split(";")
    if len(positions) not in (0, 2, 3):
        return False
    if contact:
        actor = contact[0]
        dynamic = SHOT_NPC_REFERENCE.fullmatch(actor)
        if (len(contact) != 2 or len(positions) != 3
                or not (actor_package(actor) or dynamic and int(dynamic[1]) <= 65535)):
            return False
        positions.append(contact[1])
    return (valid_shot_direction(direction) and all(SHOT_POSITION.fullmatch(point)
                    and all(abs(float(axis)) <= 2000000 for axis in point.split(",")) for point in positions))


def valid_loki_shot(view: str) -> bool:
    return valid_shot_view(view) and view.partition("|")[0].count(";") == 3


def valid_primary_shot(kind: str, view: str) -> bool:
    if view.startswith("loki:"):
        return kind in LOKI_KINDS and valid_loki_shot(view[5:])
    return valid_shot_view(view)


async def select_equipment(host, bridge, character: str, target: str | None, operation_id: str, *, resident=False) -> dict:
    if not isinstance(operation_id, str) or not party.REQUEST_ID.fullmatch(operation_id):
        raise party.RuleError("invalid_operation_id")
    area = host.last_game.get("map")
    epoch, _, guid = target.partition("@") if isinstance(target, str) else ("", "", "")
    if not GUID.fullmatch(guid) or guid == "0" * 32 or epoch != host.zone_epoch:
        raise party.RuleError("native_guest_selection_expired")
    if (not host.native_guest or not host.native_zones or host.native_profile is None or host.stopping
            or host.transitioning or host.native_checkpoint_unsafe or host.last_game.get("state") != "hosting"
            or time.monotonic() - host.last_seen > 3 or host.party["wipe"]
            or character in host.party["pending_spawns"]
            or host.party["players"].get(character, {}).get("downed", True)):
        raise party.RuleError("native_guest_selection_unavailable")
    scope = host.native_recipients().get(character, {})
    if not scope.get("connected") or not (pawn := scope.get("pawn")):
        raise party.RuleError("native_guest_selection_unavailable")

    retained = await native_inventory.retain_guest_save(host, bridge, character, pawn)
    command = (SELECT_EQUIPMENT, pawn, guid)
    if resident:
        if not retained:
            raise party.RuleError("native_guest_selection_unavailable")
        if epoch != host.zone_epoch or area != host.last_game.get("map"):
            raise party.RuleError("native_guest_selection_expired")
        command += (character,)
    host.native_checkpoint_unsafe = True
    try:
        try:
            snapshot = await combat_command(bridge, command, operation_id, timeout=3)
        except LocalCommandReplyUnavailable as error:
            host.native_checkpoint_unsafe = False
            raise party.RuleError("native_guest_weapon_reply_unavailable") from error
        except RuntimeError as error:
            reason = str(error)
            if not isinstance(error, LocalCommandNotSubmitted) and reason not in _PREFLIGHT_REFUSALS:
                raise
            host.native_checkpoint_unsafe = False
            host.control.event("native_guest_weapon_preflight_refused", action=SELECT_EQUIPMENT, map=area, reason=reason)
            raise party.RuleError(reason) from error
        proof = snapshot.get("native_guest_weapon", {})
        if ((snapshot.get("state"), snapshot.get("map"), proof.get("map"), proof.get("pawn"),
             proof.get("action"), proof.get("guid")) != ("hosting", area, area, pawn, "select", guid)):
            raise RuntimeError("Guest equipment selection did not verify the enrolled player's stock slot")
        if proof.get("ok") is not True:
            refusal = proof.get("status", "")
            if refusal.startswith("native_guest_selection_refused_"):
                host.native_checkpoint_unsafe = False
                raise party.RuleError(refusal)
            raise RuntimeError(refusal or "mutation_unverified_guest_equipment_selection")
        if (proof.get("status") != "equipped" or type(loaded := proof.get("stored_ammo")) is not int
                or loaded < -1 or loaded != proof.get("actor_ammo")):
            raise RuntimeError("Guest equipment selection did not preserve the stock item")
        if REPLY_BYTES not in snapshot:
            host.last_game, host.last_seen = snapshot, time.monotonic()
        host.native_checkpoint_unsafe = False
        result = {"native_guest_weapon": proof}
        if snapshot.get(REPLY_RECOVERED):
            result[REPLY_RECOVERED] = True
        return result
    finally:
        if host.native_checkpoint_unsafe:
            host.stopping = True


async def service_equipment_selection(client, active: bool, *, pending_actions=None) -> None:
    from . import native_gold

    proof = client.last_game.get("native_guest_equipment_selection", {})
    sequence, area, pawn, guid = (proof.get(key) for key in ("sequence", "map", "pawn", "guid"))
    visit = client.host_session, client.zone_epoch, pawn
    if (not active or client.stopping or not client.host_session or not client.zone_epoch
            or type(sequence) is not int or not 0 < sequence < 2**53
            or area != client.last_game.get("map", "") or (area, pawn) !=
               (client.expected_zone, client.last_game.get("pawns", {}).get("local", {}).get("name"))
            or not native_gold.valid_guid(guid)):
        return
    selection = visit, sequence
    if client.last_equipment_selection == selection:
        return
    # A shovel report can arrive before the matching held-item update.
    # Inventory mutations ahead of the dig still keep their stock ordering.
    if pending_actions is not None and not pending_actions.permits_equipment_selection(client, guid):
        return
    retry, available = client.equipment_selection_retry
    if retry == selection and time.monotonic() < available:
        return
    operation = uuid.uuid5(client.bridge.input_namespace, f"stock-equipment:{visit}:{sequence}").hex
    try:
        result = await client.gameplay_action(SELECT_EQUIPMENT, operation, f"{client.zone_epoch}@{guid}")
    except (OSError, RuntimeError, ValueError) as error:
        reason = str(error)
        # Queue backpressure and a changed host snapshot can refuse the
        # report before the game sees it. Retry only while this selection is current.
        if (isinstance(error, OSError) or reason in _RETRYABLE_WEAPON_REPORTS
                or reason in {"native_guest_selection_unavailable", "native_guest_selection_refused_owner"}):
            client.equipment_selection_retry = selection, time.monotonic() + .8
            return
        client.control.event("native_guest_equipment_selection_rejected", sequence=sequence, reason=reason)
    else:
        client.control.event("native_guest_equipment_selected", sequence=sequence, **result)
    client.last_equipment_selection = selection
    client.equipment_selection_retry = None, 0.0


async def request_stock_reload(client, scope, save, operation, target):
    try:
        return await client.gameplay_action(RELOAD, operation, target)
    except (OSError, RuntimeError, ValueError) as error:
        if not isinstance(save, str) or not party.REQUEST_ID.fullmatch(save):
            raise
        if not isinstance(error, OSError) and str(error) not in _RETRYABLE_WEAPON_REPORTS | {
            "native_guest_weapon_unavailable", "native_guest_reload_memory_scope_unavailable",
        }:
            raise

        session, epoch, area, pawn, guid = scope
        retry_after = time.monotonic() + _RELOAD_RETRY_DELAY
        deadline = retry_after + _RELOAD_RECONNECT_WINDOW
        # This runs in the combat worker. Reconnect and new input collection
        # continue while the same stock reload waits for its one retry.
        while time.monotonic() < deadline:
            game = client.last_game
            selection = game.get("native_guest_equipment_selection", {})
            if (client.stopping or client.server_transitioning or client.needs_travel
                    or (client.host_session, client.zone_epoch, game.get("map"), game.get("save_scope")) !=
                       (session, epoch, area, save)
                    or (selection.get("map"), selection.get("pawn"), selection.get("guid")) != (area, pawn, guid)):
                raise
            if time.monotonic() >= retry_after and client.stock_interaction_scope() == scope[:4]:
                # The host caches the settled transfer under this operation.
                return await client.gameplay_action(RELOAD, operation, target)
            await asyncio.sleep(.05)
        raise


async def store_fire_mode(host, bridge, character: str, target: str | None) -> dict:
    fields = target.split("@") if isinstance(target, str) else ()
    if (len(fields) != 3 or fields[0] != host.zone_epoch or not GUID.fullmatch(fields[1])
            or fields[2] not in (*FIRE_MODES, *BARREL_MODES)):
        raise party.RuleError("native_guest_fire_mode_expired")
    _, guid, mode = fields
    area = host.last_game.get("map")
    if (not host.native_guest or not host.native_zones or host.native_profile is None or host.stopping
            or host.transitioning or host.native_checkpoint_unsafe or host.last_game.get("state") != "hosting"
            or time.monotonic() - host.last_seen > 3 or host.party["wipe"]
            or character in host.party["pending_spawns"]
            or host.party["players"].get(character, {}).get("downed", True)):
        raise party.RuleError("native_guest_fire_mode_unavailable")
    recipient = host.native_recipients().get(character, {})
    if not recipient.get("connected") or not (pawn := recipient.get("pawn")):
        raise party.RuleError("native_guest_fire_mode_unavailable")
    await native_inventory.retain_guest_save(host, bridge, character, pawn)
    snapshot = await bridge.command(SET_FIRE_MODE, pawn, guid, mode, timeout=3)
    if (snapshot.get("state"), snapshot.get("map"), snapshot.get("ack", {}).get("message")) != ("hosting", area, mode):
        raise RuntimeError("Guest fire mode did not verify on the enrolled player's save")
    host.last_game, host.last_seen = snapshot, time.monotonic()
    return {"guid": guid, "fire_mode": mode}


async def service_fire_modes(client, active: bool) -> None:
    if not active or client.stopping or not client.host_session or not client.zone_epoch:
        return
    game = client.last_game
    area, epoch = game.get("map"), client.zone_epoch
    pawn = game.get("pawns", {}).get("local", {}).get("name")
    pending = game.get("native_guest_fire_modes", ())
    for sequence, event_area, event_pawn, guid, mode in sorted(pending):
        if (area, pawn) != (event_area, event_pawn) or area != client.expected_zone:
            continue
        operation = uuid.uuid5(client.bridge.input_namespace, f"stock-fire-mode:{epoch}:{sequence}").hex
        try:
            reply = await client.gameplay_action(SET_FIRE_MODE, operation, f"{epoch}@{guid}@{mode}")
        except (OSError, RuntimeError, ValueError) as error:
            if str(error) != "guest_fire_mode_item_missing":
                return
        else:
            if (reply.get("guid"), reply.get("fire_mode")) != (guid, mode):
                return
            client.control.event("native_guest_fire_mode_saved", sequence=sequence, guid=guid, mode=mode)
        if client.zone_epoch != epoch:
            return
        try:
            client.last_game = await client.bridge.command(
                "native-guest-weapon-mode-ack", area, pawn, guid, str(sequence), timeout=2)
        except (OSError, RuntimeError):
            return


async def perform(host, bridge, character: str, operation_id: str, action: str, guid: str, *, seed_kind=None,
                  bandit_fixture: str | None = None) -> dict:
    shot_view = None
    selected_round = None
    underbarrel = False
    same_ammo = False
    if action == "native-guest-weapon-fire" and isinstance(guid, str) and "@" in guid:
        parts = guid.split("@")
        if len(parts) != 3 or parts[1] != host.zone_epoch or bandit_fixture is not None:
            raise party.RuleError("native_guest_weapon_view_unqualified")
        guid, _, view = parts
        underbarrel = view.startswith("loki:")
        shot_view = view[5:] if underbarrel else view
        if not (valid_loki_shot(shot_view) if underbarrel else valid_shot_view(shot_view)):
            raise party.RuleError("native_guest_weapon_view_unqualified")
    elif action == RELOAD and isinstance(guid, str) and "@" in guid:
        parts = guid.split("@")
        same_ammo = parts[-1] == SAME_AMMO
        if same_ammo:
            parts.pop()
        if len(parts) == 4 and parts[2] in {"primary", "loki"} and parts[3] in guest_weapon_profiles.AMMO_BY_PATH:
            selected_round = parts[3]
        elif len(parts) not in (2, 3) or parts[2:] not in ([], ["loki"]):
            raise party.RuleError("native_guest_weapon_view_unqualified")
        if parts[1] != host.zone_epoch:
            raise party.RuleError("native_guest_weapon_view_unqualified")
        guid, underbarrel = parts[0], parts[2:3] == ["loki"]
        if same_ammo and (selected_round is not None or not GUID.fullmatch(guid)):
            raise party.RuleError("native_guest_weapon_view_unqualified")
    fixture = bandit_fixture is not None or action in ("native-guest-weapon-seed", "native-guest-weapon-seed-ammo")
    if (not host.native_guest or (fixture and not host.fixtures) or host.native_profile is None
            or host.transitioning or host.stopping or host.native_checkpoint_unsafe
            or time.monotonic() - host.last_seen > 3 or host.last_game.get("state") != "hosting"):
        raise party.RuleError("native_guest_weapon_unavailable")
    resident_reload = action == RELOAD and getattr(host, "resident_native_host", False) is True
    if resident_reload and not (same_ammo or selected_round and GUID.fullmatch(guid)):
        raise party.RuleError("native_guest_reload_stock_round_required")
    implicit = action == "native-guest-weapon-reload" and guid == "equipped"
    if not implicit and (not isinstance(guid, str) or not GUID.fullmatch(guid)):
        raise party.RuleError("invalid_weapon_guid")
    if not isinstance(operation_id, str) or not party.REQUEST_ID.fullmatch(operation_id):
        raise party.RuleError("invalid_operation_id")
    if seed_kind is not None and (action != "native-guest-weapon-seed" or not isinstance(seed_kind, str) or seed_kind not in SEED_KINDS):
        raise party.RuleError("invalid_guest_weapon_fixture_kind")

    scope = host.native_recipients().get(character)
    if not scope or not scope["connected"]:
        raise party.RuleError("guest_not_active")
    operation = action.removeprefix("native-guest-weapon-")
    if seed_kind is not None:
        extra = (seed_kind,)
    elif shot_view is not None:
        extra = (("loki:" if underbarrel else "") + shot_view,)
    elif selected_round:
        extra = ("loki" if underbarrel else "primary", selected_round)
    else:
        extra = ("loki",) if underbarrel else ()
    if same_ammo:
        extra = (*extra, SAME_AMMO)
    fingerprint = [action, guid, bandit_fixture or ("@".join(extra) if extra else None)]
    mutates = operation != "inspect"
    if mutates:
        for receipt in host.party["receipts"].get(character, []):
            if receipt["id"] == operation_id:
                if receipt["request"] != fingerprint:
                    raise party.RuleError("operation_id_conflict")
                return receipt["result"]
        if host.party["players"].get(character, {}).get("downed") or host.party["wipe"] is not None:
            raise party.RuleError("downed")
        if character in host.party["pending_spawns"]:
            raise party.RuleError("respawn_in_progress")

    source, pawn = host.last_game["map"], scope["pawn"]
    deferred = mutates and (not fixture or operation == "fire") and await native_inventory.retain_guest_save(
        host, bridge, character, pawn,
    )
    if (same_ammo or resident_reload) and not deferred:
        raise party.RuleError("native_guest_reload_memory_scope_unavailable")
    if mutates:
        host.native_checkpoint_unsafe = True
    try:
        if bandit_fixture is None:
            try:
                if action in COMPACT_ACTIONS and not fixture:
                    command = (action, pawn, guid, *extra)
                    if resident_reload:
                        command += (character,)
                    snapshot = await combat_command(bridge, command, operation_id, timeout=5)
                else:
                    snapshot = await bridge.command(action, pawn, guid, *extra, timeout=5)
            except LocalCommandReplyUnavailable as error:
                host.native_checkpoint_unsafe = False
                raise party.RuleError("native_guest_weapon_reply_unavailable") from error
            except RuntimeError as error:
                reason = str(error)
                if not isinstance(error, LocalCommandNotSubmitted) and reason not in _PREFLIGHT_REFUSALS:
                    raise
                if mutates:
                    host.native_checkpoint_unsafe = False
                host.control.event("native_guest_weapon_preflight_refused", action=action, map=source, reason=reason)
                raise party.RuleError(reason) from error
        else:
            try:
                snapshot = await bridge.command("native-bandit-shot-fixture", bandit_fixture, pawn, guid, timeout=5)
            except LocalCommandNotSubmitted as error:
                host.native_checkpoint_unsafe = False
                raise party.RuleError(str(error)) from error
            except RuntimeError as error:
                reason = str(error)
                if reason.startswith(("native_bandit_shot_", "guest_weapon_", "Stock Bandit aim could not be verified")) or reason in {
                    "downed", "The exact enrolled guest or living Bandit is unavailable",
                    "The verified standing guest, stock equipped weapon or living Bandit is unavailable",
                    "The stock Bandit aim geometry is unavailable", "The stock Bandit aim component was unavailable",
                    "No exact stock Bandit line of fire from the qualified staging points",
                }:
                    host.native_checkpoint_unsafe = False
                    raise party.RuleError(reason) from error
                raise
        proof = snapshot.get("native_guest_weapon", {})
        observed_guid = proof.get("guid")
        qualified_guid = (observed_guid == guid if not implicit else
                          isinstance(observed_guid, str) and (
                              GUID.fullmatch(observed_guid) is not None
                              or (observed_guid == guid and proof.get("ok") is False)))
        if (snapshot.get("state") != "hosting" or snapshot.get("map") != source
                or (proof.get("map"), proof.get("action"), proof.get("pawn")) != (source, operation, pawn)
                or not qualified_guid):
            raise RuntimeError("Native guest weapon response did not match the authenticated pawn")
        if proof.get("ok") is not True:
            reason = proof.get("status") or "native_guest_weapon_denied"
            if mutates and reason.startswith("mutation_unverified_"):
                raise RuntimeError(reason)
            if mutates:
                host.native_checkpoint_unsafe = False
            raise party.RuleError(reason)

        actor, stored = proof.get("actor_ammo"), proof.get("stored_ammo")
        camera = proof.get("status") in CAMERA_READBACK_STATES
        old_pipe = proof.get("status") in OLD_PIPE_STATES
        blowtorch = proof.get("status") in BLOWTORCH_STATES
        crowbar = proof.get("status") in CROWBAR_STATES
        spade = proof.get("status") in SPADE_STATES
        if camera:
            status = proof["status"]
            if ((operation != "inspect" and (operation != "equip" or status != "camera_equipped"))
                    or type(stored) is not int or stored not in (-1, 0)
                    or type(actor) is not int or actor != (stored if status == "camera_equipped" else -1)):
                raise RuntimeError("Native guest stock camera equipment did not verify")
        elif old_pipe:
            status = proof["status"]
            if ((operation != "inspect" and (operation != "equip" or status != "old_pipe_equipped"))
                    or actor != -1 or stored != -1 or not native_guest_melee.ordinary_map(source)):
                raise RuntimeError("Native guest stock Old Pipe equipment did not verify")
        elif blowtorch:
            status = proof["status"]
            if (operation not in {"inspect", "equip", "seed"} or operation == "equip" and status != "blowtorch_equipped"
                    or operation == "seed" and seed_kind != "blowtorch" or type(stored) is not int or not 0 <= stored <= 3
                    or type(actor) is not int or actor != (stored if status == "blowtorch_equipped" else -1)):
                raise RuntimeError("Native guest stock blowtorch and fuel did not verify")
        elif crowbar:
            if (operation not in {"inspect", "equip", "seed"}
                    or operation == "equip" and proof["status"] != "crowbar_equipped"
                    or operation == "seed" and seed_kind != "crowbar" or actor != -1 or stored != -1):
                raise RuntimeError("Native guest stock crowbar did not verify")
        elif spade:
            if ((operation != "inspect" and (operation != "equip" or proof["status"] != "spade_equipped"))
                    or actor != -1 or stored != -1):
                raise RuntimeError("Native guest stock shovel equipment did not verify")
        elif operation == "seed-ammo":
            if proof.get("status") not in ("seeded", "present"):
                raise RuntimeError("The stock guest reserve fixture did not verify the exact ammo GUID")
        elif underbarrel:
            if (proof.get("status") != "underbarrel_equipped" or type(actor) is not int or type(stored) is not int
                    or not 0 <= stored <= 4 or actor != stored or proof.get("ammo_class") not in LOKI_AMMO):
                raise RuntimeError("Native guest underbarrel ammunition did not verify")
        elif (proof.get("status") not in READBACK_STATES or type(stored) is not int or stored < 0
              or type(actor) is not int or actor != (stored if proof["status"] == "equipped" else -1)):
            raise RuntimeError("Native guest stock weapon ammunition did not verify")
        equipped = snapshot.get(EQUIPPED, {}).get(pawn, {})
        compact = REPLY_BYTES in snapshot
        if compact and (equipped.get("guid") != observed_guid
                        or equipped.get("underbarrel_rounds" if underbarrel else "rounds") != stored):
            raise RuntimeError("The stock weapon reply did not verify the exact equipped magazine")
        if operation == "fire":
            shot_kind = equipped.get("kind") if equipped.get("guid") == guid else None
            ammo_class = equipped.get("ammo_class")
            mounted = (LOKI_AMMO[proof["ammo_class"]] if underbarrel else
                       guest_weapon_profiles.AMMO_BY_PATH[ammo_class] if valid_mounted_ammo(shot_kind, ammo_class) else None)
            expected_projectiles = mounted.projectile_count if mounted else PROJECTILES_PER_ROUND.get(shot_kind, 1)
            projectile_count = proof.get("projectiles")
            if (proof["status"] != ("underbarrel_equipped" if underbarrel else "equipped") or type(proof.get("before")) is not int
                    or proof.get("after") != stored or proof["before"] - stored != 1
                    or type(projectile_count) is not int or projectile_count != expected_projectiles):
                raise RuntimeError("The stock shot did not verify its guest-owned projectile count and one round debit")
        if operation == "reload":
            before, reserve_before, reserve_after = (proof.get(key) for key in ("before", "reserve_before", "reserve_after"))
            if (proof["status"] != ("underbarrel_equipped" if underbarrel else "equipped") or proof.get("after") != stored
                    or any(type(amount) is not int for amount in (before, reserve_before, reserve_after))
                    or not 0 <= before < stored or not 0 <= reserve_after < reserve_before
                    or stored - before != reserve_before - reserve_after
                    or selected_round is not None and proof.get("ammo_class") != selected_round):
                raise RuntimeError("Stock reserve ammunition did not move exactly into the guest magazine")
            if same_ammo or resident_reload:
                try:
                    reload_transfer(proof)
                except ValueError as error:
                    proof.pop("transfer", None)
                    host.control.event("native_guest_reload_transfer_unavailable", operation_id=operation_id,
                                       reason=str(error))

        if compact:
            host.last_game = bridge.remember_local_guest_weapon(host.last_game, snapshot, pawn)
        else:
            host.last_game, host.last_seen = snapshot, time.monotonic()
        result = {"native_guest_weapon": dict(proof, kind="camera", class_path=CAMERA_PATH) if camera else proof}
        if compact:
            result[REPLY_BYTES] = snapshot[REPLY_BYTES]
        if snapshot.get(REPLY_RECOVERED):
            result[REPLY_RECOVERED] = True
        if shot_view is not None:
            geometry, _, contact = shot_view.partition("|")
            direction, has_geometry, points = geometry.partition(";")
            result["native_guest_trigger_direction"] = direction
            if has_geometry:
                eye, target, *muzzle = points.split(";")
                result["native_guest_trigger_view"] = {"eye": eye, "target": target, **({"muzzle": muzzle[0]} if muzzle else {})}
            if contact:
                actor, point = contact.split("|")
                result["native_guest_trigger_view"]["contact"] = {"actor": actor, "point": point}
        if old_pipe:
            result["native_guest_weapon"] = dict(proof, kind=native_guest_melee.KIND, class_path=OLD_PIPE)
        if blowtorch:
            result["native_guest_weapon"] = dict(proof, kind="blowtorch", class_path=BLOWTORCH_PATH)
        if crowbar:
            result["native_guest_weapon"] = dict(proof, kind="crowbar", class_path=CROWBAR_PATH)
        if spade:
            result["native_guest_weapon"] = dict(proof, kind="spade", class_path=SPADE_PATH)
        if bandit_fixture is not None:
            aim = snapshot.get("native_bandit_aim", {})
            if (aim.get("map"), aim.get("bandit"), aim.get("pawn")) != (source, bandit_fixture, pawn):
                raise RuntimeError("The stock Bandit shot did not verify the exact aim receipt")
            result["native_bandit_aim"] = aim
        if mutates:
            if deferred:
                candidate = host.party.copy()
                candidate["receipts"] = host.party["receipts"].copy()
                candidate["receipts"][character] = list(candidate["receipts"].get(character, ()))
            else:
                candidate = party.load_party(host.party)
            receipts = candidate["receipts"].setdefault(character, [])
            receipts.append({"id": operation_id, "request": fingerprint, "result": result})
            del receipts[:-party.RECENT_ACTIONS]
            if not deferred:
                await host.checkpoint_native(bridge, candidate, require_guest_frames=frozenset({character}))
            host.party = candidate
            host.native_checkpoint_unsafe = False
        return result
    except (OSError, RuntimeError, ValueError) as error:
        if host.native_checkpoint_unsafe:
            host.session_stop_reason = "native_guest_weapon_verification_failed"
            host.control.event("native_guest_weapon_verification_failed", action=action, map=source, reason=str(error))
            host.stopping = True
        raise

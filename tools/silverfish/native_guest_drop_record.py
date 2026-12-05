"""Validate the durable ledger for shared native stock inventory drops."""

import math
import re

from .authored_loot import valid_item_transform
from .content_paths import actor_package, item_class_name, named_actor
from .guest_weapon_profiles import MAX_TAKE_AMMO_ROUNDS, NINE_MM_BALL, STOCK_AMMO
from .native_guest_consumable import MEALS, MISSING_CONTACT_ENTRY, RESULT as CONSUMABLE_RESULTS
from .native_gold import valid_guid
from .native_map_preflight import valid_campaign_package
from .party import REQUEST_ID
from .travel import CROSSROADS, OBSERVATORY


STATE = "native_guest_stack_drops"
PICKUP_ACTION = "native-guest-stack-reclaim"
CAPABILITY = "native_guest_stack_drop_capability"
GENERIC_CAPABILITY = "native_generic_inventory_drop"
STOCK_ACTION_ROW = "native-inventory-stock-action"
STOCK_ACTION_KEY = "native_inventory_stock_action"
ITEM = NINE_MM_BALL.item_path
LIGHT_PISTOL = "/Game/Classes/Weapons/Wep_LightPistol.Wep_LightPistol_C"
FARMHOUSE_PACKAGE = "/Game/Classes/Items/Key_Items/Package_Item_FarmHouse.Package_Item_FarmHouse_C"
STACKABLE = {
    **dict.fromkeys((ammo.item_path for ammo in STOCK_AMMO), True),
    **dict.fromkeys((food.class_path for food in MEALS.values()), True),
    LIGHT_PISTOL: False,
}
_LEGACY_ITEMS = {path.rsplit(".", 1)[1]: path for path in STACKABLE}
MAX_DROPS = 128
MAX_ACTIVE = 4
MAX_ACTIVE_ENEMY_PER_MAP = 48
LEGACY_MAX_QUANTITY = 200
WORN_DROP_ENTRIES = ("worn_drop_context_menu", "worn_drop_ctrl_click", "worn_drop_drag_to_floor")
QUICK_DROP_ENTRIES = ("quick_drop_context_menu", "quick_drop_ctrl_click", "quick_drop_drag_to_floor")
_RECORD_FIELDS = {"owner", "guid", "quantity", "class_path", "map", "location", "claim_id"}
_MERGE_FIELDS = {"inventory_guid", "stack_merge"}


def valid_id(value) -> bool:
    return isinstance(value, str) and REQUEST_ID.fullmatch(value) is not None


def stock_drop_reference(guid: str) -> str:
    return f"stock:{guid}"


def parse_stock_action(fields, game):
    _, area, pawn, epoch, sequence, entry, guid, count, expected, *layout = fields
    if ((game.get("state"), game.get("map"), game.get("pawns", {}).get("local", {}).get("name"))
            != ("connected", area, pawn) or not valid_id(epoch)
            or not re.fullmatch(r"[1-9][0-9]{0,15}", sequence) or int(sequence) >= 2**53
            or not all(re.fullmatch(r"(?:0|[1-9][0-9]{0,9})", value) for value in (count, expected))):
        raise ValueError("Invalid stock backpack request scope")
    amount, before = int(count), int(expected)
    mode = {"sort": "sort", "split": "split", "merge": "merge", "take-ammo": "unload", "equip": "equip", "unequip": "unequip",
            "context_menu": "drop", "ctrl_click": "drop"}.get(entry)
    if entry in WORN_DROP_ENTRIES:
        mode = "worn-drop"
    elif entry in QUICK_DROP_ENTRIES:
        mode = "quick-drop"
    if mode is None and entry.startswith("use-") and f"native-guest-{entry[4:]}" in CONSUMABLE_RESULTS:
        mode = "use"
    if (mode is None or (guid != "-" and not valid_guid(guid)) or (guid == "-") != (mode == "sort")
            or (mode == "sort" and amount != 0) or (mode in ("use", "equip", "unequip") and amount != 1)
            or (mode == "drop" and not 1 <= amount <= LEGACY_MAX_QUANTITY)
            or (mode == "split" and not 0 < amount < before < 2**31)
            or (mode == "merge" and (not 0 < amount or not 0 < before or amount + before >= 2**31 or len(fields) != 10))
            or (mode == "unload" and not 1 <= amount == before <= MAX_TAKE_AMMO_ROUNDS)
            or (mode == "equip" and not 0 <= before <= 10)
            or (mode == "unequip" and not 1 <= before <= 10)
            or (mode == "worn-drop" and (amount != 1 or before not in (9, 10)))
            or (mode == "quick-drop" and (amount != 1 or not 1 <= before <= 8))
            or (mode not in ("split", "merge", "unload", "equip", "unequip", "worn-drop", "quick-drop")
                and before not in ((0, 1) if entry == MISSING_CONTACT_ENTRY else (0,)))):
        raise ValueError("Invalid stock backpack operation")
    result = dict(area=area, pawn=pawn, epoch=epoch, sequence=int(sequence), entry=entry, guid=guid,
                  count=amount, expected=before, mode=mode)
    if layout and layout[0]:
        preview = layout[0]
        if (mode == "sort" and preview == "sorted" or mode == "drop" and preview == "dropped"
                or mode == "equip" and 1 <= before <= 10 and (preview == "-" or valid_guid(preview) and preview != guid)
                or mode in ("split", "merge", "unload") and valid_guid(preview) and preview != guid):
            result["layout_preview"] = preview
        elif mode == "unequip" and re.fullmatch(r"(?:-1|[0-9]{1,10})", preview) and int(preview) < 2**31:
            result["layout_preview"] = int(preview)
        else:
            raise ValueError("Invalid local backpack result")
    if len(layout) > 1:
        if result.get("layout_preview") != "dropped" or len(layout) not in (4, 5):
            raise ValueError("Invalid local drop origin")
        position = list(map(float, layout[1:4]))
        if not valid_position(position):
            raise ValueError("Invalid local drop origin")
        result["drop_origin"] = position
        if len(layout) == 5:
            if not valid_quantity(layout[4], amount):
                raise ValueError("Invalid local drop item class")
            result["drop_class"] = layout[4]
    return result


def valid_position(value) -> bool:
    return (type(value) is list and len(value) == 3
            and all(type(axis) in (int, float) and abs(axis) <= 1e7 and math.isfinite(axis) for axis in value))


def supported_map(area) -> bool:
    return valid_campaign_package(area) and not area.startswith("/Game/Classes/Maps/PlaytestMap_")


def pawn_matches(area, name) -> bool:
    return supported_map(area) and named_actor(area, name, "Player_FP_C")


def actor_class_path(area, name) -> str | None:
    if isinstance(name, str):
        actor_class = name.partition(" ")[0]
        if (path := _LEGACY_ITEMS.get(actor_class)) and supported_map(area) and named_actor(area, name, actor_class):
            return path
    return None


def actor_matches(area, name, class_path=None, *, streamed=False) -> bool:
    if class_path is None:
        return actor_class_path(area, name) is not None
    actor = item_class_name(class_path)
    if not actor or not supported_map(area) or not isinstance(name, str):
        return False
    if named_actor(area, name, actor):
        return True
    if not streamed:
        return False
    # The native host has already matched this exact level to the current world.
    observed_class, _, path = name.partition(" ")
    leaf = path.rsplit(".", 1)[-1]
    prefix = f"{actor}_"
    return (observed_class == actor and actor_package(path) not in (None, area) and leaf.startswith(prefix)
            and re.fullmatch(r"[0-9]{1,10}", leaf[len(prefix):]) is not None)


def pickup_flag_matches(area, class_path, key, actor=None) -> bool:
    actor_class = item_class_name(class_path)
    if not actor_class or not isinstance(key, str) or len(key) > 384 or not supported_map(area):
        return False
    world = area.rsplit("/", 1)[-1]
    if actor is not None:
        return actor_matches(area, actor, class_path, streamed=True) and key == f"{actor.rsplit('.', 1)[-1]}-{world}-"
    return re.fullmatch(rf"{re.escape(actor_class)}_[0-9]{{1,10}}-{re.escape(world)}-", key) is not None


def farmhouse_birth(area, class_path, flag) -> bool:
    return bool(flag and area == CROSSROADS and class_path == FARMHOUSE_PACKAGE)


def valid_class(path) -> bool:
    return item_class_name(path) is not None


def valid_quantity(path, count) -> bool:
    if not valid_class(path) or type(count) is not int:
        return False
    # Stock item rows store the stack count in a signed 32-bit Ammo field.
    return 1 <= count <= (2**31 - 1 if STACKABLE.get(path, True) else 1)


def claimed_by(row: dict) -> str | None:
    if row["claim_id"] is None:
        return None
    return row["claimed_by"]


def active_frames(data: dict, members) -> list[dict]:
    """Return only unclaimed escrow generations and validate durable operation identities."""
    drops = data.get(STATE, {})
    if type(drops) is not dict or len(drops) > MAX_DROPS + 1:
        raise ValueError("Invalid stock stack drop ledger")
    slots, operations, active_guids = set(), set(), set()
    frames = []
    player_active = {}
    enemy_active = {}
    pickup_flags = set()
    farmhouse = False
    for drop_id, row in drops.items():
        if (not valid_id(drop_id) or type(row) is not dict or not isinstance(row.get("owner"), str)
                or (row["owner"] != "host" and row["owner"] not in members)):
            raise ValueError("Invalid stock stack drop identity or owner")
        owner, claim_id = row["owner"], row.get("claim_id")
        fields = _RECORD_FIELDS | ({"escrow"} if claim_id is None else set())
        enemy = "enemy" in row
        if enemy:
            if row["enemy"] is not True or owner != "host" or claim_id is not None:
                raise ValueError("Invalid stock enemy drop owner or state")
            fields.add("enemy")
        flag = row.get("pickup_flag")
        protected = farmhouse_birth(row.get("map"), row.get("class_path"), flag)
        if "pickup_flag" in row:
            if (not enemy or not pickup_flag_matches(row.get("map"), row.get("class_path"), flag)
                    or flag in pickup_flags or (protected and farmhouse)):
                raise ValueError("Invalid stock buried pickup flag")
            fields.add("pickup_flag")
            pickup_flags.add(flag)
            farmhouse |= protected
        if "transform" in row:
            if not valid_item_transform(row["transform"]):
                raise ValueError("Invalid stock stack drop settled transform")
            fields |= {"transform"}
        if claim_id is not None:
            fields |= {"claimed_by"}
        if claim_id is not None and _MERGE_FIELDS.intersection(row):
            fields |= _MERGE_FIELDS
        if ((owner, drop_id) in operations or (claim_id is not None and not valid_id(claim_id))
                or row.keys() != fields
                or not valid_guid(row.get("guid")) or not valid_quantity(row.get("class_path"), row.get("quantity"))
                or not supported_map(row.get("map")) or not valid_position(row.get("location"))):
            raise ValueError("Invalid stock stack drop payload")
        operations.add((owner, drop_id))
        if claim_id is not None:
            if "stack_merge" in row:
                from . import native_loot

                merge, destination = row["stack_merge"], row["inventory_guid"]
                if (type(merge) is not dict or merge.keys() != {"amount", "before", "after"}
                        or STACKABLE.get(row["class_path"]) is False):
                    raise ValueError("Invalid stock stack drop merge")
                try:
                    native_loot.verified_stack_merge(
                        dict(merge, guid=row["guid"], inventory_guid=destination), row["guid"], row["quantity"],
                    )
                except RuntimeError as error:
                    raise ValueError("Invalid stock stack drop merge") from error
            claimant = claimed_by(row)
            if not isinstance(claimant, str) or (claimant != "host" and claimant not in members):
                raise ValueError("Invalid stock stack drop claimant")
            if (claimant, claim_id) in operations:
                raise ValueError("Repeated stock stack drop operation identity")
            operations.add((claimant, claim_id))
            continue
        frame = row["escrow"]
        if protected:
            within_capacity = True
        elif enemy:
            enemy_count = enemy_active[row["map"]] = enemy_active.get(row["map"], 0) + 1
            within_capacity = enemy_count <= MAX_ACTIVE_ENEMY_PER_MAP
        else:
            player_count = player_active[row["map"]] = player_active.get(row["map"], 0) + 1
            within_capacity = player_count <= MAX_ACTIVE
        if (not within_capacity or type(frame) is not dict or frame.get("map") != row["map"]
                or not isinstance(frame.get("slot"), str) or frame["slot"] in slots
                or row["guid"] in active_guids):
            raise ValueError("Invalid or duplicate stock stack drop escrow")
        slots.add(frame["slot"])
        active_guids.add(row["guid"])
        frames.append(frame)
    if len(drops) > MAX_DROPS and not farmhouse:
        raise ValueError("Invalid stock stack drop ledger capacity")
    return frames


def visible(row: dict, drop_id: str) -> dict:
    return {"drop_id": drop_id, **{key: row[key] for key in ("owner", "guid", "quantity", "class_path", "map")},
            "location": list(row["location"])}

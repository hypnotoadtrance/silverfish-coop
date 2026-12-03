"""Commit a Blue Cube use and the host's resolved stock rest destination."""

import re

from . import native_map_preflight, party
from .content_paths import actor_package
from .native_gold import valid_guid
from .travel import BOROUGH, CITY, DEAD_BRIDGE, LAKE, OBSERVATORY, PLAYTEST_MAPS, RUIN_FIELDS, SCAV_BAR


_OBJECT_NAME = re.compile(r"[A-Za-z0-9_]{1,96}")
BED_IDS = {
    BOROUGH: "SavePoint_BP_C_1-Borough-",
    CITY: "SavePoint_BP_C_1-City_01_P-",
    DEAD_BRIDGE: "SavePoint_BP_C_1-DeadBridge_P-",
    LAKE: "SavePoint_BP_C_1-Lake_01_P-",
    OBSERVATORY: "SavePoint_BP_C_3-Observitory_P-",
    RUIN_FIELDS: "SavePoint_BP_C_1-RuinFeilds_P-",
    SCAV_BAR: "SavePoint_BP_C_1-Shop_ScavBar_P-",
    "/Game/Classes/Maps/Maps_OverWorld/DeadEnd_01_P": "SavePoint_BP_C_1-DeadEnd_01_P-",
    "/Game/Classes/Maps/Maps_OverWorld/SouthEast_Road_P": "SavePoint_BP_C_1-SouthEast_Road_P-",
    "/Game/Classes/Maps/Maps_OverWorld/StoneMaze_P": "SavePoint_BP_C_1-StoneMaze_P-",
    "/Game/Classes/Maps/Maps_SafeZones/ArtifactForge_P": "SavePoint_BP_C_1-ArtifactForge_P-",
}


def valid_rest(source: str, destination: str, bed: str) -> bool:
    if not native_map_preflight.valid_campaign_package(source) or source in PLAYTEST_MAPS:
        return False
    return (bed == "" and destination == OBSERVATORY) or bool(bed_name(destination, bed))


def _placed_actor_path(path):
    if package := actor_package(path):
        owner, _, name = path.partition(":PersistentLevel.")
        export = owner.split(".", 1)[1]
        if not _OBJECT_NAME.fullmatch(export) or not _OBJECT_NAME.fullmatch(name):
            return None
        return package, export, name
    return None


def rest_start_name(bed):
    if not isinstance(bed, str):
        return None
    prefix, separator, name = bed.partition(":")
    return name if prefix == "start" and separator and _OBJECT_NAME.fullmatch(name) else None


def bed_name(destination, bed):
    if (not native_map_preflight.valid_campaign_package(destination)
            or destination in PLAYTEST_MAPS or not isinstance(bed, str) or len(bed) > 256):
        return None
    if bed.startswith("/"):
        placed = _placed_actor_path(bed)
        return placed[2] if placed and placed[0] != destination else None
    if start := rest_start_name(bed):
        return start
    level = destination.rsplit("/", 1)[1]
    name, suffix, tail = bed.partition("-")
    if len(bed) <= 160 and suffix and tail == level + "-" and _OBJECT_NAME.fullmatch(name):
        return name
    return None


def bed_actor(destination, actor):
    if (not native_map_preflight.valid_campaign_package(destination)
            or destination in PLAYTEST_MAPS or not isinstance(actor, str) or len(actor) > 512):
        return None
    actor_class, separator, path = actor.partition(" ")
    placed = _placed_actor_path(path)
    if not separator or not _OBJECT_NAME.fullmatch(actor_class) or not placed:
        return None
    package, export, name = placed
    level = destination.rsplit("/", 1)[1]
    if package == destination and export != level:
        return None
    bed = f"{name}-{level}-" if package == destination else path
    if bed_name(destination, bed):
        return level, bed, actor
    return None


def alternate_actor(destination, bed, actor):
    prefix = "LevelExit_Spawn_BP_C "
    placed = _placed_actor_path(actor[len(prefix):]) if actor.startswith(prefix) else None
    if not placed:
        return False
    owner = placed[:2]
    if owner == (destination, destination.rsplit("/", 1)[1]):
        return True
    primary = _placed_actor_path(bed)
    return primary is not None and owner == primary[:2]


def fallback_start_actor(bed, actor, *, destination=None):
    actor_class, _, path = actor.partition(" ")
    placed = _placed_actor_path(path)
    if not _OBJECT_NAME.fullmatch(actor_class) or not placed:
        return False
    package, export, name = placed
    start = rest_start_name(bed)
    if not start and (not isinstance(bed, str) or not bed.startswith("/")):
        return False
    return ((destination is None or package == destination) and package.rsplit("/", 1)[1] == export
            and bool(bed_name(package, bed)) and (not start or name == start))


def saved_rest(level: object, bed: object) -> dict | None:
    if bed_name(level, bed):
        return {"destination": level, "bed": bed}
    for destination, expected in BED_IDS.items():
        if level in (destination, destination.rsplit("/", 1)[1]) and bed == expected:
            return {"destination": destination, "bed": expected}
    return None


def ledger(state: dict) -> dict:
    value = state.get("blue_transport", {"pending": None, "spent": {}})
    if (type(value) is not dict or set(value) != {"pending", "spent"} or type(value["spent"]) is not dict
            or any(not valid_guid(guid) or receipt not in ("committed", "arrived")
                   for guid, receipt in value["spent"].items())):
        raise ValueError("Invalid Blue Cube travel ledger")
    pending = value["pending"]
    committed = [guid for guid, receipt in value["spent"].items() if receipt == "committed"]
    if (pending is None and committed) or (pending is not None and (
        type(pending) is not dict or set(pending) != {"guid", "source", "destination", "bed"}
        or not valid_guid(pending["guid"]) or committed != [pending["guid"]]
        or not valid_rest(pending["source"], pending["destination"], pending["bed"])
    )):
        raise ValueError("Invalid pending Blue Cube travel")
    return value


def begin(state: dict, guid: str, source: str, destination: str, bed: str) -> dict:
    current = ledger(state)
    if not valid_guid(guid) or not valid_rest(source, destination, bed):
        raise ValueError("Invalid Blue Cube itinerary")
    if guid in current["spent"]:
        raise ValueError("blue_already_spent")
    if current["pending"]:
        raise ValueError("blue_travel_pending")
    candidate = party.load_party(state)
    updated = candidate.setdefault("blue_transport", {"pending": None, "spent": {}})
    updated["pending"] = {"guid": guid, "source": source, "destination": destination, "bed": bed}
    updated["spent"][guid] = "committed"
    return candidate


def arrive(state: dict, guid: str, destination: str) -> dict:
    pending = ledger(state)["pending"]
    if not pending or pending["guid"] != guid or destination != pending["destination"]:
        raise ValueError("Blue Cube arrival does not match its committed travel")
    candidate = party.load_party(state)
    updated = candidate["blue_transport"]
    updated["pending"] = None
    updated["spent"][guid] = "arrived"
    return candidate

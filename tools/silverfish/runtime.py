"""Stage a private game copy and exchange bounded local messages with UE4SS."""

from __future__ import annotations

import asyncio
from collections import deque
import contextlib
from contextvars import ContextVar
from functools import lru_cache
import hashlib
import json
import math
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import socket
import stat
import subprocess
import tempfile
import time
import uuid

from .content_paths import asset_name, item_class_name, named_actor
from .guest_request_scope import mark_effect, unstarted_refusal
from .native_gold import GoldRequest, INVENTORY_ENTRIES, valid_guid
from . import native_finite_shop, native_resident_barter, native_resident_barter_guest, native_rest, native_rewards, native_shop_view
from .native_finite_shop import parse_item as parse_finite_shop_item, parse_summary as parse_finite_shop_summary
from . import native_board_contract, native_broker, native_stock_quest_journal
from . import native_authored_pickup, native_borough_barter, native_dead_drop, native_ladder, native_dialogue, native_downed_markers, native_enemy_shells, native_flood_jammer, native_mosby_station_view, native_mosby_tape
from . import native_npc_barter
from . import native_cistern_lockpick, native_datasilo_door, native_datasilo_lift, native_mindcore, native_mindcore_carry, native_mindcore_fixture, native_mindcore_view
from . import native_resident_scientist, native_resident_tape
from . import native_sealed_package
from . import native_dust_cabinet, native_savlo_locker
from . import native_guest_weapon, native_inventory, native_inventory_layout, native_sewer_barter, native_stash
from . import native_resident_sewer
from . import native_guest_drop_projection, native_guest_drop_record, native_guest_stack_drop
from . import native_crate_outcome, native_loot, native_pickup_audio, native_world_loot
from . import native_loose_pickup, native_resident_inventory_drop, native_resident_placed_pickup
from . import native_mushrooms, native_critters
from . import native_prop_carry, native_resident_bags, native_resident_party, native_resident_wipe
from . import native_flare
from . import native_stock_enemy_drops
from . import native_flashlight, native_lantern, native_stock_door, native_stock_switch
from . import native_player_avatar, native_wallet, native_inventory_grant, native_stock_reputation
from . import native_weapon_fire_view
from . import native_damage_feedback, native_guest_clock, native_storm_ambience, native_weather_view
from . import native_footsteps, native_voice
from . import party_hud
from . import resident_avatar
from . import native_anomaly_effects, native_exit_walls
from . import native_destructibles
from . import native_drum_fire
from .native_guest_creator import valid_profile
from . import native_host_stack_drop
from . import native_black_box
from . import native_spratt
from . import native_spratt_fixture
from . import native_subway_valve
from . import native_prototype_drill
from . import native_kill_volume
from . import native_guest_consumable
from . import native_resident_combat, native_resident_consumable, native_resident_passives
from .native_guest_consumable import STOCK_CONSUMABLES, RESULT as CONSUMABLE_RESULT, STARTER_BAG, parse_meal, parse_starter_bag
from .native_computer_board import PREFIXES as COLLECTION_PREFIXES
from .native_guest_npc import parse_bandit
from .enemy_loot_profiles import BY_ACTOR as ENEMY_LOOT_ACTORS
from .native_host_save import SLOT
from .native_map_preflight import STOCK_REPLY as NATIVE_MAP_STOCK_REPLY, parse_stock_reply as parse_map_stock_reply, valid_campaign_package
from . import native_smg_hold
from .guest_weapon_profiles import AMMO_BY_PATH
from .native_guest_weapon import (
    BARREL_MODES, FIRE_CLASSES, FIRE_MODES, LOKI_AMMO, LOKI_KINDS, PRIMARY_KINDS,
    valid_mounted_ammo, valid_primary_shot, valid_shot_view,
)
from .native_guest_armor import parse as parse_guest_armor
from .native_guest_armor import DISGUISE_PROBE, parse_recognition
from . import native_guest_melee
from . import native_host_dig, native_host_dig_live, native_package_handoff_journal
from . import native_title_entry
from .native_host_landmine import parse as parse_host_landmine
from .authored_routes import AUTHORED_ROUTES, AuthoredRoute
from .authored_loot import (CRATES as AUTHORED_CRATES, CRATE_NAMES_BY_INDEX, crate_area, loot_capacity, random_lid, runtime_crate,
                            valid_item_transform, valid_lid_angle, lockable_container)
from .native_matrix import (MatrixRequest, STOCK_BODY_LIMIT as MATRIX_BODY_LIMIT,
                            STOCK_BODY_OPERATIONS as MATRIX_BODY_OPERATIONS, STOCK_COMMAND as MATRIX_STOCK,
                            STOCK_TRAVEL as MATRIX_TRAVEL, STOCK_ARRIVAL as MATRIX_ARRIVAL,
                            parse_report as parse_matrix_report, parse_request as parse_matrix_request,
                            parse_stock_reply as parse_matrix_stock_reply)
from .native_quest_catalog import parse as parse_quest_catalog
from .native_roster import Assignment
from .travel import CROSSROADS, SCIENTIST_SHOP
from . import udp_ownership
from .local_bridge import CRATE_OUTCOME_INPUT_LIMIT, INPUT_CAPACITY, SPATIAL_CUE_RECEIPT_BYTES
from .local_bridge import LocalCommandInvalidPayload, LocalCommandNotSubmitted, LocalCommandReplyUnavailable

REPO = Path(__file__).resolve().parents[2]
MOD_VERSION = re.compile(r"[A-Za-z0-9][A-Za-z0-9_.-]{0,63}")
AUTHORED_PICKUP_TARGETS = frozenset(source.encode("ascii") for source in native_authored_pickup.SOURCES)
SHIPPING = Path("SilverFish/Binaries/Win64/SilverFish-Win64-Shipping.exe")
PAKS = Path("SilverFish/Content/Paks")
STARTUP_MOVIES = frozenset(Path("SilverFish/Content/Movies") / name for name in (
    "PendrakeLogo_v3.mp4", "PhotoWarning.mp4", "SP_Logo_Quiet.mp4", "UE4_Startup_Moving_Logo_1088_60.mp4",
))
JAMMER_ROWS = {
    spec.command(verb): (spec, verb)
    for spec in native_flood_jammer.CONTRACTS.values()
    for verb in ("", "reputation", "objective", "aim", "projection", "pose")
}
WORLD_WEATHER_FIELDS = ("fog_density", "fog_falloff", "cloud_bottom_km", "cloud_height_km", "cloud_density_offset")
MANIFEST = Path("Manifest_NonUFSFiles_Win64.txt")
STOCK_PACKAGES = ("SilverFish-Windows.pak", "SilverFish-Windows.utoc",
                  "SilverFish-Windows.ucas", "global.utoc", "global.ucas")
STOCK_BUILD_FILES = (SHIPPING, *(PAKS / name for name in STOCK_PACKAGES))
QUALIFIED_GAME_BUILD = "8682dc057e1b38738862760a8c3b848a837c81d72c0e6ddffa3b7f963960374d"
STOCK_ARCHIVE = PAKS / "SilverFish-Windows.ucas"
SHARED_MEDIA = {
    Path("SilverFish/Content/Music/Radio"): ".wav",
    Path("SilverFish/Content/Movies/TV_Clips"): ".mov",
}
MAP = "/Game/Classes/Maps/PlaytestMap_01"
MENU = "/Game/Classes/Maps/MainMenu_P"
CPP_MOD_NAME = "SilverfishCoopNative"
CPP_RUNTIME_DLL = Path("ue4ss/UE4SS.dll")
CPP_ADDON_DLL = Path(f"ue4ss/Mods/{CPP_MOD_NAME}/dlls/main.dll")
GUEST_UI_MEMORY = "native_guest_ui_memory"
NATIVE_RESIDENT_GUEST_STATUS = "native_resident_guest_status"
NATIVE_RESIDENT_HOST_STATUS = "native_resident_host_status"
NATIVE_RESIDENT_TITLE_STATUS = "native_resident_title_status"
_NATIVE_RESIDENT_STATUS_MARKERS = {
    "native-resident-guest-status": NATIVE_RESIDENT_GUEST_STATUS,
    "native-resident-host-status": NATIVE_RESIDENT_HOST_STATUS,
    "native-resident-title-status": NATIVE_RESIDENT_TITLE_STATUS,
}
_NATIVE_RESIDENT_HOST_DEPARTURES = {
    "native-resident-host-travel", native_resident_wipe.TRAVEL,
    "native-resident-host-scripted-travel", "native-resident-host-dream-travel", MATRIX_TRAVEL,
}
_NATIVE_RESIDENT_ACTIONS = {
    "native-resident-guest-select", "native-resident-guest-join",
    "native-resident-guest-return", "native-resident-guest-release", "native-resident-guest-fade",
    "native-resident-host-select", "native-resident-host-resume",
    "native-resident-host-return", "native-resident-host-release",
    "native-resident-host-friendly-fire",
    "native-resident-host-creator-open", "native-resident-host-creator-fixture",
    "native-resident-host-travel-release",
}
_NATIVE_HOST_GUEST_SAVE_ACTIONS = {
    "native-guest-bind-exact", "native-guest-save-retain", "native-guest-save-capture",
    "native-guest-save-capture-retained", "native-guest-save-release-retained",
}
GUEST_UI_PROJECTION_BYTES = "native_guest_ui_projection_reply_bytes"
GUEST_UI_MAX_BYTES = 20_000
GUEST_INVENTORY_BOOTSTRAP_MAX_BYTES = 36 * 1024 * 1024
_GUEST_INVENTORY_CAPTURE = "native-guest-inventory-bootstrap-capture"
_GUEST_INVENTORY_APPLY = "native-guest-inventory-bootstrap-apply"
_GUEST_INVENTORY_REPLY = "native-guest-inventory-bootstrap-reply"
GUEST_HEALTH_PROJECT = "native-guest-health-project"
GUEST_HEALTH_REPLY = "native-guest-health-reply"
GUEST_HEALTH_PROJECTED = "stock co-op guest health projected"
GUEST_VITALS = "native_guest_vitals"
GUEST_VITAL_FIELDS = ("food", "regen", "stim", "fatigue", "intox", "sickness", "rads")
_GUEST_UI_MAX_ROWS = 128
_GUEST_UI_REPLY = "\nnative-guest-ui-body\t"
_GUEST_UI_READ_REPLY = "native-guest-ui-read-reply"
_GUEST_UI_PROJECT_REPLY = "native-guest-ui-project-reply"
_GUEST_UI_BYTES = re.compile(rb"[\t\n -~]+")
MOD_SCRIPTS = Path("ue4ss/Mods/SilverfishCoop/Scripts")
DEATH_PATCH = "zzzz_SilverfishCoop_Death_P"
DEATH_PATCH_HASHES = {
    ".pak": "75e7144577253917f6da7312ef5e585b12fb728226a22b0938323751a6b555cd",
    ".ucas": "26ccbb17669b9de03bef98b1fc552a91cc430b7530a9baca93f0cad6addae5b4",
    ".utoc": "d34b8791c49c88c4d81e7fff3aeefbf29e1c27c60c179c999bd45464e9321f4d",
}


def write_text(path: Path, data: str, *, newline: str | None = None) -> None:
    """Publish a complete file on the same volume; retry Windows sharing races."""
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_name(f".{path.name}.{uuid.uuid4().hex}.tmp")
    try:
        temporary.write_text(data, encoding="utf-8", newline=newline)
        for attempt in range(5):
            try:
                temporary.replace(path)
                mark_effect("file_publication")
                return
            except PermissionError:
                if attempt == 4:
                    raise
                time.sleep(0.01)
    finally:
        temporary.unlink(missing_ok=True)


def write_json(path: Path, value: object) -> None:
    write_text(path, json.dumps(value, ensure_ascii=True, allow_nan=False) + "\n")


def read_json(path: Path, limit: int = 1_048_576) -> dict:
    for attempt in range(5):
        try:
            with path.open("rb") as source:
                data = source.read(limit + 1)
            break
        except PermissionError:
            if attempt == 4:
                raise
            time.sleep(.01)
    if len(data) > limit:
        raise ValueError("JSON file exceeds its size limit")
    result = json.loads(data)
    if not isinstance(result, dict):
        raise ValueError("Expected a JSON object")
    return result


def _manifest_paths(source: Path) -> list[Path]:
    files = [PAKS / name for name in STOCK_PACKAGES]
    for line in (source / MANIFEST).read_text(encoding="utf-8-sig").splitlines():
        if not line.strip():
            continue
        asset = PurePosixPath(line.partition("\t")[0])
        if asset.is_absolute() or ".." in asset.parts or "\\" in str(asset) or ":" in str(asset):
            raise ValueError(f"Invalid file path in Steam's staging manifest: {asset}")
        files.append(Path(*asset.parts))
    required = {SHIPPING, Path("SilverFish.exe")}
    if not required.issubset(files):
        raise ValueError("The source is missing the Project Silverfish Windows staging manifest entries")
    return files


def _file_sha256(path: Path) -> str:
    with path.open("rb") as source:
        return hashlib.file_digest(source, "sha256").hexdigest()


def _stock_file_identity(paths: tuple[Path, ...]) -> tuple:
    identity = []
    for path in paths:
        info = path.lstat()
        if (not stat.S_ISREG(info.st_mode)
                or getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT):
            raise ValueError(f"Expected an ordinary stock game file at {path}")
        identity.append((info.st_dev, info.st_ino, info.st_size, info.st_mtime_ns, info.st_ctime_ns))
    return tuple(identity)


@lru_cache(maxsize=8)
def _stock_content_digest(paths: tuple[Path, ...], _identity: tuple) -> str:
    digest = hashlib.sha256()
    for path in paths:
        digest.update(bytes.fromhex(_file_sha256(path)))
    return digest.hexdigest()


def stock_game_build(game: Path) -> str:
    paths = tuple(game / relative for relative in STOCK_BUILD_FILES)
    identity = _stock_file_identity(paths)
    digest = _stock_content_digest(paths, identity)
    if _stock_file_identity(paths) != identity:
        _stock_content_digest.cache_clear()
        raise ValueError("The stock game files changed during verification")
    return digest


def _shared_stock_file(cache: Path, relative: Path, original: Path) -> Path | None:
    if relative == STOCK_ARCHIVE:
        cached = cache / relative.name
    elif SHARED_MEDIA.get(relative.parent) == relative.suffix.lower():
        cached = cache / relative
        if not cached.exists():
            return None
    else:
        return None
    path = cached.resolve(strict=True)
    if path != cached or not path.is_file() or path.samefile(original):
        raise ValueError(f"The shared stock file must be a private copy: {cached}")
    if path.stat().st_size != original.stat().st_size or _file_sha256(path) != _file_sha256(original):
        raise ValueError(f"The shared stock file differs from the selected game build: {cached}")
    return path


def prepare_game(work: Path, source: Path, ue4ss: Path, signatures: Path | None, *,
                 cpp_runtime: Path | None = None, cpp_addon: Path | None = None,
                 stock_cache: Path | None = None) -> dict:
    """Stage stock files, the pinned loader and the mod in a private replica."""
    if bool(cpp_runtime) != bool(cpp_addon):
        raise ValueError("Supply both the locally built UE4SS runtime and its matching C++ add-on")
    for dll in (cpp_runtime, cpp_addon):
        if dll and (dll.suffix.lower() != ".dll" or not dll.is_file()):
            raise ValueError(f"Native module input is not a DLL file: {dll}")
    source = source.resolve(strict=True)
    ue4ss = ue4ss.resolve(strict=True)
    work = work.resolve()
    stage = work / "stage"
    if work.is_relative_to(source) or source.is_relative_to(stage):
        raise ValueError("The prototype workspace and original installation must be separate")
    if stock_cache is not None:
        stock_cache = stock_cache.resolve(strict=True)
        if (not stock_cache.is_dir() or stock_cache.is_relative_to(source)
                or "steamapps" in {part.casefold() for part in stock_cache.parts}):
            raise ValueError("Use an independent private cache for shared stock files")
    if stage.exists():
        raise ValueError(f"Stage already exists at {stage}. Use a new workspace to stage a fresh copy.")
    for relative in (Path("dwmapi.dll"), Path("ue4ss/UE4SS.dll"), Path("ue4ss/UE4SS-settings.ini")):
        if not (ue4ss / relative).is_file():
            raise ValueError(f"UE4SS release folder is missing {relative}")

    # Startup movies can play through media audio even with Unreal's -nosound.
    files = [path for path in _manifest_paths(source) if path not in STARTUP_MOVIES]
    work.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".stage-", dir=work) as temporary:
        building = Path(temporary) / "stage"
        for relative in files:
            original = (source / relative).resolve(strict=True)
            if not original.is_relative_to(source):
                raise ValueError(f"Staged file points outside the source: {relative}")
            target = building / relative
            target.parent.mkdir(parents=True, exist_ok=True)
            cached = _shared_stock_file(stock_cache, relative, original) if stock_cache else None
            if cached is None:
                shutil.copy2(original, target)
            else:
                os.link(cached, target)

        binaries = (building / SHIPPING).parent
        shutil.copy2(ue4ss / "dwmapi.dll", binaries)
        loader = binaries / "ue4ss"
        shutil.copytree(ue4ss / "ue4ss", loader)
        if signatures:
            shutil.copytree(signatures, loader / "UE4SS_Signatures", dirs_exist_ok=True)
        settings = loader / "UE4SS-settings.ini"
        disable = {"ConsoleEnabled", "GuiConsoleEnabled", "GuiConsoleVisible", "EnableHotReloadSystem"}
        configured = []
        for line in settings.read_text(encoding="utf-8-sig").splitlines():
            key = line.partition("=")[0].strip()
            configured.append(f"{key} = 0" if key in disable else line)
        write_text(settings, "\n".join(configured) + "\n")
        shutil.copytree(REPO / "mod/SilverfishCoop", loader / "Mods/SilverfishCoop")
        enabled_mods = "SilverfishCoop : 1\n"
        cpp_hashes = None
        if cpp_runtime and cpp_addon:
            for source_dll, relative in ((cpp_runtime, CPP_RUNTIME_DLL), (cpp_addon, CPP_ADDON_DLL)):
                target = binaries / relative
                target.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(source_dll, target)
            cpp_hashes = {"runtime": _file_sha256(binaries / CPP_RUNTIME_DLL),
                          "addon": _file_sha256(binaries / CPP_ADDON_DLL)}
            enabled_mods = f"{CPP_MOD_NAME} : 1\n" + enabled_mods
        write_text(loader / "Mods/mods.txt", enabled_mods)

        metadata = {"schema": 1, "game_build": stock_game_build(building), "stock_files": len(files)}
        if cpp_hashes is not None:
            metadata["cpp_death_lab"] = cpp_hashes
        write_json(building / "silverfish-coop-stage.json", metadata)
        building.replace(stage)
    return metadata


_installed_layout: ContextVar[tuple[Path, Path] | None] = ContextVar("installed_layout", default=None)
_foreground_stock_check: ContextVar[tuple[Path, asyncio.Task] | None] = ContextVar("foreground_stock_check", default=None)


@contextlib.contextmanager
def installed_content(work: Path, game: Path):
    """Associate the verified installation with its separate private workspace."""
    token = _installed_layout.set((work, game))
    try:
        yield
    finally:
        _installed_layout.reset(token)


def content_root(work: Path) -> Path:
    installed = _installed_layout.get()
    return installed[1] if installed is not None and installed[0] == work else work / "stage"


PRIVATE_NATIVE_DESCRIPTOR = "resident-native-only.json"
FOREGROUND_NATIVE_DESCRIPTOR = "resident-native-foreground.json"
PORTABLE_NATIVE_DESCRIPTOR = "resident-portable.json"
PRIVATE_NATIVE_MOD = "SilverfishCoopEmbeddedRuntime"
PRIVATE_NATIVE_TITLE_FLAGS = {
    "SILVERFISH_COOP_NATIVE_SELECTABLE_ROLE": "1",
    "SILVERFISH_COOP_NATIVE_TITLE_FORMS": "1",
}
PRIVATE_NATIVE_PROOFS = frozenset(
    "SILVERFISH_COOP_NATIVE_" + name + "_PROOF" for name in (
        "SELECTABLE_ROLE", "STOCK_ZONE_TRAVEL", "STOCK_EXIT_WALL", "STOCK_DOOR", "STOCK_STREAMED_DOOR", "STOCK_CRATE",
        "STOCK_CRATE_CLAIM", "STOCK_AUTHORED_CONTAINERS",
        "STOCK_RUNTIME_CRATE", "STOCK_OBSERVATORY_CABINET",
        "STOCK_QUICK_SLOT", "STOCK_INVENTORY", "STOCK_RELOAD", "STOCK_PERSONAL_USE", "STOCK_POWER", "STOCK_FIRE", "STOCK_MELEE",
        "STOCK_GAS_LAMP", "STOCK_AVATAR",
        "STOCK_HOST_PROP", "STOCK_GUEST_PROP", "STOCK_PLACED_PICKUP", "PARTY_RECOVERY", "PARTY_WIPE", "PARTY_WIPE_TRAVEL",
        "STOCK_WEATHER", "STOCK_STORM", "STOCK_BOARD", "STOCK_QUEST_TRIGGER", "STOCK_COOKED_MEAL", "STOCK_MERCHANT",
        "STOCK_NPC_IDENTITY",
        "STOCK_NPC_BARTER", "STOCK_REST", "STOCK_INVENTORY_DROP", "STOCK_WORKBENCH",
        "STOCK_MUSHROOM", "STOCK_LOCKPICK", "STOCK_STASH", "STOCK_STREAMED_STASH",
        "STOCK_JAMMER", "STOCK_GUEST_CLOCK", "STOCK_LINGERING",
        "STOCK_ANOMALY_MAP",
        "STOCK_SCRIPTED_TRAVEL", "STOCK_MAP_PACKAGE", "STOCK_DOCK_COMBAT", "STOCK_DOCK_RECONCILIATION",
        "STOCK_ACID_REJOIN",
        "STOCK_DOCK_SHOTGUN", "STOCK_DOCK_FLARE",
        "STOCK_DOCK_DEBRIS",
        "STOCK_SPAWNED_NPC_SHOT", "STOCK_SPAWNED_NPC_MELEE", "STOCK_BUCKSHOT", "STOCK_FLAYER", "STOCK_DIG",
        "CROSSROADS_TRANSPORT",
    )
)
PRIVATE_NATIVE_LAUNCH_FLAGS = frozenset(("-silverfishcoopisolated", "-renderoffscreen", "-nosteam"))
_PRIVATE_NATIVE_LUA_MODULES = frozenset(("silverfishcoop", "silverfishcoopbootstrap"))


STAGE_MANIFEST = Path("silverfish-coop-stage.json")
PORTABLE_STAGE_MANIFEST = Path("SilverFish") / STAGE_MANIFEST


def stage_manifest(game: Path) -> Path:
    portable = game / PORTABLE_STAGE_MANIFEST
    return portable if os.path.lexists(portable) else game / STAGE_MANIFEST


def has_native_death_patch(work: Path) -> bool:
    packs = content_root(work) / PAKS
    files = {suffix: packs / (DEATH_PATCH + suffix) for suffix in DEATH_PATCH_HASHES}
    if not any(path.exists() for path in files.values()):
        return False
    for suffix, path in files.items():
        if not path.is_file():
            raise ValueError("Incomplete locally generated death lab patch")
        with path.open("rb") as source:
            if hashlib.file_digest(source, "sha256").hexdigest() != DEATH_PATCH_HASHES[suffix]:
                raise ValueError("The local death lab patch has an unqualified file fingerprint")
    return True


def native_death_backend(work: Path, metadata: dict | None = None) -> str | None:
    stage = content_root(work)
    if metadata is None:
        metadata = read_json(stage_manifest(stage))
    overlay = has_native_death_patch(work)
    native = metadata.get("cpp_death_lab")
    binaries = (stage / SHIPPING).parent
    if native is None:
        if (binaries / CPP_ADDON_DLL).exists():
            raise ValueError("The C++ add-on is missing its stage manifest")
        return "overlay" if overlay else None
    if overlay or not isinstance(native, dict) or set(native) != {"runtime", "addon"}:
        raise ValueError("The C++ death lab requires a separate stage with stock cooked packages")
    for key, relative in (("runtime", CPP_RUNTIME_DLL), ("addon", CPP_ADDON_DLL)):
        path = binaries / relative
        if not path.is_file() or _file_sha256(path) != native[key]:
            raise ValueError(f"The staged native lab {key} differs from its manifest")
    return "cpp"


def qualified_authored_routes(work: Path) -> bool:
    metadata = read_json(stage_manifest(content_root(work)))
    return (metadata.get("game_build") == QUALIFIED_GAME_BUILD
            and native_death_backend(work, metadata) == "cpp")


def staged_script(work: Path, name: str, marker: str | None = None) -> bool:
    stage = content_root(work)
    if _installed_layout.get() is not None:
        inventory = read_json(stage_manifest(stage)).get("lua_files")
        if isinstance(inventory, dict) and name not in inventory:
            return False
    path = (stage / SHIPPING).parent / MOD_SCRIPTS / name
    return path.is_file() and (marker is None or marker in path.read_text(encoding="utf-8"))


def staged_guest_controls(work: Path) -> bool:
    return native_death_backend(work) == "cpp" and all(staged_script(work, name, marker) for name, marker in (
        ("native_inventory_view.lua", "SilverfishSetNativeInventoryViewScope"),
        ("native_guest_primary_input.lua", "SilverfishSetNativeGuestPrimaryScope"),
        ("native_guest_reload_input.lua", "SilverfishReadNativeGuestReloadIntent"),
        ("native_guest_weapon.lua", "native-guest-equipped-weapon"),
    ))


def _code_fingerprint(directory: Path, extension: str, inventory: dict | None = None) -> str:
    if inventory is None:
        paths = [item for item in directory.rglob(f"*{extension}") if item.is_file()]
    else:
        if type(inventory) is not dict or not 1 <= len(inventory) <= 4096 or "main.lua" not in inventory:
            raise ValueError("The co-op Lua file list is invalid")
        paths = []
        folded = set()
        for name, expected in inventory.items():
            relative = PurePosixPath(name)
            if (relative.as_posix() != name or relative.suffix != extension
                    or any(not re.fullmatch(r"[A-Za-z0-9_.-]+", part) or part.endswith(".") for part in relative.parts)
                    or type(expected) is not str or not re.fullmatch(r"[0-9a-f]{64}", expected)
                    or name.casefold() in folded):
                raise ValueError("The co-op Lua file list is invalid")
            folded.add(name.casefold())
            paths.append(directory.joinpath(*relative.parts))
    digest = hashlib.sha256()
    for path in sorted(paths):
        name = path.relative_to(directory).as_posix()
        if inventory is not None:
            try:
                info = path.lstat()
                if (not stat.S_ISREG(info.st_mode) or info.st_size > 2 * 1024**2
                        or getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT
                        or path.resolve(strict=True) != path.absolute()):
                    raise ValueError(f"Invalid installed co-op script {name}")
            except FileNotFoundError as error:
                raise ValueError(f"Missing installed co-op script {name}") from error
        digest.update(name.encode("utf-8"))
        digest.update(b"\0")
        contents = path.read_bytes().replace(b"\r\n", b"\n")
        fingerprint = hashlib.sha256(contents)
        if inventory is not None and fingerprint.hexdigest() != inventory[name]:
            raise ValueError(f"The installed co-op script differs from the release: {name}")
        digest.update(fingerprint.digest())
    return digest.hexdigest()


def _lua_free_stage_mode(work: Path, metadata: dict | None) -> str | None:
    if metadata is None:
        try:
            metadata = read_json(stage_manifest(content_root(work)))
        except FileNotFoundError:
            return None
    markers = tuple(name for name in ("private_native", "native_foreground") if name in metadata)
    if not markers:
        return None
    if (len(markers) != 1 or metadata[markers[0]] is not True or type(metadata.get("schema")) is not int
            or metadata["schema"] != 1 or metadata.get("lua_files") != {}):
        raise ValueError("The Lua-free native stage manifest is invalid")
    return markers[0]


def private_native_stage(work: Path, metadata: dict | None = None) -> bool:
    return _lua_free_stage_mode(work, metadata) == "private_native"


def foreground_native_stage(work: Path, metadata: dict | None = None) -> bool:
    return _lua_free_stage_mode(work, metadata) == "native_foreground"


def lua_free_native_stage(work: Path, metadata: dict | None = None) -> bool:
    return _lua_free_stage_mode(work, metadata) is not None


def _ordinary_private_path(path: Path, *, directory: bool = False) -> None:
    info = path.lstat()
    expected = stat.S_ISDIR if directory else stat.S_ISREG
    if (not expected(info.st_mode) or getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT
            or path.resolve(strict=True) != path):
        raise ValueError(f"The private native runtime requires an ordinary local path at {path}")


def _verify_native_only_modules(mods: Path, *, foreground: bool = False) -> None:
    _ordinary_private_path(mods, directory=True)
    activation = mods / "mods.txt"
    entries: dict[str, list[str]] = {}
    if os.path.lexists(activation):
        _ordinary_private_path(activation)
        with activation.open("rb") as source:
            data = source.read(1024**2 + 1)
        if len(data) > 1024**2:
            raise ValueError("The private native runtime activation list is too large")
        for line in data.decode("utf-8-sig").splitlines():
            name, separator, enabled = line.partition(";")[0].partition(":")
            if separator:
                entries.setdefault(name.strip().casefold(), []).append(enabled.strip())
    for module in (CPP_MOD_NAME, PRIVATE_NATIVE_MOD):
        if entries.get(module.casefold(), ["1"]) != ["1"]:
            raise ValueError(f"The private native runtime requires the {module} module enabled")
        _ordinary_private_path(mods / module / "enabled.txt")
    if any("1" in entries.get(name, ()) for name in _PRIVATE_NATIVE_LUA_MODULES):
        raise ValueError("The private native runtime refuses enabled co-op Lua modules")
    for path in mods.iterdir():
        name = path.name.casefold()
        if name in _PRIVATE_NATIVE_LUA_MODULES:
            if not foreground:
                raise ValueError("The private native runtime requires a clean installation without old co-op Lua modules")
            _ordinary_private_path(path, directory=True)
            if os.path.lexists(path / "enabled.txt"):
                raise ValueError("The foreground native runtime refuses enabled co-op Lua modules")
            continue
        if foreground:
            continue
        if not path.is_dir():
            continue
        _ordinary_private_path(path, directory=True)
        script = path / "Scripts" / "main.lua"
        if os.path.lexists(script) and (os.path.lexists(path / "enabled.txt") or "1" in entries.get(name, ())):
            raise ValueError(f"The private native runtime refuses enabled UE4SS Lua in {path.name}")


def private_native_boot(work: Path, metadata: dict | None = None) -> dict:
    """Read the inactive archive descriptor after qualifying its exact private installation."""
    game = content_root(work)
    protected = []
    if local := os.environ.get("LOCALAPPDATA"):
        protected = [Path(local) / "SilverFish", Path(local) / "SilverfishCoop" / "Resident"]
    if (game.is_relative_to(work) or work.is_relative_to(game)
            or any("steamapps" in {part.casefold() for part in path.parts} for path in (game, work))
            or any(path.is_relative_to(root) or root.is_relative_to(path)
                   for root in protected for path in (game, work))):
        raise ValueError("The native-only package requires a separate private replica and workspace")
    for path in (game, work):
        _ordinary_private_path(path, directory=True)
    marker = game / PORTABLE_STAGE_MANIFEST
    _ordinary_private_path(marker)
    if metadata is None:
        metadata = read_json(marker)
    if not private_native_stage(work, metadata):
        raise ValueError("Expected a private native-only stage manifest")
    mods = (game / SHIPPING).parent / "ue4ss" / "Mods"
    _verify_native_only_modules(mods)
    embedded = mods / PRIVATE_NATIVE_MOD
    if os.path.lexists(embedded / PORTABLE_NATIVE_DESCRIPTOR):
        raise ValueError("Remove the existing portable bootstrap before configuring the private native package")
    descriptor = embedded / PRIVATE_NATIVE_DESCRIPTOR
    _ordinary_private_path(descriptor)
    boot = read_json(descriptor, limit=8192)
    pins = {
        "shipping_sha256": game / SHIPPING,
        "stage_sha256": marker,
        "runtime_manifest_sha256": embedded / "runtime" / "runtime-manifest.json",
        "embedded_addon_sha256": embedded / "dlls" / "main.dll",
    }
    if (boot.keys() != {"schema", "features", *pins} or type(boot["schema"]) is not int or boot["schema"] != 1
            or not isinstance(boot["features"], dict) or not 1 <= len(boot["features"]) <= 64
            or any(not re.fullmatch(r"SILVERFISH_COOP_[A-Z0-9_]{1,81}", key) or value not in ("1", "cpp", "notdeer")
                   for key, value in boot["features"].items())
            or any(not isinstance(boot[key], str) or not re.fullmatch(r"[0-9a-f]{64}", boot[key]) for key in pins)):
        raise ValueError("The private native runtime descriptor is invalid")
    for key, path in pins.items():
        _ordinary_private_path(path)
        if _file_sha256(path) != boot[key]:
            raise ValueError(f"The private native runtime does not match its pin for {path.name}")
    for relative in (CPP_RUNTIME_DLL, CPP_ADDON_DLL):
        _ordinary_private_path((game / SHIPPING).parent / relative)
    if native_death_backend(work, metadata) != "cpp":
        raise ValueError("The private native runtime requires qualified C++ gameplay")
    return boot


def foreground_native_boot(work: Path, metadata: dict) -> dict:
    """Qualify the opt-in foreground package before the title starts Steam."""
    from .steam_session import STEAM_DLL, STEAM_DLL_SHA256

    game = content_root(work)
    if (not foreground_native_stage(work, metadata) or release_version(metadata) is None
            or game.is_relative_to(work) or work.is_relative_to(game)):
        raise ValueError("Expected a qualified foreground native installation")
    for root in (game, work):
        _ordinary_private_path(root, directory=True)
    mods = (game / SHIPPING).parent / "ue4ss" / "Mods"
    _verify_native_only_modules(mods, foreground=True)
    embedded = mods / PRIVATE_NATIVE_MOD
    if any(os.path.lexists(embedded / name) for name in ("resident-install.json", PRIVATE_NATIVE_DESCRIPTOR)):
        raise ValueError("The foreground native package requires its automatic portable startup")
    descriptor = embedded / FOREGROUND_NATIVE_DESCRIPTOR
    _ordinary_private_path(descriptor)
    boot = read_json(descriptor, limit=8192)
    manifest_pin = boot.get("runtime_manifest_sha256")
    if not isinstance(manifest_pin, str) or not re.fullmatch(r"[a-f0-9]{64}", manifest_pin):
        raise ValueError("The foreground native runtime descriptor is invalid")
    portable_descriptor = embedded / PORTABLE_NATIVE_DESCRIPTOR
    pins = {
        "shipping_sha256": game / SHIPPING,
        "stage_sha256": game / PORTABLE_STAGE_MANIFEST,
        "runtime_manifest_sha256": embedded / f"runtime-{manifest_pin[:16]}" / "runtime-manifest.json",
        "embedded_addon_sha256": embedded / "dlls" / "main.dll",
        "portable_sha256": portable_descriptor,
        "steam_api_sha256": game / STEAM_DLL,
    }
    if (boot.keys() != {"schema", *pins} or type(boot.get("schema")) is not int or boot["schema"] != 1
            or boot["steam_api_sha256"] != STEAM_DLL_SHA256
            or any(not isinstance(boot[key], str) or not re.fullmatch(r"[a-f0-9]{64}", boot[key]) for key in pins)):
        raise ValueError("The foreground native runtime descriptor is invalid")
    for key, path in pins.items():
        _ordinary_private_path(path)
        if _file_sha256(path) != boot[key]:
            raise ValueError(f"The foreground native runtime does not match its pin for {path.name}")
    portable = read_json(portable_descriptor, limit=8192)
    features = portable.get("features")
    if (portable.keys() != {"schema", "shipping_sha256", "features", "isolated_features"}
            or type(portable.get("schema")) is not int or portable["schema"] != 1
            or portable["shipping_sha256"] != boot["shipping_sha256"] or portable["isolated_features"] != {}
            or not isinstance(features, dict) or not 1 <= len(features) <= 64
            or any(features.get(key) != value for key, value in PRIVATE_NATIVE_TITLE_FLAGS.items())
            or any(not re.fullmatch(r"SILVERFISH_COOP_[A-Z0-9_]{1,81}", key)
                   or value not in ("1", "cpp", "notdeer") or key.endswith(("_FIXTURE", "_FIXTURES", "_PROOF"))
                   or key in {"SILVERFISH_COOP_HEADLESS", "SILVERFISH_COOP_NATIVE_HOST_STATUS",
                              "SILVERFISH_COOP_NATIVE_GUEST_STATUS"}
                   for key, value in features.items())):
        raise ValueError("The foreground native startup feature set is invalid")
    for relative in (CPP_RUNTIME_DLL, CPP_ADDON_DLL):
        _ordinary_private_path((game / SHIPPING).parent / relative)
    if native_death_backend(work, metadata) != "cpp":
        raise ValueError("The foreground native runtime requires qualified C++ gameplay")
    return features


def _installed_feature_flags() -> dict:
    automatic = {"SILVERFISH_COOP_BRIDGE", "SILVERFISH_COOP_EMBEDDED_STARTUP", "SILVERFISH_COOP_INSTALLED_TITLE"}
    return {key: value for key, value in os.environ.items()
            if key.startswith("SILVERFISH_COOP_") and key not in automatic}


def verify_installed_lua(work: Path, *, argv: tuple[str, ...] = ()) -> None:
    stage = content_root(work)
    metadata = read_json(stage_manifest(stage))
    if private_native_stage(work, metadata):
        if not PRIVATE_NATIVE_LAUNCH_FLAGS <= {argument.casefold() for argument in argv[1:]}:
            raise ValueError("The private native runtime requires the isolated offline launch")
        boot = private_native_boot(work, metadata)
        if _installed_feature_flags() != boot["features"]:
            raise ValueError("The private native runtime was started with different feature flags")
        return
    if foreground_native_stage(work, metadata):
        if any(argument.partition("=")[0].casefold() in
               {"-silverfishcoopisolated", "-renderoffscreen", "-nullrhi", "-userdir"} for argument in argv[1:]):
            raise ValueError("The foreground native runtime requires the normal foreground launch")
        if _installed_feature_flags() != foreground_native_boot(work, metadata):
            raise ValueError("The foreground native runtime was started with different feature flags")
        return
    if "lua_files" in metadata:
        if not isinstance(metadata["lua_files"], dict):
            raise ValueError("The co-op Lua file list is invalid")
        _code_fingerprint((stage / SHIPPING).parent / MOD_SCRIPTS, ".lua", metadata["lua_files"])


def release_version(metadata: dict) -> str | None:
    if "mod_version" not in metadata:
        return None
    version = metadata["mod_version"]
    if not isinstance(version, str) or not MOD_VERSION.fullmatch(version):
        raise ValueError("The installed co-op version is invalid")
    return version


def _verify_foreground_stock(game: Path, metadata: dict) -> None:
    if stock_game_build(game) != metadata.get("game_build"):
        raise ValueError("The installed stock game files do not match the co-op release")


STOCK_MISMATCH_MESSAGE = "Game files do not match this co-op build. Verify the game files in Steam and check your mod version."


def _warm_stock_identity(game: Path) -> None:
    with contextlib.suppress(OSError, ValueError):
        stock_game_build(game)


@contextlib.contextmanager
def prewarm_foreground_stock(work: Path):
    game = content_root(work)
    if not foreground_native_stage(work):
        yield
        return
    task = asyncio.create_task(asyncio.to_thread(_warm_stock_identity, game))
    token = _foreground_stock_check.set((game, task))
    try:
        yield
    finally:
        _foreground_stock_check.reset(token)
        task.cancel()


async def network_stock_ready() -> bool:
    check = _foreground_stock_check.get()
    if check is None:
        return True
    game, task = check
    await asyncio.shield(task)
    try:
        metadata = read_json(stage_manifest(game))
        await asyncio.to_thread(_verify_foreground_stock, game, metadata)
    except (OSError, ValueError):
        return False
    return True


def staged_build(work: Path) -> str:
    return _staged_build(work, verify_stock=True)


def advertised_staged_build(work: Path) -> str:
    """Supply Steam discovery metadata while the independent stock check runs."""
    return _staged_build(work, verify_stock=False)


def _staged_build(work: Path, *, verify_stock: bool) -> str:
    stage = content_root(work)
    metadata = read_json(stage_manifest(stage))
    if metadata.get("schema") != 1 or not (stage / SHIPPING).is_file():
        raise ValueError("Stage is missing or incompatible")
    game_build = metadata.get("game_build")
    if not isinstance(game_build, str) or len(game_build) != 64:
        raise ValueError("Stage game fingerprint is invalid")
    scripts = (stage / SHIPPING).parent / MOD_SCRIPTS
    if private_native_stage(work, metadata):
        if os.path.lexists(scripts.parent):
            raise ValueError("The private native runtime requires a clean installation without co-op Lua")
        parts = ["silverfish-coop-private-native-v1", game_build, _code_fingerprint(REPO / "tools/silverfish", ".py")]
    elif foreground_native_stage(work, metadata):
        if verify_stock:
            _verify_foreground_stock(stage, metadata)
        parts = ["silverfish-coop-foreground-native-v1", game_build, _code_fingerprint(REPO / "tools/silverfish", ".py")]
    else:
        if not (scripts / "main.lua").is_file():
            raise ValueError("Stage is missing the Silverfish co-op scripts")
        parts = ["silverfish-coop-content-v1", game_build, _code_fingerprint(scripts, ".lua", metadata.get("lua_files")),
                 _code_fingerprint(REPO / "tools/silverfish", ".py")]
    if (version := release_version(metadata)) is not None:
        parts.extend(("release", version))
    backend = native_death_backend(work, metadata)
    if backend == "overlay":
        parts.append("native-death-lab:1")
    if backend == "cpp":
        native = metadata["cpp_death_lab"]
        parts.extend(("native-death-cpp", native["runtime"], native["addon"]))
    return hashlib.sha256(":".join(parts).encode("ascii")).hexdigest()


def spare_udp_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def verify_loopback_socket(pid: int, port: int) -> None:
    udp_ownership.verify_loopback_socket(pid, port)


def game_environment(work: Path, headless: bool, port: int | None = None, *,
           native_events: bool = False, native_guest: bool = False,
           native_zones: bool = False, native_zone_walls: bool = False, native_fixtures: bool = False,
           expanded_zones: bool = False, guest_reload_input: bool = False, guest_inventory_view: bool = False,
           native_shop_view: bool = False, guest_primary_input: bool = False, native_loot_input: bool = False,
           guest_regen: bool = False, guest_sickness: bool = False, host_camera_input: bool = False, guest_mre: bool = False,
           guest_clock: bool = False,
           broker_input: bool = False, native_wipe_view: bool = False, guest_held_fire: bool = False, native_mosby_station: bool = False,
           native_dead_bridge_enemy_loot: bool = False, guest_melee_canary: bool = False, native_mindcore_view: bool = False,
           host_dig_live: bool = False, host_dig_live_fixture: bool = False, title_fixture: bool = False,
           embedded_engine: bool = False, inspect_title_profile: bool = False, pause_fixture: bool = False,
           embedded_startup: str | None = None, resident_title: bool = False,
           resident_direct_join: bool = False, unified_title: bool = False,
           base_env=None) -> dict[str, str]:
    """Derive the same validated native options for launched and embedded sessions."""
    env = dict(os.environ if base_env is None else base_env)
    env.pop("SILVERFISH_COOP_NATIVE_DEATH", None)
    env.pop("SILVERFISH_COOP_NATIVE_EVENTS", None)
    env.pop("SILVERFISH_COOP_NATIVE_GUEST_SAVE", None)
    env.pop("SILVERFISH_COOP_NATIVE_GUEST_REGEN", None)
    env.pop("SILVERFISH_COOP_NATIVE_GUEST_SICKNESS", None)
    env.pop("SILVERFISH_COOP_NATIVE_GUEST_MRE", None)
    env.pop("SILVERFISH_COOP_NATIVE_ZONE", None)
    env.pop("SILVERFISH_COOP_NATIVE_ZONE_WALLS", None)
    env.pop("SILVERFISH_COOP_NATIVE_EXPANDED_ZONES", None)
    env.pop("SILVERFISH_COOP_NATIVE_TRANSPORT", None)
    env.pop("SILVERFISH_COOP_NATIVE_FIXTURES", None)
    env.pop("SILVERFISH_COOP_HEADLESS", None)
    env.pop("SILVERFISH_COOP_TITLE_FIXTURES", None)
    env.pop("SILVERFISH_COOP_EMBEDDED_ENGINE", None)
    env.pop("SILVERFISH_COOP_EMBEDDED_STARTUP", None)
    env.pop("SILVERFISH_COOP_RESIDENT_TITLE", None)
    env.pop("SILVERFISH_COOP_TITLE_DIRECT_JOIN", None)
    env.pop("SILVERFISH_COOP_UNIFIED_TITLE", None)
    env.pop("SILVERFISH_COOP_PAUSE_FIXTURES", None)
    env.pop("SILVERFISH_COOP_INSPECT_TITLE_PROFILE", None)
    env.pop("SILVERFISH_COOP_NATIVE_LOOT", None)
    env.pop("SILVERFISH_COOP_NATIVE_CQC_LOOT", None)
    env.pop("SILVERFISH_COOP_NATIVE_GUEST_RELOAD_INPUT", None)
    env.pop("SILVERFISH_COOP_NATIVE_GUEST_RELOAD_FIXTURES", None)
    env.pop("SILVERFISH_COOP_NATIVE_GUEST_PRIMARY_INPUT", None)
    env.pop("SILVERFISH_COOP_NATIVE_GUEST_HELD_FIRE", None)
    env.pop("SILVERFISH_COOP_NATIVE_GUEST_MELEE_CANARY", None)
    env.pop("SILVERFISH_COOP_NATIVE_GUEST_CLOCK", None)
    env.pop("SILVERFISH_COOP_NATIVE_GUEST_CLOCK_FIXTURES", None)
    env.pop("SILVERFISH_COOP_NATIVE_HOST_CAMERA_PRIMARY_INPUT", None)
    env.pop("SILVERFISH_COOP_NATIVE_HOST_DIG", None)
    env.pop("SILVERFISH_COOP_NATIVE_HOST_DIG_LIVE_FIXTURES", None)
    env.pop("SILVERFISH_COOP_NATIVE_GUEST_PRIMARY_FIXTURES", None)
    env.pop("SILVERFISH_COOP_NATIVE_INVENTORY_VIEW", None)
    env.pop("SILVERFISH_COOP_NATIVE_INTERACT_INPUT", None)
    env.pop("SILVERFISH_COOP_NATIVE_SHOP_VIEW", None)
    env.pop("SILVERFISH_COOP_NATIVE_BROKER_INPUT", None)
    env.pop("SILVERFISH_COOP_NATIVE_WIPE_VIEW", None)
    env.pop("SILVERFISH_COOP_NATIVE_INTERACT_FIXTURES", None)
    backend = native_death_backend(work)
    host_role = port is not None or (resident_title and native_events)
    guest_role = not host_role or unified_title
    if unified_title:
        if not resident_title or not native_events or not native_guest or not resident_direct_join:
            raise ValueError("A unified title requires both resident co-op roles")
        env["SILVERFISH_COOP_UNIFIED_TITLE"] = "1"
    if native_events and (backend != "cpp" or not host_role):
        raise ValueError("Native event scope requires a staged C++ listen host")
    if native_guest and not native_events:
        raise ValueError("Native guest ownership requires native event scope")
    if guest_regen and (not native_guest or not native_zones):
        raise ValueError("Stock guest regeneration requires native campaign guest ownership")
    if guest_sickness and (not native_guest or not native_zones):
        raise ValueError("Stock guest sickness requires native campaign guest ownership")
    if guest_mre and (not native_zones or host_role and not native_guest):
        raise ValueError("Stock guest MRE use requires native campaign guest ownership")
    if native_zones and backend != "cpp":
        raise ValueError("Natural exit handling requires a staged C++ game")
    if embedded_engine:
        if not native_zones:
            raise ValueError("Embedded engine startup requires the staged native campaign")
        env["SILVERFISH_COOP_EMBEDDED_ENGINE"] = "1"
    if embedded_startup is not None:
        if (not embedded_engine or not isinstance(embedded_startup, str)
                or not re.fullmatch(r"[a-f0-9]{32}", embedded_startup) or embedded_startup == "0" * 32):
            raise ValueError("Invalid packaged embedded game startup identity")
        env["SILVERFISH_COOP_EMBEDDED_STARTUP"] = embedded_startup
    if resident_title:
        if embedded_startup is None or port is not None or (host_role and not native_guest):
            raise ValueError("The resident title requires a packaged role with no startup port")
        env["SILVERFISH_COOP_RESIDENT_TITLE"] = "1"
    if resident_direct_join:
        if not resident_title or not guest_role:
            raise ValueError("Direct Join requires a packaged resident guest title")
        env["SILVERFISH_COOP_TITLE_DIRECT_JOIN"] = "1"
    if pause_fixture:
        if not (headless and embedded_startup is not None):
            raise ValueError("The Pause fixture requires a headless packaged role")
        env["SILVERFISH_COOP_PAUSE_FIXTURES"] = "1"
    if inspect_title_profile:
        if port is not None:
            raise ValueError("A separate title profile must start without a listen port")
        env["SILVERFISH_COOP_INSPECT_TITLE_PROFILE"] = "1"
    if native_zone_walls and not native_zones:
        raise ValueError("Physical exit blockers require native exit handling")
    if guest_reload_input and (not guest_role or not native_zones):
        raise ValueError("Stock guest reload input requires a staged native client")
    if guest_primary_input and (not guest_role or not native_zones):
        raise ValueError("Stock guest primary input requires a staged native client")
    if guest_held_fire and not (native_zones and (native_guest if host_role else guest_primary_input)):
        raise ValueError("Stock held fire requires the corresponding native host and guest controls")
    if guest_clock and (not guest_role or not native_zones):
        raise ValueError("The stock guest clock requires a staged native client")
    if host_camera_input and (not host_role or not native_guest or not native_zones):
        raise ValueError("Stock host camera input requires a staged native campaign host")
    if guest_inventory_view and (not guest_role or not native_zones):
        raise ValueError("The guest inventory view requires a staged native client")
    if native_shop_view and (not native_zones or host_role and not native_guest):
        raise ValueError("The merchant view requires scoped native guest ownership")
    if native_loot_input and (not native_zones or host_role and not native_guest):
        raise ValueError("Natural stock crate interaction requires scoped native guest ownership")
    if native_dead_bridge_enemy_loot and (not host_role or not native_guest or not native_zones or not native_loot_input):
        raise ValueError("Stock Dead Bridge enemy loot requires the native campaign host and escrow bridge")
    if broker_input and (not native_zones or not guest_role):
        raise ValueError("Broker interact input requires a staged native guest")
    if native_wipe_view and (not native_zones or host_role and not native_guest):
        raise ValueError("The stock item retention overlay requires staged native guest ownership")
    if backend:
        env["SILVERFISH_COOP_NATIVE_DEATH"] = "1" if backend == "overlay" else backend
    if native_events:
        env["SILVERFISH_COOP_NATIVE_EVENTS"] = "1"
    if native_guest:
        env["SILVERFISH_COOP_NATIVE_GUEST_SAVE"] = "1"
    if guest_regen:
        env["SILVERFISH_COOP_NATIVE_GUEST_REGEN"] = "1"
    if guest_sickness:
        env["SILVERFISH_COOP_NATIVE_GUEST_SICKNESS"] = "1"
    if guest_mre:
        env["SILVERFISH_COOP_NATIVE_GUEST_MRE"] = "1"
    if native_zones:
        env["SILVERFISH_COOP_NATIVE_ZONE"] = "1"
        env["SILVERFISH_COOP_NATIVE_TRANSPORT"] = "1"
        env["SILVERFISH_COOP_NATIVE_INTERACT_INPUT"] = "1"
        if backend == "cpp" and (native_guest or guest_inventory_view) and "SILVERFISH_COOP_NATIVE_CAMPAIGN_NPC" not in env:
            if lua_free_native_stage(work):
                env.update(SILVERFISH_COOP_NATIVE_CAMPAIGN_NPC="1", SILVERFISH_COOP_NATIVE_CAMPAIGN_NPC_NOTDEER="1",
                           SILVERFISH_COOP_NATIVE_CROSSROADS_ROSTER="1")
            elif staged_script(work, "native_campaign_npc.lua", "NPC_NotDeer_C"):
                env.update(SILVERFISH_COOP_NATIVE_CAMPAIGN_NPC="1", SILVERFISH_COOP_NATIVE_CAMPAIGN_NPC_NOTDEER="1")
                env.setdefault("SILVERFISH_COOP_NATIVE_CAMPAIGN_NPC_VIEW", "notdeer")
                if staged_script(work, "native_campaign_npc.lua", "SilverfishReadCampaignNpcHostRoster"):
                    env["SILVERFISH_COOP_NATIVE_CROSSROADS_ROSTER"] = "1"
        if host_role and native_fixtures:
            env["SILVERFISH_COOP_NATIVE_FIXTURES"] = "1"
            env["SILVERFISH_COOP_NATIVE_LOOT"] = "1"
    if native_loot_input:
        env["SILVERFISH_COOP_NATIVE_LOOT"] = "1"
        if headless and guest_role:
            env["SILVERFISH_COOP_NATIVE_INTERACT_FIXTURES"] = "1"
    if native_dead_bridge_enemy_loot:
        env["SILVERFISH_COOP_NATIVE_CQC_LOOT"] = "1"
    if native_zone_walls:
        env["SILVERFISH_COOP_NATIVE_ZONE_WALLS"] = "1"
    if expanded_zones:
        env["SILVERFISH_COOP_NATIVE_EXPANDED_ZONES"] = "1"
    if guest_reload_input:
        env["SILVERFISH_COOP_NATIVE_GUEST_RELOAD_INPUT"] = "1"
        if headless:
            env["SILVERFISH_COOP_NATIVE_GUEST_RELOAD_FIXTURES"] = "1"
    if guest_primary_input:
        env["SILVERFISH_COOP_NATIVE_GUEST_PRIMARY_INPUT"] = "1"
        if headless:
            env["SILVERFISH_COOP_NATIVE_GUEST_PRIMARY_FIXTURES"] = "1"
    if guest_held_fire:
        env["SILVERFISH_COOP_NATIVE_GUEST_HELD_FIRE"] = "1"
    if guest_melee_canary:
        if not (headless and native_guest and native_zones and native_fixtures and host_role):
            raise ValueError("The Old Pipe animation canary requires a staged headless native host")
        env["SILVERFISH_COOP_NATIVE_GUEST_MELEE_CANARY"] = "1"
    if guest_clock:
        env["SILVERFISH_COOP_NATIVE_GUEST_CLOCK"] = "1"
        if headless:
            env["SILVERFISH_COOP_NATIVE_GUEST_CLOCK_FIXTURES"] = "1"
    if host_camera_input:
        env["SILVERFISH_COOP_NATIVE_HOST_CAMERA_PRIMARY_INPUT"] = "1"
    if host_dig_live and host_role and native_guest and native_zones:
        env["SILVERFISH_COOP_NATIVE_HOST_DIG"] = "1"
        if host_dig_live_fixture and headless and native_fixtures:
            env["SILVERFISH_COOP_NATIVE_HOST_DIG_LIVE_FIXTURES"] = "1"
    if title_fixture:
        if not headless or port is not None:
            raise ValueError("The co-op title input fixture requires an isolated headless title process")
        env["SILVERFISH_COOP_TITLE_FIXTURES"] = "1"
    if guest_inventory_view:
        env["SILVERFISH_COOP_NATIVE_INVENTORY_VIEW"] = "1"
    if native_shop_view:
        env["SILVERFISH_COOP_NATIVE_SHOP_VIEW"] = "1"
        if headless and guest_role:
            env["SILVERFISH_COOP_NATIVE_INTERACT_FIXTURES"] = "1"
    if broker_input:
        env["SILVERFISH_COOP_NATIVE_BROKER_INPUT"] = "1"
        if headless:
            env["SILVERFISH_COOP_NATIVE_INTERACT_FIXTURES"] = "1"
    if (native_mosby_station or native_mindcore_view) and headless and guest_role:
        env["SILVERFISH_COOP_NATIVE_INTERACT_FIXTURES"] = "1"
    if native_wipe_view:
        env["SILVERFISH_COOP_NATIVE_WIPE_VIEW"] = "1"
    if headless:
        env["SILVERFISH_COOP_HEADLESS"] = "1"
    return env


def launch(work: Path, profile: Path, bridge: Path, headless: bool, port: int | None = None, *,
           runtime_listener: bool = False, **options):
    """Launch the staged executable with a dedicated Unreal user directory."""
    game = (work / "stage" / SHIPPING).resolve(strict=True)
    if not game.is_relative_to(work.resolve() / "stage"):
        raise ValueError("The staged shipping executable points outside the stage")
    env = game_environment(work, headless, port, **options)
    render_capture = env.pop("SILVERFISH_COOP_RENDER_CAPTURE", None)
    env.pop("SILVERFISH_COOP_FIXTURE_CAPTURE", None)
    if options.get("embedded_engine") or options.get("inspect_title_profile"):
        from .embedded_engine import assert_private_saved_tree
        assert_private_saved_tree(profile)
    if options.get("embedded_startup") is not None and bridge.name != options["embedded_startup"]:
        raise ValueError("The packaged startup identity must name its exact bridge")
    profile.mkdir(parents=True, exist_ok=True)
    bridge.mkdir(parents=True, exist_ok=True)
    env["SILVERFISH_COOP_BRIDGE"] = str(bridge)
    arguments = subprocess.list2cmdline([str(game)])
    arguments += f' -userdir="{profile}" -unattended -NoSplash -windowed'
    if runtime_listener and (type(port) is not int or not 1 <= port <= 65535):
        raise ValueError("The runtime listener requires a private UDP port")
    resident_host = options.get("resident_title") and options.get("native_events")
    if not runtime_listener and not options.get("resident_title"):
        arguments += " -MULTIHOME=127.0.0.1"
        if port is not None:
            arguments += f" -port={port}"
    info = None
    if headless:
        role = "host" if port is not None or resident_host else "guest"
        if (render_capture != role or options.get("embedded_engine") or options.get("title_fixture")
                or options.get("inspect_title_profile")):
            arguments += " -nullrhi"
        else:
            env["SILVERFISH_COOP_FIXTURE_CAPTURE"] = "1"
        arguments += (" -RenderOffScreen -nosound -ResX=640 -ResY=480"
                      " -ini:Input:[/Script/Engine.InputSettings]:DefaultViewportMouseCaptureMode=NoCapture,"
                      "[/Script/Engine.InputSettings]:DefaultViewportMouseLockMode=DoNotLock")
        info = subprocess.STARTUPINFO()
        info.dwFlags |= subprocess.STARTF_USESHOWWINDOW
        info.wShowWindow = subprocess.SW_HIDE
    from .win_job import GameProcess

    return GameProcess(arguments, executable=game, cwd=game.parent, env=env, startupinfo=info)


async def stop_game(process) -> None:
    process.close_job()
    await asyncio.to_thread(process.wait, timeout=10)


def _enemy_row(data: dict, key: str, actor: str, row: dict) -> None:
    if actor in ENEMY_LOOT_ACTORS:
        data.setdefault(key + "_by_actor", {})[actor] = row
        if actor != ENEMY_LOOT_ACTORS[actor].actors[0]:
            return
    data[key] = row


def _finite(value: str) -> float | None:
    if value == "-":
        return None
    number = float(value)
    if not math.isfinite(number):
        raise ValueError("Snapshot contained a non-finite number")
    return number


def _store_crate_state(data: dict, area: str, crate: str, state: str, angle_text: str | None = None) -> None:
    row = {"map": area, "crate": crate, "state": state}
    if angle_text is not None:
        angle, lid = _finite(angle_text), random_lid(crate)
        if state != "exhausted" or not lid or not valid_lid_angle(lid, angle):
            raise ValueError("Invalid stock lid pose")
        row[lid[0]] = angle
    data.setdefault("native_loot_crates", {})[crate] = row


def _read_crate_state(data: dict, fields: list[str]) -> None:
    _, raw_index, state, replenished, locked, angle, *occurrence = fields
    area = data.get("map")
    if raw_index.isascii() and raw_index.isdecimal():
        index = int(raw_index)
        if not 0 < index < len(CRATE_NAMES_BY_INDEX):
            raise ValueError("Unknown stock crate index")
        crate = CRATE_NAMES_BY_INDEX[index]
    else:
        crate = raw_index
    if (not area or data.get("state") not in ("hosting", "connected") or crate_area(crate) != area
            or state not in ("ready", "exhausted") or replenished not in {"0", "1"}
            or locked not in {"-", "0", "1"} or locked != "-" and not lockable_container(crate, area)
            or crate in data.get("native_loot_crates", {})
            or occurrence and (len(occurrence) != 1 or state != "ready" or "|" not in crate
                               or data["state"] != "connected"
                               or not re.fullmatch(r"[0-9]{1,10}\.[1-9][0-9]{0,9}", occurrence[0]))):
        raise ValueError("Invalid stock crate state")
    if replenished == "1":
        pawn = data["pawns"].get("local", {}).get("name")
        if data.get("state") != "hosting" or state != "ready" or not pawn:
            raise ValueError("Invalid replenished stock crate")
        data.setdefault(native_loot.REPLENISHED, {})[crate] = {"map": area, "crate": crate, "pawn": pawn}
    _store_crate_state(data, area, crate, state, None if angle == "-" else angle)
    if occurrence:
        data["native_loot_crates"][crate]["occurrence"] = occurrence[0]
    if locked != "-":
        data.setdefault(native_loot.VEHICLE_LOCKS, {})[crate] = locked == "1"


def _parse_stock_loot_receipt(fields: list[str]) -> dict:
    count = int(fields[12])
    if crate_area(fields[3]) != fields[2] or not 0 <= count <= loot_capacity(fields[3]):
        raise ValueError("Stock container receipt has an unqualified map or item count")
    result = {
        "action": fields[1], "map": fields[2], "crate": fields[3], "pawn": fields[4],
        "ok": fields[5] == "1", "status": fields[6], "looted": fields[7] == "1",
        "lucky_looter": fields[8] == "1", "trait_source": fields[9], "trait_calls": int(fields[10]),
        "distance": _finite(fields[11]), "item_count": count, "invoked": fields[13] == "1",
        "items": [], "escrow_slot": fields[14] if len(fields) >= 15 else "-",
    }
    if len(fields) >= 16 and fields[15] == "1":
        result["retained"] = True
    if len(fields) == 17 and fields[16] == "1":
        result["memory_escrow"] = True
    return result


def _parse_stock_loot_item(fields: list[str]) -> dict:
    item = {"actor": fields[1], "class_path": fields[2]}
    if len(fields) >= 4:
        item["guid"] = fields[3]
    if len(fields) >= 13:
        position, rotation, scale = fields[-9:-6], fields[-6:-3], fields[-3:]
        transform = dict(position=list(map(_finite, position)),
                         rotation=list(map(_finite, rotation)), scale=list(map(_finite, scale)))
        if not valid_item_transform(transform):
            raise ValueError("Stock loot actor reported an invalid transform")
        item["transform"] = transform
        if len(fields) == 14:
            raw_ammo = int(fields[4])
            if not -(2**31) <= raw_ammo < 2**31:
                raise ValueError("Stock loot actor reported invalid ammo")
            item["ammo"] = raw_ammo
    return item


def _parse_crate_outcome(raw: str, request: tuple[str, ...]) -> dict:
    rows = [row.split("\t") for row in raw.splitlines()] if len(raw) <= 65536 and raw.endswith("\n") else []
    adopter = request[1] in (native_crate_outcome.ADOPT, native_crate_outcome.RECOVER)
    crate, scope = request[3:5] if adopter else request[2:4]
    phase = "hosting" if adopter else "connected"
    area = crate_area(crate)
    if (not rows or len(rows[0]) != 9 or rows[0][:7] != [
            native_crate_outcome.REPLY, "1", request[0], phase, area, crate, scope,
    ]):
        raise RuntimeError("The stock crate outcome receipt did not match the request")
    status, message = rows[0][7:]
    if status == "error" and message and len(rows) == 1:
        if request[1] == native_crate_outcome.RECOVER and message == native_crate_outcome.RECEIPT_UNAVAILABLE:
            raise LocalCommandReplyUnavailable(message)
        raise native_crate_outcome.Refused(message)
    if status != "accepted" or adopter and message != "adopted":
        raise RuntimeError("The stock crate outcome payload did not verify")
    result = {"map": area, "state": phase, "crate": crate, "scope": scope, "message": message}
    if (adopter or message == "unavailable") and len(rows) == 1:
        return result
    try:
        if adopter or message != "rolled" or len(rows) < 2 or len(rows[1]) != 4:
            raise ValueError("Unexpected stock crate outcome structure")
        tag, lucky, source, calls = rows[1]
        lid = {}
        if native_loot.resident_vehicle(crate, area):
            if len(rows[-1]) != 2 or rows[-1][0] != native_loot.LID_TARGET_REPLY:
                raise ValueError("Missing stock vehicle lid")
            angle = _finite(rows.pop()[1])
            if not native_loot.valid_lid_angle(native_loot.random_lid(crate), angle):
                raise ValueError("Unqualified stock vehicle lid")
            lid = {"lid_roll": angle}
        junk = []
        while len(rows) > 2 and rows[-1][0] == native_crate_outcome.JUNK_ROW:
            _, index, stock = rows.pop()
            if len(index) != 1 or index not in "0123456":
                raise ValueError("Unexpected stock physics loot slot")
            junk.append([int(index), stock])
        junk.reverse()
        if (len(rows) % 2 or tag != "loot-traits" or lucky not in ("0", "1")
                or (len(rows) - 2) // 2 > loot_capacity(crate)):
            raise ValueError("Unexpected stock crate outcome traits")
        items, typed = [], []
        for item_row, typed_row in zip(rows[2::2], rows[3::2], strict=True):
            if len(item_row) != 14 or item_row[0] != "native-loot-item" or len(typed_row) != 3 or typed_row[:2] != [
                    "loot-typed", item_row[3]]:
                raise ValueError("Unexpected stock crate outcome item")
            items.append(_parse_stock_loot_item(item_row))
            typed.append(typed_row[2])
        if junk and not native_crate_outcome.valid_junk(junk, crate, len(items)):
            raise ValueError("Unexpected stock physics loot rows")
        result["outcome"] = {"lucky_looter": lucky == "1", "trait_source": source, "trait_calls": int(calls),
                             "items": items, "typed": typed, **lid}
        if junk:
            result["outcome"]["junk"] = junk
        return result
    except ValueError as error:
        raise RuntimeError("The stock crate outcome payload did not verify") from error


def _parse_queued_crate_outcome(reply: bytes, sequence: str, crate: str) -> dict | native_crate_outcome.Refused | None:
    try:
        return _parse_crate_outcome(reply.decode("utf-8").rstrip("\n") + "\n",
                                    (sequence, native_crate_outcome.LOCAL_ROLL, crate, sequence))
    except native_crate_outcome.Refused as error:
        return error
    except (ValueError, RuntimeError):
        return None


def split_crate_input_outcomes(game: dict, inputs: list[bytes]) -> tuple[list[bytes], dict]:
    """Read compact local results from the same input record as their initiating press."""
    presses, outcomes = [], {}
    area, pawn = game.get("map"), game.get("pawns", {}).get("local", {}).get("name")
    for record in inputs:
        press, _, reply = record.partition(b"\n")
        if not reply or not press.startswith(b"loot-crate-open\t"):
            presses.append(record)
            continue
        presses.append(press)
        try:
            _, source, crate, owner, sequence = press.decode("ascii").split("\t")
            if ((source, owner) != (area, pawn) or not native_crate_outcome.supported(crate, area)
                    or not 0 < len(sequence) <= 16 or not sequence.isdigit() or not 0 < int(sequence) < 2**53):
                continue
        except ValueError:
            continue
        if (outcome := _parse_queued_crate_outcome(reply, sequence, crate)) is not None:
            outcomes[int(sequence), crate] = outcome
    return presses, outcomes


def _parse_local_stock_loot(raw: str, request: tuple[str, ...], *, opening: bool) -> dict:
    tag = "native-loot-open-reply" if opening else "native-loot-inspection-reply"
    byte_key = native_loot.OPEN_REPLY_BYTES if opening else native_loot.INSPECTION_BYTES
    limit = 16384 if opening else 4096
    rows = [line.split("\t") for line in raw.splitlines()] if len(raw) <= limit and raw.endswith("\n") else []
    if len(rows) < 2 or rows[0] != [tag, "1"]:
        raise RuntimeError("The local stock loot reply was malformed")
    ack = rows[1]
    if len(ack) != 4 or ack[:2] != ["ack", request[0]]:
        raise RuntimeError("The local stock loot reply did not match the request")
    if ack[2] == "error" and len(rows) == 2:
        raise RuntimeError(ack[3] or "The game declined the stock loot request")
    resident_open = opening and len(request) == 8
    valid_request = ((len(request) == 6 or (resident_open and _held_input_sequence(request[6])))
                     if opening else len(request) == 4)
    if not valid_request or ack[2] != "accepted" or len(rows) < 3 or len(rows[2]) != 17:
        raise RuntimeError("The local stock loot reply was incomplete")
    row = rows[2]
    pawn, crate = request[2:4]
    if (row[0:2] != ["native-loot", "open" if opening else "inspect"] or row[3:5] != [crate, pawn]
            or any(row[index] not in ("0", "1") for index in (5, 7, 8, 13, 16)) or row[15] != "0"
            or (resident_open and (row[2] != request[7] or native_loot.crate_area(crate) != request[7]))):
        raise RuntimeError("The local stock loot reply had an invalid scope or result")
    if opening:
        if (request[5] != "memory-escrow" or row[6] == "unlocked"
                or (row[14], row[16]) != ((request[4], "1") if row[5] == "1" else ("-", "0"))):
            raise RuntimeError("The local stock loot reply had an invalid escrow result")
    elif len(rows) != 3 or any(row[index] != "0" for index in (7, 10, 12, 13, 16)) or row[14] != "-":
        raise RuntimeError("The local stock loot reply had an invalid inspection result")
    try:
        proof = _parse_stock_loot_receipt(row)
        items = rows[3:]
        if items and items[0][0] == native_loot.LID_TARGET_REPLY:
            target = items.pop(0)
            lid = native_loot.random_lid(crate)
            if (not resident_open or not proof["ok"] or not proof["invoked"] or not proof["looted"] or not lid
                    or not native_loot.resident_vehicle(crate, proof["map"]) or len(target) != 2
                    or not native_loot.valid_lid_angle(lid, angle := _finite(target[1]))):
                raise ValueError("Invalid stock trunk lid target")
            proof["lid_target"] = angle
        if proof["item_count"] != len(items) or any(
            len(item) != 14 or item[0] != "native-loot-item" for item in items
        ):
            raise ValueError("Incomplete stock loot item receipt")
        proof["items"] = [_parse_stock_loot_item(item) for item in items]
    except ValueError as error:
        raise RuntimeError("The local stock loot reply was malformed") from error
    return {"state": "hosting", "map": proof["map"], "native_loot": proof, "ack": {
        "id": request[0], "result": "accepted", "message": ack[3]},
        byte_key: len(raw.encode("utf-8"))}


def _parse_world_view(fields: list[str], phase: str | None) -> dict:
    row = {"mode": fields[1], "map": fields[2], "actor": fields[3], "epoch": fields[4],
           "sequence": int(fields[5]), "sun_visible": fields[13] == "1", "sun_intensity": _finite(fields[14]),
           "clock_text": fields[18], "save_unchanged": fields[19] == "1", "sky_verified": fields[20] == "1"}
    row.update(zip(("game_seconds", "pitch", "yaw", "roll", "sun_x", "sun_y", "sun_z"), map(_finite, fields[6:13])))
    row.update(zip(("sky_r", "sky_g", "sky_b"), map(_finite, fields[15:18])))
    if len(fields) >= 27:
        row.update(zip(WORLD_WEATHER_FIELDS, map(_finite, fields[21:26])))
        row["weather_verified"] = fields[26] == "1"
    if len(fields) == 32:
        rain = list(map(_finite, fields[27:31]))
        if native_weather_view.valid_rain(rain):
            row.update(zip(native_weather_view.RAIN_FIELDS, rain))
            row["rain_verified"] = fields[31] == "1"
            if fields[31] == "nullrhi" and fields[1] == "applied" and rain[0] > 0 and phase == "connected":
                row["rain_skipped_nullrhi"] = True
    return row


def _held_input_sequence(value: str) -> int:
    if 0 < len(value) <= 16 and value.isascii() and value.isdecimal() and 0 < (number := int(value)) < 2**53:
        return number
    return 0


def _guest_reload_intent(fields: list[str]) -> dict | None:
    if (len(fields) not in (6, 7) or fields[0] != "native-guest-reload-intent"
            or not (sequence := _held_input_sequence(fields[3])) or not valid_guid(fields[4])
            or fields[5] not in {"primary", "loki"} or len(fields) == 7 and fields[6] not in AMMO_BY_PATH):
        return None
    intent = {"map": fields[1], "pawn": fields[2], "sequence": sequence, "guid": fields[4], "barrel": fields[5]}
    if len(fields) == 7:
        intent["ammo_class"] = fields[6]
    return intent


class Bridge:
    """A single controller for one game's local, allowlisted commands."""

    def __init__(self, directory: Path, process: subprocess.Popen):
        self.directory = directory
        self.process = process
        self.input_namespace = uuid.uuid4()
        self.input_offset = 0
        self.death_offset = 0
        self.zone_offset = 0
        self.transport_offsets = dict.fromkeys(("gold", "blue", "stardust", "fruiting-stardust", "red", "green", "purple"), 0)
        self.matrix_offset = 0
        self.authored_zone_offset = 0
        self.rest_offset = 0
        self.inventory_view_offset = 0
        self.primary_input_offset = 0
        self.held_fire_offset = self.held_fire_sequence = 0
        self.host_camera_input_offset = 0
        self.shop_view_offset = 0
        self.broker_input_offset = 0
        self.wire_board_offset = 0
        self.dialogue_offset = 0
        self.mosby_station_offset = 0
        self._input_wake_sizes: dict[str, int] = {}
        self._status_revision: tuple[int, int] | None = None
        self._status_text = ""
        self._status_snapshot: dict | None = None
        self.status_error: str | None = None
        self.local_bridge = None
        self.resident_guest_lifecycle = False
        self.resident_guest_native_status = False
        self.resident_host_native_status = False
        self.resident_status = None
        self._local_interaction_records = deque(maxlen=64)
        self._local_menu_inputs = {tag: deque(maxlen=64) for tag in
                                   (b"wire-board", b"dialogue-input", b"inventory-view", b"shop-view",
                                    native_resident_barter_guest.EVENT_ROW.encode(), native_resident_barter_guest.CONFIRM_ROW.encode(),
                                    native_broker.GUEST_INPUT, native_broker.HOST_INPUT, native_broker.OFFER_INPUT,
                                    native_resident_sewer.INPUT,
                                    native_rest.SELECTION.encode())}
        self._guest_update_wakeup = asyncio.Event()
        self._local_crate_records = deque(maxlen=64)
        self._local_resident_crate_presses: deque[bytes] = deque()
        self._local_resident_host_crate_presses: deque[bytes] = deque()
        self._local_resident_loot_presses: deque[bytes] = deque()
        self._local_resident_placed_presses: deque[bytes] = deque()
        self._local_resident_drop_inputs: deque[bytes] = deque()
        self._local_resident_drop_motion: deque[bytes] = deque()
        self._local_resident_transport_inputs: deque[bytes] = deque()
        self._local_resident_host_drop_presses: deque[bytes] = deque()
        self._local_personal_inventory_records: deque[bytes] = deque()
        self._local_door_confirmations: deque[bytes] = deque()
        self._local_door_presses: deque[bytes] = deque()
        self._local_resident_power_presses: deque[bytes] = deque()
        self._local_resident_mindcore_presses: deque[bytes] = deque()
        self._local_resident_tape_presses: deque[bytes] = deque()
        self._local_resident_sealed_host: deque[bytes] = deque()
        self._local_resident_ladder_records: deque[bytes] = deque()
        self._local_death_records = deque(maxlen=64)
        self._local_resident_party_fatals = deque()
        self._local_resident_party_presses = deque()
        self._local_zone_records = deque(maxlen=64)
        self._local_authored_zone_records = deque(maxlen=64)
        self._local_stardust_records = deque(maxlen=64)
        self._local_fruiting_stardust_records = deque(maxlen=64)
        self._local_melee_records = deque(maxlen=64)
        self._local_melee_contacts = deque(maxlen=64)
        self._local_cooked_meals = deque(maxlen=16)
        self._local_prop_carry_records = deque(maxlen=64)
        self._local_primary_records = deque(maxlen=64)
        self._local_reload_records = deque(maxlen=64)
        self._local_host_camera_records = deque(maxlen=64)
        self._local_held_fire_records = deque(maxlen=64)
        self._local_held_aim = None
        self.status_source = "file"
        self._local_status = None
        self._file_command_lock = asyncio.Lock()
        self._local_world_view = None
        self._local_guest_health = None
        self._local_avatar_receipt = None
        self._local_wallet = None
        self._local_guest_weapon = None

    def wake_guest_update(self) -> None:
        self._guest_update_wakeup.set()

    async def wait_for_interaction(self, timeout: float, *, wake_if=None, wake_event: asyncio.Event | None = None,
                                   guest=False) -> None:
        """Wake for local input, a new game frame, or pending network work."""
        guest_wake = guest and wake_event is None
        if guest_wake:
            wake_event = self._guest_update_wakeup
        deadline = time.monotonic() + timeout
        streams = [("input.tsv", self.input_offset)] if self.local_bridge is None else []
        if guest:
            if self.local_bridge is None:
                streams.extend((("native-guest-primary-events", self.primary_input_offset),
                                ("native-guest-held-fire-events", self.held_fire_offset),
                                ("native-dialogue-events", self.dialogue_offset),
                                ("native-inventory-view-events", self.inventory_view_offset),
                                ("native-shop-view-events", self.shop_view_offset),
                                ("native-wire-board-events", self.wire_board_offset)))
            streams.extend((
                ("native-mosby-station-events", self.mosby_station_offset),
            ))
        waited = False
        while (remaining := deadline - time.monotonic()) > 0:
            if ((wake_event is not None and wake_event.is_set()) or (wake_if is not None and wake_if())
                    or (self.local_bridge is not None
                        and (self.local_bridge.input_ready() or self.local_bridge.status_ready()))):
                break
            if self.status_source == "file":
                try:
                    published = (self.directory / "status.tsv").stat()
                except OSError:
                    pass
                else:
                    if (published.st_mtime_ns, published.st_size) != self._status_revision:
                        break
            ready = False
            for filename, offset in streams:
                try:
                    size = (self.directory / filename).stat().st_size
                except OSError:
                    continue
                # A partial record or a disabled consumer may leave unread bytes.
                # Wake once for each append and let the consumer keep its own offset.
                if size > offset and size != self._input_wake_sizes.get(filename):
                    self._input_wake_sizes[filename] = size
                    ready = True
            if ready:
                break
            delay = min(.025, remaining)
            waited = True
            if wake_event is None:
                await asyncio.sleep(delay)
            else:
                try:
                    async with asyncio.timeout(delay):
                        await wake_event.wait()
                    break
                except TimeoutError:
                    pass
        if guest_wake:
            self._guest_update_wakeup.clear()
        if not waited:
            # A ready native frame can resolve the wait inline. Give network
            # callbacks a turn before processing another batch.
            await asyncio.sleep(0)

    def _take_local_inputs(self, pending: deque[bytes], *, limit: int | None = None) -> list[bytes]:
        # Keep unread interaction, combat, and travel inputs in the native FIFO until their collectors have room.
        room = INPUT_CAPACITY - max(
                        len(self._local_interaction_records), len(self._local_crate_records), len(self._local_door_confirmations),
                        len(self._local_door_presses), len(self._local_resident_power_presses),
                        len(self._local_resident_mindcore_presses),
                        len(self._local_resident_tape_presses),
                        len(self._local_resident_sealed_host),
                        len(self._local_resident_ladder_records),
                        len(self._local_resident_crate_presses), len(self._local_resident_host_crate_presses),
                        len(self._local_resident_loot_presses), len(self._local_resident_placed_presses),
                        len(self._local_resident_drop_inputs), len(self._local_resident_host_drop_presses),
                        len(self._local_resident_drop_motion), len(self._local_resident_transport_inputs),
                        len(self._local_personal_inventory_records),
                        len(self._local_primary_records), len(self._local_reload_records), len(self._local_held_fire_records),
                        len(self._local_host_camera_records),
                        len(self._local_death_records), len(self._local_zone_records),
                        len(self._local_resident_party_fatals), len(self._local_resident_party_presses),
                        len(self._local_authored_zone_records), len(self._local_stardust_records),
                        len(self._local_fruiting_stardust_records), len(self._local_prop_carry_records))
        if room and self.local_bridge is not None and self.local_bridge.input_ready():
            for record in self.local_bridge.read_input(room):
                menu_inputs = self._local_menu_inputs.get(record.partition(b"\t")[0])
                if menu_inputs is not None:
                    menu_inputs.append(record)
                    self.wake_guest_update()
                elif record.startswith((b"loot-crate-open\t", b"loot-lockpick\t", native_loot.LOCKPICK_RESIDENT_INPUT)):
                    self._local_crate_records.append(record)
                elif record.startswith(native_ladder.INPUT):
                    self._local_resident_ladder_records.append(record)
                elif record.startswith(b"native-resident-crate-press\t"):
                    self._local_resident_crate_presses.append(record)
                elif record.startswith(b"native-resident-crate-host\t"):
                    self._local_resident_host_crate_presses.append(record)
                elif record.startswith(b"native-resident-world-loot-press\t"):
                    self._local_resident_loot_presses.append(record)
                elif record.startswith(b"native-resident-world-loot-host\t"):
                    self._local_resident_host_drop_presses.append(record)
                elif record.startswith((native_resident_inventory_drop.INPUT, *native_resident_inventory_drop.HOST_INPUTS)):
                    self._local_resident_drop_inputs.append(record)
                elif record.startswith((native_resident_inventory_drop.MOTION_INPUT,
                                        native_resident_inventory_drop.HOST_MOTION_INPUT)):
                    self._local_resident_drop_motion.append(record)
                elif record.startswith(b"native-resident-transport-input\t"):
                    self._local_resident_transport_inputs.append(record)
                elif record.startswith((native_resident_placed_pickup.HOST_INPUT, native_resident_placed_pickup.GUEST_INPUT)):
                    self._local_resident_placed_presses.append(record)
                elif record.startswith(native_sealed_package.HOST_INPUT):
                    self._local_resident_sealed_host.append(record)
                elif record.startswith((native_inventory_layout.INPUT, native_resident_consumable.INPUT, native_sealed_package.INPUT,
                                        native_resident_passives.INPUT,
                                        native_stock_quest_journal.PHOTO_INPUT, native_stock_quest_journal.DIALOGUE_INPUT,
                                        native_stock_quest_journal.DIALOGUE_TURNIN_INPUT, native_flare.RESIDENT_INPUT,
                                        *native_resident_combat.INPUTS)):
                    self._local_personal_inventory_records.append(record)
                elif record.startswith(b"stock-door-settled\t"):
                    self._local_door_confirmations.append(record)
                elif record.startswith(b"native-stock-door-press\t"):
                    self._local_door_presses.append(record)
                elif record.startswith(native_stock_switch.RESIDENT_INPUT):
                    self._local_resident_power_presses.append(record)
                elif record.startswith(native_mindcore_carry.RESIDENT_INPUT):
                    self._local_resident_mindcore_presses.append(record)
                    self.wake_guest_update()
                elif record.startswith(native_resident_tape.INPUT):
                    self._local_resident_tape_presses.append(record)
                    self.wake_guest_update()
                elif record.startswith(b"downed\t"):
                    self._local_death_records.append(record)
                elif record.startswith(native_resident_party.FATAL):
                    self._local_resident_party_fatals.append(record)
                elif record.startswith(native_resident_party.PRESS):
                    self._local_resident_party_presses.append(record)
                    self.wake_guest_update()
                elif record.startswith(b"request\t"):
                    self._local_zone_records.append(record)
                elif record.startswith(b"authored-request\t"):
                    self._local_authored_zone_records.append(record)
                elif record.startswith(b"stardust-request\t"):
                    self._local_stardust_records.append(record)
                elif record.startswith(b"fruiting-stardust-request\t"):
                    self._local_fruiting_stardust_records.append(record)
                elif record.startswith(b"native-guest-melee-edge\t"):
                    self._local_melee_records.append(record)
                elif record.startswith(b"native-guest-melee-contact\t"):
                    self._local_melee_contacts.append(record)
                elif record.startswith((b"native-guest-cooked-meal\t", native_guest_consumable.COOKED_MEAL_INPUT)):
                    self._local_cooked_meals.append(record)
                elif record.startswith(b"native-prop-carry-input\t"):
                    self._local_prop_carry_records.append(record)
                elif record.startswith(b"native-guest-primary-intent\t"):
                    self._local_primary_records.append(record)
                elif record.startswith(b"native-guest-reload-intent\t"):
                    self._local_reload_records.append(record)
                elif record.startswith(b"native-host-camera-intent\t"):
                    self._local_host_camera_records.append(record)
                elif record.startswith(b"native-guest-held-fire-intent\t"):
                    self._local_held_fire_records.append(record)
                elif record.startswith(b"native-guest-held-aim\t"):
                    fields = record.decode("utf-8", errors="replace").split("\t")
                    if len(fields) == 6 and valid_shot_view(fields[5]):
                        self._local_held_aim = (*fields[1:4], _held_input_sequence(fields[4]), fields[5])
                else:
                    self._local_interaction_records.append(record)
        if limit is not None and limit < len(pending):
            return [pending.popleft() for _ in range(limit)]
        records = list(pending)
        pending.clear()
        return records

    def stock_door_confirmations(self):
        return self._take_local_inputs(self._local_door_confirmations)

    def resident_party_fatals(self):
        return self._take_local_inputs(self._local_resident_party_fatals)

    def resident_party_presses(self):
        return self._take_local_inputs(self._local_resident_party_presses)

    def stock_door_presses(self) -> list[tuple[str, str, str, str, str, int, str]]:
        presses = []
        for raw in self._take_local_inputs(self._local_door_presses):
            fields = raw.decode("ascii", errors="replace").split("\t")
            if len(fields) != 8:
                continue
            _, session, visit, scope, area, pawn, sequence, target = fields
            actor = native_stock_door.target_actor(target)
            press = _held_input_sequence(sequence)
            if (press and all(re.fullmatch(r"[0-9a-f]{32}", value) and value != "0" * 32
                              for value in (session, visit, scope))
                    and pawn.startswith("Player_FP_C ") and len(pawn) <= 512
                    and target.rpartition("|")[2] in {"open", "closed", *native_stock_door.STOCK_DIRECTIONS}
                    and native_stock_door.matches_area(actor, area)):
                presses.append((session, visit, scope, area, pawn, press, target))
        return presses

    def resident_mindcore_inputs(self) -> list[tuple]:
        return [event for raw in self._take_local_inputs(self._local_resident_mindcore_presses)
                if (event := native_mindcore_carry.parse_resident_input(raw)) is not None]

    def resident_tape_inputs(self) -> list[tuple]:
        return [event for raw in self._take_local_inputs(self._local_resident_tape_presses)
                if (event := native_resident_tape.parse_press(raw)) is not None]

    def resident_power_presses(self) -> list[tuple]:
        results = []
        for raw in self._take_local_inputs(self._local_resident_power_presses):
            press = native_inventory_layout.scoped_input(raw, native_stock_switch.RESIDENT_INPUT)
            if press and (outcome := native_stock_switch.local_outcome(press[2])) and int(outcome[2]) == press[1]:
                results.append(press)
        return results

    def native_crate_inputs(self) -> list[bytes]:
        return self._take_local_inputs(self._local_crate_records)

    def resident_personal_inputs(self, *, limit: int | None = None) -> list[native_inventory_layout.PersonalInput]:
        records = []
        for record in self._take_local_inputs(self._local_personal_inventory_records, limit=limit):
            if entry := (native_inventory_layout.parse_input(record) or native_resident_consumable.parse_input(record)
                         or native_sealed_package.parse_input(record)
                         or native_resident_passives.parse_input(record)
                         or native_stock_quest_journal.parse_photo_input(record)
                         or native_stock_quest_journal.parse_dialogue_input(record)
                         or native_stock_quest_journal.parse_dialogue_turnin_input(record)
                         or native_flare.parse_resident_input(record)
                         or native_resident_combat.parse_input(record)):
                records.append(entry)
        return records

    def resident_personal_input_pending(self) -> bool:
        return bool(self._local_personal_inventory_records)

    def resident_stock_transfers_pending(self) -> bool:
        # Route any native inputs waiting between worker polls without taking
        # the pickup or drop away from its normal collector.
        self._take_local_inputs(self._local_resident_drop_inputs, limit=0)
        return bool(self._local_resident_loot_presses or self._local_resident_placed_presses
                    or self._local_resident_drop_inputs)

    def resident_sealed_host_inputs(self, *, limit: int | None = None):
        return [row for raw in self._take_local_inputs(self._local_resident_sealed_host, limit=limit)
                if (row := native_sealed_package.parse_host_input(raw)) is not None]

    @staticmethod
    def _resident_loot_press(raw: bytes, count: int) -> tuple[str, ...] | None:
        try:
            fields = tuple(raw.decode("ascii").split("\t"))
        except UnicodeError:
            return None
        if len(fields) != count:
            return None
        session, visit, scope, area, pawn = fields[1:6]
        if native_world_loot.resident_scope("@".join((session, visit, scope, pawn)), area) is None:
            return None
        return fields

    def resident_ladder_records(self) -> list[bytes]:
        return self._take_local_inputs(self._local_resident_ladder_records)

    def resident_crate_presses(self) -> list[tuple[str, str, str, str, str, int, str,
                                                   dict | native_crate_outcome.Refused | None]]:
        presses = []
        for raw in self._take_local_inputs(self._local_resident_crate_presses):
            prefix, _, reply = raw.partition(b"\n")
            row = self._resident_loot_press(prefix, 8)
            if row:
                _, session, visit, scope, area, pawn, sequence, crate = row
                if (press := _held_input_sequence(sequence)) and native_crate_outcome.supported(crate, area, resident=True):
                    # The bridge reader strips the terminating newline. Include it in the negotiated size.
                    size = len(raw) + (not raw.endswith(b"\n"))
                    outcome = (_parse_queued_crate_outcome(reply, str(press), crate)
                               if reply and size <= CRATE_OUTCOME_INPUT_LIMIT else None)
                    presses.append((session, visit, scope, area, pawn, press, crate, outcome))
        return presses

    def resident_world_loot_presses(self) -> list[tuple[str, str, str, str, str, str, str, int, bool]]:
        presses = []
        for raw in self._take_local_inputs(self._local_resident_loot_presses):
            row = self._resident_loot_press(raw, 9)
            if row:
                _, session, visit, scope, area, pawn, projection, identity, sequence = row
                if target := native_world_loot.target_parts(f"world-loot:{projection}:{identity}:{sequence}"):
                    presses.append((session, visit, scope, area, pawn, *target, sequence.endswith(":heard")))
        return presses

    def resident_transport_requests(self, game):
        from .native_resident_transport import parse_input

        return [request for raw in self._take_local_inputs(self._local_resident_transport_inputs)
                if (request := parse_input(raw + b"\n", game)) is not None]

    def resident_drop_inputs(self, area, *, host_epoch=None, limit=None):
        prefix = native_resident_inventory_drop.HOST_INPUT if host_epoch else native_resident_inventory_drop.INPUT
        return [outcome for raw in self._take_local_inputs(self._local_resident_drop_inputs, limit=limit)
                if raw.startswith(prefix)
                and (outcome := native_resident_inventory_drop.parse_input(raw, area, host_epoch=host_epoch)) is not None]

    def resident_host_drop_births(self, area, epoch):
        return [outcome for raw in self._take_local_inputs(self._local_resident_drop_inputs)
                if (outcome := native_resident_inventory_drop.parse_host_input(raw, area, epoch)) is not None]

    def resident_drop_motion(self, area, *, host_epoch=None):
        prefix = native_resident_inventory_drop.HOST_MOTION_INPUT if host_epoch else native_resident_inventory_drop.MOTION_INPUT
        return [pose for raw in self._take_local_inputs(self._local_resident_drop_motion)
                if raw.startswith(prefix)
                and (pose := native_resident_inventory_drop.parse_motion(raw, area, host_epoch=host_epoch)) is not None]

    def resident_host_drop_presses(self):
        presses = []
        for raw in self._take_local_inputs(self._local_resident_host_drop_presses):
            try:
                _, scope, area, pawn, projection, identity, sequence = raw.decode("ascii").split("\t")
            except (ValueError, UnicodeError):
                continue
            if target := native_world_loot.target_parts(f"world-loot:{projection}:{identity}:{sequence}"):
                presses.append((scope, area, pawn, target))
        return presses

    def resident_host_crate_presses(self):
        presses = []
        for raw in self._take_local_inputs(self._local_resident_host_crate_presses):
            try:
                tag, scope, area, pawn, serial, crate = raw.decode("ascii").split("\t")
            except (UnicodeError, ValueError):
                continue
            if (tag == "native-resident-crate-host" and re.fullmatch(r"[0-9a-f]{32}", scope) and scope != "0" * 32
                    and native_world_loot.pawn_matches(area, pawn)
                    and (sequence := _held_input_sequence(serial))
                    and native_crate_outcome.supported(crate, area, resident=True)):
                presses.append((scope, area, pawn, sequence, crate))
        return presses

    def resident_host_crate_ready(self):
        return bool(self._local_resident_host_crate_presses)

    def resident_placed_pickup_ready(self):
        return bool(self._local_resident_placed_presses)

    def resident_placed_pickup_presses(self, *, host=False):
        presses = []
        for raw in self._take_local_inputs(self._local_resident_placed_presses):
            prefix = native_resident_placed_pickup.HOST_INPUT if host else native_resident_placed_pickup.GUEST_INPUT
            if not raw.startswith(prefix):
                continue
            try:
                fields = tuple(raw[len(prefix):].decode("ascii").split("\t"))
            except UnicodeError:
                continue
            required = 6 if host else 8
            auto_equip = len(fields) == required + 1 and fields[-1] == "auto"
            if len(fields) != required + auto_equip:
                continue
            *identity, source, class_path, serial = fields[:required]
            if (sequence := _held_input_sequence(serial)) and native_resident_placed_pickup.source_map(source, class_path) == identity[-2]:
                presses.append((*identity, source, class_path, sequence, auto_equip))
        return presses

    def resident_broker_presses(self, *, host=False):
        tag = native_broker.HOST_INPUT if host else native_broker.GUEST_INPUT
        for raw in self._take_local_inputs(self._local_menu_inputs[tag]):
            try:
                fields = tuple(raw.decode("ascii").split("\t"))
            except UnicodeError:
                continue
            if len(fields) != (6 if host else 8):
                continue
            *identity, sequence, station = fields[1:]
            if ((serial := _held_input_sequence(sequence)) and station == native_broker.STATION
                    and identity[-2] == native_broker.BLACK_MARKET):
                yield tuple(identity), serial, station

    def resident_broker_offers(self):
        for raw in self._take_local_inputs(self._local_menu_inputs[native_broker.OFFER_INPUT]):
            try:
                fields = tuple(raw.decode("ascii").split("\t"))
            except UnicodeError:
                continue
            if len(fields) != 9:
                continue
            _, session, visit, scope, area, pawn, sequence, speaker, quest = fields
            if (serial := _held_input_sequence(sequence)) and native_broker.stock_offer(area, speaker, quest):
                yield (session, visit, scope, area, pawn), serial, speaker, quest

    def stock_interaction_ready(self, *, crates=False) -> bool:
        pending = ((self._local_crate_records, self._local_resident_crate_presses) if crates else
                   (self._local_interaction_records, self._local_door_presses, self._local_resident_loot_presses,
                    self._local_resident_power_presses, self._local_resident_placed_presses))
        return bool(any(pending)
                    or self.local_bridge is not None and self.local_bridge.input_ready())

    def native_melee_input_requests(self):
        return [edge for raw in self._take_local_inputs(self._local_melee_records)
                if (edge := native_guest_melee.input_record(raw)) is not None]

    def native_melee_contacts(self):
        return [contact for raw in self._take_local_inputs(self._local_melee_contacts)
                if (contact := native_guest_melee.contact_record(raw)) is not None]

    def native_cooked_meals(self) -> list[bytes]:
        return self._take_local_inputs(self._local_cooked_meals)

    def native_prop_carry_inputs(self) -> list[bytes]:
        return self._take_local_inputs(self._local_prop_carry_records)

    def interactions(self) -> list[tuple[str, str | None]]:
        """Consume complete local input records once, even if writing is in progress."""
        if self.local_bridge is not None:
            records = self._take_local_inputs(self._local_interaction_records)
        else:
            try:
                with (self.directory / "input.tsv").open("rb") as stream:
                    stream.seek(self.input_offset)
                    batch = stream.read(4096)
            except OSError:
                return []
            end = batch.rfind(b"\n") + 1
            self.input_offset += end if end else len(batch) if len(batch) == 4096 else 0
            records = batch[:end].splitlines()
        results = []
        for line in records:
            fields = line.split(b"\t")
            if len(fields) not in (2, 3) or fields[0] != b"interact" or not fields[1].isdigit() or len(fields[1]) > 12:
                continue
            target = fields[2] if len(fields) == 3 else None
            if target is not None and not target.isascii():
                continue
            decoded = target.decode("ascii") if target is not None else None
            if (target is not None and decoded != native_subway_valve.INPUT
                    and target not in AUTHORED_PICKUP_TARGETS and not native_enemy_shells.target_parts(decoded)
                    and not native_guest_drop_projection.target_parts(decoded)
                    and not native_world_loot.target_parts(decoded)
                    and not native_stock_door.target_actor(decoded) and not native_stock_switch.input_target(decoded)
                    and not native_stock_switch.local_outcome(decoded)
                    and not native_loose_pickup.target_path(decoded)
                    and not native_critters.target_id(decoded)
                    and not native_ladder.target_parts(decoded)
                    and (len(target) != 32 or any(digit not in b"0123456789abcdef" for digit in target))):
                continue
            identity = uuid.uuid5(self.input_namespace, fields[1].decode("ascii")).hex
            results.append((int(fields[1]), identity, decoded))
        results.sort(key=lambda entry: entry[0])
        return [(identity, target) for _, identity, target in results]

    def native_inventory_view_requests(self) -> list[tuple[int, str, str, str]]:
        records = self._native_guest_input_records(self._local_menu_inputs[b"inventory-view"],
                                                  "native-inventory-view-events", "inventory_view_offset")
        events = []
        for line in records:
            fields = line.decode("utf-8", errors="replace").split("\t")
            if (len(fields) != 5 or fields[0] != "inventory-view"
                    or not fields[1].isascii() or not fields[1].isdigit() or len(fields[1]) > 16
                    or not 0 < (sequence := int(fields[1])) < 2**53
                    or fields[2] not in ("open", "closed")
                    or not 0 < len(fields[3]) <= 256 or not 0 < len(fields[4]) <= 512):
                continue
            events.append((sequence, fields[2], fields[3], fields[4]))
        return events

    def _native_guest_input_records(self, pending: deque[bytes], filename: str, offset_name: str,
                                    *, file_limit: int = 4096) -> list[bytes]:
        if self.local_bridge is not None:
            return self._take_local_inputs(pending)
        offset = getattr(self, offset_name)
        try:
            with (self.directory / filename).open("rb") as stream:
                stream.seek(offset)
                batch = stream.read(file_limit)
        except OSError:
            return []
        end = batch.rfind(b"\n") + 1
        setattr(self, offset_name, offset + (end or (len(batch) if len(batch) == file_limit else 0)))
        return batch[:end].splitlines()

    def native_primary_input_requests(self) -> list[tuple[int, str, str, str, str] | tuple[int, str, str, str, str, str]]:
        rows = self._native_guest_input_records(self._local_primary_records, "native-guest-primary-events", "primary_input_offset")
        events = []
        for line in rows:
            fields = line.decode("utf-8", errors="replace").split("\t")
            if (len(fields) not in (6, 7) or fields[0] != "native-guest-primary-intent"
                    or not fields[1].isascii() or not fields[1].isdigit() or len(fields[1]) > 16
                    or not 0 < (sequence := int(fields[1])) < 2**53
                    or not valid_guid(fields[4]) or fields[5] not in PRIMARY_KINDS
                    or len(fields[2]) > 256 or len(fields[3]) > 512):
                continue
            target = fields[6] if len(fields) == 7 else None
            if fields[5] in native_loot.PRY_TOOL_ACTIONS:
                if not target or not (lockable_container(target, fields[2]) or native_stock_door.matches_area(target, fields[2])):
                    continue
            elif fields[5] == "camera":
                if target is not None and (len(target) > 180 or not target.startswith("camera:")):
                    continue
            elif fields[5] == native_host_dig_live.GUEST_KIND:
                if target is not None and not native_host_dig_live.qualified_input(target):
                    continue
            elif target is not None and (fields[5] not in FIRE_CLASSES or not valid_primary_shot(fields[5], target)):
                continue
            events.append((sequence, *fields[2:]))
        return events

    def take_guest_reload_input(self, area: str | None, pawn: str | None) -> dict | None:
        records = self._take_local_inputs(self._local_reload_records)
        now_ms = int(time.time() * 1000)
        latest = None
        for raw in records:
            *fields, timestamp = raw.decode("utf-8", errors="replace").split("\t")
            if not 0 <= now_ms - (captured := _held_input_sequence(timestamp)) <= 500:
                continue
            intent = _guest_reload_intent(fields)
            if (intent and (intent["map"], intent["pawn"]) == (area, pawn)
                    and (latest is None or intent["sequence"] > latest["sequence"])):
                latest = {**intent, "captured_ms": captured}
        return latest

    def take_guest_held_aim(self):
        sample, self._local_held_aim = self._local_held_aim, None
        return sample

    def guest_held_fire_requests(self) -> list[tuple]:
        """Read ordered exact SMG edges without consuming an incomplete row."""
        rows = self._native_guest_input_records(self._local_held_fire_records, "native-guest-held-fire-events", "held_fire_offset")
        events = []
        for raw in rows:
            fields = raw.decode("utf-8", errors="replace").split("\t")
            if len(fields) not in (7, 8) or fields[0] != "native-guest-held-fire-intent":
                continue
            number, area, pawn, guid, edge, stroke_text, *view = fields[1:]
            sequence, stroke = _held_input_sequence(number), _held_input_sequence(stroke_text)
            if (sequence <= self.held_fire_sequence or not stroke or not valid_guid(guid)
                    or not area.startswith("/Game/Classes/Maps/") or len(area) > 256
                    or not pawn.startswith("Player_FP_C ") or len(pawn) > 512
                    or not (edge == "press" and stroke == sequence or edge in ("release", "cancel") and stroke < sequence)
                    or view and (edge != "press" or not valid_shot_view(view[0]))):
                continue
            self.held_fire_sequence = sequence
            events.append((sequence, area, pawn, guid, edge, stroke, *view))
        return events

    def native_host_camera_requests(self) -> list[tuple[int, str, str, str]]:
        rows = self._native_guest_input_records(
            self._local_host_camera_records, "native-host-camera-events", "host_camera_input_offset")
        events = []
        for line in rows:
            fields = line.decode("utf-8", errors="replace").rstrip("\r\n").split("\t")
            if (len(fields) == 5 and fields[0] == "native-host-camera-intent"
                    and fields[1].isascii() and fields[1].isdigit() and len(fields[1]) <= 16
                    and 0 < (sequence := int(fields[1])) < 2**53
                    and 0 < len(fields[2]) <= 256 and 0 < len(fields[3]) <= 512
                    and valid_guid(fields[4])):
                events.append((sequence, fields[2], fields[3], fields[4]))
        return events

    def native_shop_view_requests(self) -> list[tuple[int, int, str, str, str, str, str, str]]:
        records = self._native_guest_input_records(self._local_menu_inputs[b"shop-view"],
                                                  "native-shop-view-events", "shop_view_offset", file_limit=8192)
        events = []
        for line in records:
            fields = line.decode("utf-8", errors="replace").split("\t")
            if (len(fields) == 9 and fields[0] == "shop-view" and fields[3] in ("open", "close", "buy", "sell", "unload")
                    and all(value.isascii() and value.isdigit() and len(value) <= 16 and 0 < int(value) < 2**53
                            for value in fields[1:3])
                    and all(len(value) <= 512 for value in fields[4:])):
                events.append((int(fields[1]), int(fields[2]), *fields[3:]))
        return events

    def native_broker_requests(self) -> list[tuple[int, str, str, str]]:
        try:
            with (self.directory / "native-broker-input-events").open("rb") as stream:
                stream.seek(self.broker_input_offset)
                batch = stream.read(4096)
        except OSError:
            return []
        end = batch.rfind(b"\n") + 1
        self.broker_input_offset += end if end else len(batch) if len(batch) == 4096 else 0
        events = []
        for line in batch[:end].splitlines():
            fields = line.decode("utf-8", errors="replace").split("\t")
            if (len(fields) == 5 and fields[0] == "native-broker-input" and fields[1].isascii() and fields[1].isdigit()
                    and len(fields[1]) <= 16 and 0 < (sequence := int(fields[1])) < 2**53
                    and len(fields[2]) <= 256 and all(len(value) <= 512 for value in fields[3:])):
                events.append((sequence, *fields[2:]))
        return events

    def resident_sewer_events(self):
        events = []
        for raw in self._take_local_inputs(self._local_menu_inputs[native_resident_sewer.INPUT]):
            with contextlib.suppress(UnicodeError, ValueError):
                events.append(native_resident_sewer.parse_input(raw))
        return events

    def resident_barter_events(self):
        events = []
        for tag in (native_resident_barter_guest.EVENT_ROW, native_resident_barter_guest.CONFIRM_ROW):
            for raw in self._take_local_inputs(self._local_menu_inputs[tag.encode()]):
                with contextlib.suppress(UnicodeError, ValueError):
                    events.append(native_resident_barter_guest.parse_event(raw.decode("utf-8").split("\t")))
        return events

    def native_wire_board_requests(self) -> list[tuple[int, int, str, str, str, str, str]]:
        if self.local_bridge is None:
            try:
                with (self.directory / "native-wire-board-events").open("rb") as stream:
                    stream.seek(self.wire_board_offset)
                    batch = stream.read(8192)
            except OSError:
                return []
            end = batch.rfind(b"\n") + 1
            self.wire_board_offset += end if end else len(batch) if len(batch) == 8192 else 0
            records = batch[:end].splitlines()
        else:
            records = self._take_local_inputs(self._local_menu_inputs[b"wire-board"])
        events = []
        for line in records:
            fields = line.decode("utf-8", errors="replace").split("\t")
            if (len(fields) == 8 and fields[0] == "wire-board"
                    and fields[3] in ("view", "start", "turnin", "stock-view", "stock-start", "stock-turnin")
                    and all(value.isascii() and value.isdigit() and len(value) <= 16 and 0 < int(value) < 2**53
                            for value in fields[1:3])
                    and all(0 < len(value) <= 512 for value in fields[4:])):
                events.append((int(fields[1]), int(fields[2]), *fields[3:]))
        return events

    def native_dialogue_requests(self) -> list[tuple[int, str, str, str]]:
        if self.local_bridge is None:
            try:
                with (self.directory / "native-dialogue-events").open("rb") as stream:
                    stream.seek(self.dialogue_offset)
                    batch = stream.read(4096)
            except OSError:
                return []
            end = batch.rfind(b"\n") + 1
            self.dialogue_offset += end if end else len(batch) if len(batch) == 4096 else 0
            records = batch[:end].splitlines()
        else:
            records = self._take_local_inputs(self._local_menu_inputs[b"dialogue-input"])
        events = []
        for line in records:
            fields = line.decode("utf-8", errors="replace").split("\t")
            if len(fields) != 5 or fields[0] != "dialogue-input":
                continue
            _, serial, pawn, token, choice = fields
            allowed_ordinals = (native_dialogue.SEWER_ORDINALS if pawn.startswith("Player_FP_C " + native_dialogue.SEWER_LEVEL)
                                else native_dialogue.ORDINALS)
            if (serial.isascii() and serial.isdigit() and len(serial) <= 16 and 0 < (sequence := int(serial)) < 2**53
                    and pawn.startswith("Player_FP_C ") and len(pawn) <= 512
                    and ((token, choice) == ("-", "-") or choice in allowed_ordinals and native_dialogue.valid_token(token))):
                events.append((sequence, pawn, token, choice))
        return events

    def native_mosby_station_requests(self) -> list[tuple[int, int, str, str, str | None, str]]:
        try:
            with (self.directory / "native-mosby-station-events").open("rb") as stream:
                stream.seek(self.mosby_station_offset)
                batch = stream.read(4096)
        except OSError:
            return []
        end = batch.rfind(b"\n") + 1
        self.mosby_station_offset += end or (len(batch) if len(batch) == 4096 else 0)
        return [event for raw in batch[:end].splitlines()
                if (event := native_mosby_station_view.parse_intent(raw.decode("utf-8", errors="replace").split("\t")))]

    def native_deaths(self) -> list[tuple[str, str, str | None]]:
        if self.local_bridge is not None:
            records = self._take_local_inputs(self._local_death_records)
        else:
            try:
                with (self.directory / "death.tsv").open("rb") as stream:
                    stream.seek(self.death_offset)
                    batch = stream.read(4096)
            except OSError:
                return []
            end = batch.rfind(b"\n") + 1
            self.death_offset += end if end else len(batch) if len(batch) == 4096 else 0
            records = batch[:end].splitlines()
        events = []
        for line in records:
            fields = line.rstrip(b"\r\n").split(b"\t")
            if (len(fields) in (3, 4) and fields[0] == b"downed"
                    and (fields[1] in (b"local", b"guest") or (len(fields) == 4 and fields[1] in (b"guest2", b"guest3", b"guest4")))
                    and fields[2].isdigit() and len(fields[2]) <= 12):
                pawn = fields[3].decode("utf-8", errors="replace") if len(fields) == 4 else None
                identifier = uuid.uuid5(self.input_namespace, "death" + fields[2].decode("ascii")).hex
                events.append((fields[1].decode("ascii"), identifier, pawn))
        return events

    def native_zone_requests(self) -> list[tuple[int, str, str, str | None]]:
        if self.local_bridge is not None:
            records = self._take_local_inputs(self._local_zone_records)
        else:
            try:
                with (self.directory / "native-zone-events").open("rb") as stream:
                    stream.seek(self.zone_offset)
                    batch = stream.read(4096)
            except OSError:
                return []
            end = batch.rfind(b"\n") + 1
            self.zone_offset += end if end else len(batch) if len(batch) == 4096 else 0
            records = batch[:end].splitlines()
        requests = []
        for line in records:
            fields = line.split(b"\t")
            if len(fields) not in (4, 5) or fields[0] != b"request" or not fields[1].isdigit() or len(fields[1]) > 12:
                continue
            requests.append((int(fields[1]), fields[2].decode("utf-8", errors="replace"),
                             fields[3].decode("utf-8", errors="replace"),
                             fields[4].decode("utf-8", errors="replace") if len(fields) == 5 else None))
        return requests

    def resident_rest_requests(self):
        requests = []
        for raw in self._take_local_inputs(self._local_menu_inputs[native_rest.SELECTION.encode()]):
            fields = raw.decode("utf-8", errors="replace").split("\t")
            if len(fields) != 7 or fields[-1] not in ("0", "1"):
                continue
            _, serial, area, pawn, actor, hours, insomnia = fields
            sequence = _held_input_sequence(serial)
            if (not sequence or not valid_campaign_package(area) or not pawn.startswith("Player_FP_C ")
                    or not actor.startswith("SavePoint_BP_C ") or not re.fullmatch(r"(?:[0-9]|10)", hours)
                    or int(hours) == 0 and insomnia == "1"):
                continue
            operation = uuid.uuid5(self.input_namespace, "rest" + serial).hex
            requests.append((operation, area, pawn, actor, int(hours), insomnia == "1", sequence))
        return requests

    def native_rest_requests(self) -> list[tuple[str, str, str, str, int, bool]]:
        try:
            with (self.directory / "native-rest-events").open("rb") as stream:
                stream.seek(self.rest_offset)
                batch = stream.read(4096)
        except OSError:
            return []
        end = batch.rfind(b"\n") + 1
        self.rest_offset += end if end else len(batch) if len(batch) == 4096 else 0
        requests = []
        for line in batch[:end].splitlines():
            fields = line.split(b"\t")
            if (len(fields) not in (6, 7) or fields[0] != b"rest" or not fields[1].isdigit() or len(fields[1]) > 12
                    or not fields[5].isdigit() or len(fields[5]) > 2 or not 0 <= int(fields[5]) <= 10
                    or len(fields) == 7 and fields[6] not in (b"insomnia", b"screen")
                    or not all(0 < len(field) <= 512 for field in fields[2:5])):
                continue
            insomnia = len(fields) == 7 and fields[6] == b"insomnia"
            if insomnia and int(fields[5]) == 0:
                continue
            operation_id = uuid.uuid5(self.input_namespace, "rest" + fields[1].decode("ascii")).hex
            source, pawn, bed = (field.decode("utf-8", errors="replace") for field in fields[2:5])
            requests.append((operation_id, source, pawn, bed, int(fields[5]), insomnia))
        return requests

    def native_cube_requests(self, cube: str) -> list[GoldRequest]:
        if self.local_bridge is not None and cube in ("stardust", "fruiting-stardust"):
            pending = self._local_stardust_records if cube == "stardust" else self._local_fruiting_stardust_records
            lines = self._take_local_inputs(pending)
        else:
            offset = self.transport_offsets[cube]
            filename = "native-transport-events" if cube == "gold" else f"native-{cube}-events"
            try:
                with (self.directory / filename).open("rb") as stream:
                    stream.seek(offset)
                    batch = stream.read(4096)
            except OSError:
                return []
            end = batch.rfind(b"\n") + 1
            self.transport_offsets[cube] = offset + (end or (len(batch) if len(batch) == 4096 else 0))
            lines = batch[:end].splitlines()
        requests = []
        for line in lines:
            fields = line.rstrip(b"\n").decode("utf-8", errors="replace").split("\t")
            if len(fields) != 9 or fields[0] != f"{cube}-request" or not fields[1].isascii() \
                    or not fields[1].isdigit() or len(fields[1]) > 12:
                continue
            source, pawn, guid, entry = fields[2:6]
            try:
                location = tuple(_finite(value) for value in fields[6:])
            except ValueError:
                continue
            if (valid_guid(guid) and entry in INVENTORY_ENTRIES and 0 < len(pawn) <= 512
                    and all(value is not None and abs(value) <= 1e8 for value in location)):
                requests.append(GoldRequest(int(fields[1]), source, pawn, guid, entry, location))
        return requests

    def native_matrix_requests(self) -> list[MatrixRequest]:
        try:
            with (self.directory / "native-matrix-events").open("rb") as stream:
                stream.seek(self.matrix_offset)
                batch = stream.read(8192)
        except OSError:
            return []
        end = batch.rfind(b"\n") + 1
        self.matrix_offset += end or (len(batch) if len(batch) == 8192 else 0)
        return [request for line in batch[:end].splitlines()
                if (request := parse_matrix_request(line.decode("utf-8", errors="replace").split("\t")))]

    def authored_zone_requests(self) -> list[tuple[int, AuthoredRoute, int | None]]:
        if self.local_bridge is not None:
            records = self._take_local_inputs(self._local_authored_zone_records)
        else:
            try:
                with (self.directory / "native-authored-exit-events").open("rb") as stream:
                    stream.seek(self.authored_zone_offset)
                    batch = stream.read(8192)
            except OSError:
                return []
            end = batch.rfind(b"\n") + 1
            self.authored_zone_offset += end or (len(batch) if len(batch) == 8192 else 0)
            records = batch[:end].splitlines()
        requests = []
        for raw in records:
            fields = raw.decode("utf-8", errors="replace").split("\t")
            if len(fields) not in (8, 9) or fields[0] != "authored-request" or not fields[1].isascii() \
                    or not fields[1].isdigit() or len(fields[1]) > 12:
                continue
            source, destination, entrance, actor, kind, step = fields[2:8]
            crossing = None
            if len(fields) == 9:
                token = fields[8]
                if (kind not in ("overlap", "door", "discovered-overlap", "discovered-door")
                        or not token.isascii() or not token.isdigit() or len(token) > 16
                        or not 0 < int(token) < 2**53):
                    continue
                crossing = int(token)
            match = next((route for route in AUTHORED_ROUTES if route.source == source and route.actor == actor), None)
            if kind in ("discovered-overlap", "discovered-door"):
                if ((kind == "discovered-overlap" and match) or crossing is None or source == destination
                        or not all(valid_campaign_package(area) for area in (source, destination))
                        or not re.fullmatch(r"[A-Za-z0-9_-]{1,64}", entrance) or entrance == "None"
                        or not re.fullmatch(r"[A-Za-z0-9_-]{1,96}", actor)
                        or not re.fullmatch(r"(?:0|[1-9][0-9]{0,9})", step) or int(step) > 2**31 - 1):
                    continue
                route = AuthoredRoute(source, destination, entrance, kind.removeprefix("discovered-"), actor, "-",
                                      int(step), discovered=True)
                requests.append((int(fields[1]), route, crossing))
            elif match and (match.destination, match.entrance, match.kind,
                          "-" if match.travel_time_step is None else str(match.travel_time_step)) == (
                          destination, entrance, kind, step):
                requests.append((int(fields[1]), match, crossing))
        return requests

    def snapshot(self) -> dict | None:
        """Return the current read-only bridge frame, parsing each publication once."""
        reader = self.local_bridge if self.local_bridge is not None else self.resident_status
        text = reader.read_status() if reader is not None else None
        # Once the resident reader opts in, a missing frame cannot revive an older file snapshot.
        read_file = text is None and self.resident_status is None
        self.status_source = "file" if read_file else "memory"
        try:
            if read_file:
                with (self.directory / "status.tsv").open(encoding="utf-8") as stream:
                    published = os.fstat(stream.fileno())
                    text = stream.read()
                self._status_revision = published.st_mtime_ns, published.st_size
        except (OSError, UnicodeError):
            text = None
        frame = self._parse_status(text) if text is not None else None
        if self.local_bridge is not None and self._local_status is not None:
            if frame is None or frame.get("sequence", -1) < self._local_status["sequence"]:
                frame = self._local_status
            else:
                self._local_status = None
        if self._local_wallet is not None and frame is not None:
            sequence, area, pawn, balance = self._local_wallet
            if (frame.get("sequence", -1) <= sequence
                    and (frame.get("state"), frame.get("map"), frame.get("pawns", {}).get("local", {}).get("name"))
                    == ("hosting", area, pawn)):
                frame = {**frame, "native_wallet": balance}
            else:
                self._local_wallet = None
        if self._local_guest_weapon is not None and frame is not None:
            sequence, area, pawn, weapon = self._local_guest_weapon
            bound = frame.get("native_guest_save", {})
            if (self.local_bridge is not None and frame.get("sequence", -1) <= sequence
                    and (frame.get("state"), frame.get("map"), bound.get("state"), bound.get("pawn"))
                    == ("hosting", area, "bound", pawn)):
                frame = self._with_guest_weapon(frame, pawn, weapon)
            else:
                self._local_guest_weapon = None
        if self._local_avatar_receipt is not None and frame is not None:
            sequence, phase, area, pawn, key, receipt = self._local_avatar_receipt
            if (self.local_bridge is not None and frame.get("sequence", 0) <= sequence
                    and (frame.get("state"), frame.get("map"), frame.get("pawns", {}).get("local", {}).get("name"))
                    == (phase, area, pawn)):
                frame = {**frame, key: receipt}
            else:
                self._local_avatar_receipt = None
        if self._local_guest_health is not None and frame is not None:
            projected = (self._with_local_guest_health(frame, self._local_guest_health)
                         if self.local_bridge is not None else None)
            if projected is None:
                self._local_guest_health = None
            else:
                frame = projected
        if self._local_world_view is not None and frame is not None:
            at_sequence, pawn, proof = self._local_world_view
            if (self.local_bridge is not None and frame.get("sequence", 0) <= at_sequence
                    and (frame.get("state"), frame.get("map"), frame.get("pawns", {}).get("local", {}).get("name"))
                    == ("connected", proof["map"], pawn)):
                return {**frame, "native_world_view": proof}
            self._local_world_view = None
        return frame

    def remember_local_wallet(self, game: dict, receipt: dict) -> dict:
        balance, sequence = receipt["native_wallet"], receipt.get("sequence")
        pawn = game.get("pawns", {}).get("local", {}).get("name")
        if type(sequence) is int and pawn:
            self._local_wallet = sequence, receipt["map"], pawn, balance
        return {**game, "native_wallet": balance}

    @staticmethod
    def _with_guest_weapon(game, pawn, weapon):
        key = native_guest_weapon.EQUIPPED
        return {**game, key: {**game.get(key, {}), pawn: weapon}}

    def remember_local_guest_weapon(self, game, receipt, pawn):
        weapon = receipt[native_guest_weapon.EQUIPPED][pawn]
        self._local_guest_weapon = receipt["sequence"], receipt["map"], pawn, weapon
        return self._with_guest_weapon(game, pawn, weapon)

    def _parse_status(self, text: str, *, cache: bool = True, reflected_take_ammo: bool = False) -> dict | None:
        fields = [""]
        try:
            if cache and text == getattr(self, "_status_text", None):
                return self._status_snapshot
            if cache:
                self._status_text, self._status_snapshot = text, None
                self.status_error = None
            data = {"pawns": {}, "player_effects": {}, "loot_actors": []}
            quest_rows, board_rows, placement_rows = [], [], []
            dialogue_frame, dialogue_progress, dialogue_lines, dialogue_choices = None, None, [], []
            npc_barter_frame, npc_barter_reputation = None, None
            npc_barter_items, npc_barter_transfers, npc_barter_preferences = [], [], []
            sewer_frame, sewer_rows = None, []
            mosby_frame, mosby_reputation = None, []
            drill_frame, drill_reputation = None, []
            matrix_rows, marker_rows = [], []
            marker_frame = None
            malformed_markers = False
            for line in text.splitlines():
                fields = line.split("\t")
                if fields[0] == "schema" and fields[1:] == ["1"]:
                    data["schema"] = 1
                elif fields[0] == "seq" and len(fields) == 2:
                    data["sequence"] = int(fields[1])
                elif fields[0] == "ack" and len(fields) >= 3:
                    data["ack"] = {"id": fields[1], "result": fields[2],
                                   "message": fields[3] if len(fields) > 3 else ""}
                elif fields[0] == "diagnostic" and len(fields) == 2:
                    data["diagnostic"] = fields[1]
                elif fields[0] == "session" and len(fields) == 6:
                    data.update({"mode": fields[1], "state": fields[2], "map": fields[3],
                                 "remote_clients": int(fields[4]), "server_connection": fields[5] == "1"})
                elif fields == ["native-resident-consumable-waiting", "1"] and data.get("state") == "connected":
                    data["native_resident_consumable_waiting"] = True
                elif fields[0] == "native-inventory-grant-ready" and len(fields) == 2 and data.get("state") == "connected":
                    data[native_inventory_grant.READY] = native_inventory_grant.parse_ready(fields)
                elif fields == ["native-guest-ui-memory", "1"] and data.get("state") in ("hosting", "connected"):
                    data[GUEST_UI_MEMORY] = True
                elif fields[0] == "native-save-scope":
                    if len(fields) != 2 or "save_scope" in data or not re.fullmatch(r"-|[a-f0-9]{32}", fields[1]):
                        raise ValueError("Invalid co-op save scope status")
                    data["save_scope"] = None if fields[1] == "-" else fields[1]
                elif fields[0] in _NATIVE_RESIDENT_STATUS_MARKERS:
                    if fields[1:] != ["1"] or any(marker in data for marker in _NATIVE_RESIDENT_STATUS_MARKERS.values()):
                        raise ValueError("Invalid native resident status marker")
                    data[_NATIVE_RESIDENT_STATUS_MARKERS[fields[0]]] = True
                elif fields[0] == "native-guest-binding-pending":
                    if (len(fields) != 2 or not 0 < len(fields[1]) <= 512
                            or data.get(NATIVE_RESIDENT_GUEST_STATUS) is not True or data.get("state") != "connected"
                            or data.get("mode") != "client" or not data.get("server_connection")
                            or "native_guest_binding_pending" in data):
                        raise ValueError("Invalid pending native guest binding")
                    data["native_guest_binding_pending"] = fields[1]
                elif fields[0] == "native-guest-world-start":
                    key = native_guest_clock.WORLD_START
                    if (len(fields) not in (6, 7) or key in data or data.get("mode") != "client"
                            or data.get("state") not in ("joining", "connected")
                            or not all(re.fullmatch(r"[0-9a-f]{32}", value) and value != "0" * 32 for value in fields[1:3])
                            or not valid_campaign_package(fields[3])
                            or not re.fullmatch(r"-?[0-9]{1,10}", fields[4]) or not re.fullmatch(r"[0-9]{1,15}", fields[5])):
                        raise ValueError("Invalid guest world start status")
                    seed, milliseconds = int(fields[4]), int(fields[5])
                    if (not -2147483648 <= seed <= 2147483647
                            or not 0 < milliseconds <= native_guest_clock.MAX_MILLISECONDS
                            or data["state"] == "connected" and data["map"] != fields[3]):
                        raise ValueError("Unqualified guest world start status")
                    data[key] = dict(zip(("session", "epoch", "map"), fields[1:4]),
                                     seed=seed, milliseconds=milliseconds)
                    if len(fields) == 7:
                        data[key][native_guest_clock.STATIC_WORLD_SEED] = native_guest_clock.parse_static_seed(fields[6])
                elif fields[0] == "native-static-world-seed":
                    key = native_guest_clock.STATIC_WORLD_SEED
                    if (len(fields) != 3 or key in data or data.get("state") != "hosting"
                            or fields[1] != data.get("map") or not valid_campaign_package(fields[1])):
                        raise ValueError("Invalid static world seed scope")
                    data[key] = {"map": fields[1], "value": native_guest_clock.parse_static_seed(fields[2])}
                elif fields[0] == native_title_entry.TAG:
                    if native_title_entry.KEY in data:
                        raise ValueError("Repeated stock title report")
                    data[native_title_entry.KEY] = native_title_entry.parse(fields, data.get("state"), data.get("map"))
                elif fields[0] == native_title_entry.PANEL_TAG:
                    if native_title_entry.PANEL_KEY in data:
                        raise ValueError("Repeated co-op title panel report")
                    data[native_title_entry.PANEL_KEY] = native_title_entry.parse_panel(fields, data.get("state"), data.get("map"))
                elif fields[0] == native_title_entry.MENU_TAG:
                    if native_title_entry.MENU_KEY in data or data.get("map") != native_title_entry.MAP:
                        raise ValueError("Unexpected native title menu scope")
                    data[native_title_entry.MENU_KEY] = native_title_entry.parse_menu(fields)
                elif fields[0] == native_title_entry.STARTUP_TAG:
                    if native_title_entry.STARTUP_KEY in data:
                        raise ValueError("Repeated embedded engine startup frame")
                    data[native_title_entry.STARTUP_KEY] = native_title_entry.parse_startup(fields, data)
                elif fields[0] == "native-coop-pause" and len(fields) == 5:
                    role, generation, state, serial = fields[1:]
                    phase = {"host": "hosting", "guest": "connected"}.get(role)
                    if (phase and data.get("state") == phase and re.fullmatch(r"[a-f0-9]{32}", generation)
                            and ((state == "armed" and serial == "0")
                                 or (state == "requested" and re.fullmatch(r"[1-9][0-9]{0,14}", serial)))):
                        data["stock_pause_exit"] = {"role": role, "state": state, "press": int(serial)}
                elif fields[0] == native_resident_party.VISIT_ROW:
                    if (len(fields) != 2 or data.get("state") != "hosting" or fields[0] in data
                            or not native_resident_party.serial(fields[1])):
                        raise ValueError("Invalid native party visit")
                    data[fields[0]] = fields[1]
                elif fields == [native_resident_party.GUEST_ROW, "1"] and data.get("state") == "connected":
                    data[fields[0]] = True
                elif fields[0] == native_resident_party.CASUALTY_ROW and data.get("state") == "hosting":
                    if (casualty := native_resident_party.parse_casualty(fields, data.get("map"))) is not None:
                        name, player = casualty
                        data.setdefault(native_resident_party.CASUALTIES, {})[name] = player
                elif fields[0] == party_hud.HOST_NAME and data.get("state") == "hosting":
                    if len(fields) == 2 and party_hud.valid_name(fields[1]):
                        data[party_hud.HOST_NAME] = fields[1]
                elif fields[0] == "native-party-hud-proof" and data.get("state") in {"connected", "hosting"}:
                    if len(fields) == 5 and all(field in "012345" and len(field) == 1 for field in fields[1:]):
                        data[fields[0]] = list(map(int, fields[1:]))
                elif fields == [native_resident_wipe.CAPABILITY, "1"] and data.get("state") in ("hosting", "connected"):
                    data[fields[0]] = True
                elif fields == ["native-zone-party-guard", "1"]:
                    data["native_zone_party_guard"] = True
                elif fields[0] == native_exit_walls.KEY and len(fields) == 2 and data.get("state") == "hosting":
                    if native_exit_walls.valid_shapes(fields[1]):
                        data[native_exit_walls.KEY] = fields[1]
                elif fields == ["native-paired-save-capture", "1"] and data.get("state") == "hosting":
                    data["native_paired_save_capture"] = True
                elif fields == ["native-guest-save-retention", "1"] and data.get("state") == "hosting":
                    data["native_guest_save_retention"] = True
                elif fields[0] in ("native-guest-melee-equip", "native-guest-melee-canary", "native-guest-melee-swing",
                                    "native-guest-melee-aim-fixture", "native-guest-melee-contact-fixture"):
                    parsed = native_guest_melee.parse(fields)
                    if parsed:
                        key, row = parsed
                        if (fields[0] != "native-guest-melee-contact-fixture"
                                or (data.get("state"), data.get("map")) == ("hosting", row["map"])):
                            data[key] = row
                elif fields[0] == native_guest_melee.CONTACT_REPORT:
                    if row := native_guest_melee.parse_contact_result(fields):
                        data[native_guest_melee.CONTACT_RESULT] = row
                elif fields[0] == native_guest_melee.INPUT_STATE:
                    row = native_guest_melee.parse_input_state(fields)
                    if row and (data.get("state"), data.get("map")) == ("hosting", row["map"]):
                        data.setdefault(native_guest_melee.INPUTS_KEY, {})[str(row["serial"])] = row
                        latest = data.get(native_guest_melee.INPUT_KEY)
                        if latest is None or row["serial"] > latest["serial"]:
                            data[native_guest_melee.INPUT_KEY] = row
                elif fields[0] == native_guest_melee.INPUT_FIXTURE and len(fields) == 7:
                    _, area, pawn, guid, sequence, stroke, edge = fields
                    record = "\t".join((native_guest_melee.INPUT_RECORD, sequence, area, pawn, guid, "melee", edge, stroke, "0"))
                    if (row := native_guest_melee.input_record(record.encode())) and (
                            data.get("state"), data.get("map")) == ("connected", area):
                        data[native_guest_melee.INPUT_FIXTURE_KEY] = dict(
                            sequence=row[0], map=area, pawn=pawn, guid=guid, edge=edge, stroke=row[6])
                elif fields[0] == "native-guest-smg-hold" and len(fields) == 10:
                    with contextlib.suppress(ValueError):
                        row = native_smg_hold.parse(fields)
                        data[native_smg_hold.KEY] = row
                        data.setdefault(native_smg_hold.ALL, {})[row["pawn"]] = row
                elif fields[0] == "player" and len(fields) >= 6:
                    data["player_effects"][fields[1]] = {
                        "state": fields[2], "crouched": fields[3] == "1",
                        "speed": _finite(fields[4]), "jump_velocity": _finite(fields[5]),
                    }
                elif fields[0] == "player-visual" and len(fields) == 4:
                    data.setdefault("player_visuals", {})[fields[1]] = {
                        "input_gate": fields[2] == "1", "marker": fields[3] == "1",
                    }
                elif fields[0] == "player-marker-frame":
                    if len(fields) == 4 and marker_frame is None:
                        marker_frame = fields
                    else:
                        malformed_markers = True
                elif fields[0] == "player-marker":
                    if len(fields) == 7 and len(marker_rows) < native_downed_markers.MAX_MARKERS:
                        marker_rows.append(fields)
                    else:
                        malformed_markers = True
                elif (fields[0] == "player-local-input" and len(fields) == 15
                      and fields[2] in ("standing", "downed") and fields[3] in ("verified", "waiting")
                      and fields[14] in ("not_applicable", "clear", "open", "closed", "waiting")
                      and all(value in ("0", "1", "-") for value in fields[4:14])):
                    flags = ("stock_context", "reduced_context", "look", "move", "jump", "inventory",
                             "primary", "secondary", "reload", "interact")
                    data["player_local_input"] = {"pawn": fields[1], "state": fields[2], "verification": fields[3],
                                                  "host_inventory": fields[14],
                                                  **{key: {"0": False, "1": True, "-": None}[value]
                                                     for key, value in zip(flags, fields[4:14], strict=True)}}
                elif fields[0] == "native-inventory-canary" and len(fields) == 4:
                    data["native_inventory_canary"] = {
                        "state": fields[1], "binding_restored": fields[2] == "1", "detail": fields[3],
                    }
                elif fields[0] == "native-guest-save" and len(fields) in (2, 3):
                    data["native_guest_save"] = {
                        "state": fields[1], "pawn": fields[2] if len(fields) == 3 else None,
                    }
                elif fields[0] == "native-guest-save-member" and len(fields) == 3:
                    data.setdefault("native_guest_save_members", {})[fields[2]] = {"state": fields[1], "pawn": fields[2]}
                elif fields[0] == "native-guest-earned-quest-xp" and len(fields) == 3 and data.get("state") == "hosting":
                    character = str(uuid.UUID(fields[1]))
                    earned = int(fields[2])
                    if 0 < earned <= native_rewards.MAX_XP:
                        data.setdefault(native_rewards.HOST_EARNED, {})[character] = earned
                elif fields == ["native-guest-xp-capability", "1"]:
                    data["native_guest_xp_ready"] = True
                elif fields[0] == "native-guest-xp" and len(fields) == 5:
                    data["native_guest_xp"] = {"map": fields[1], "pawn": fields[2], "before": int(fields[3]), "after": int(fields[4])}
                elif fields[0] == "native-zone" and len(fields) == 7:
                    data["native_zone"] = {
                        "state": fields[1], "decision": fields[2], "requests": int(fields[3]),
                        "guest_denied": int(fields[4]), "too_far": int(fields[5]), "failure": fields[6],
                    }
                elif fields[0] == "native-zone-wall" and len(fields) == 7:
                    data["native_zone_wall"] = {
                        "state": fields[1], "host_open": fields[2] == "1", "slot": fields[3],
                        "outcome": fields[4], "remaining_uu": _finite(fields[5]), "failure": fields[6],
                    }
                elif fields[0] == "native-zone-regroup" and len(fields) == 8:
                    area, exit_actor, display, pawn, role, name, meters = fields[1:]
                    distance = _finite(meters)
                    if distance is None or distance <= 15 or display not in ("visible", "hidden", "headless"):
                        continue
                    regroup = data.setdefault("native_zone_regroup", {
                        "map": area, "exit_actor": exit_actor, "display": display, "blockers": [],
                    })
                    if (area, exit_actor, display) == (regroup["map"], regroup["exit_actor"], regroup["display"]):
                        regroup["blockers"].append({"pawn": pawn, "role": role, "name": name, "distance_m": distance})
                elif fields[0] == "native-door" and len(fields) in (4, 5):
                    data["native_door"] = {
                        "decision": fields[1], "guest_denied": int(fields[2]), "requests": int(fields[3]),
                    }
                    if len(fields) == 5 and fields[4]:
                        data["native_door"]["detail"] = fields[4]
                elif fields[0] == "native-transport" and len(fields) == 7:
                    data["native_transport"] = {
                        "state": fields[1], "denied": int(fields[2]), "role": fields[3],
                        "item": fields[4], "entry": fields[5], "reason": fields[6],
                    }
                elif fields[0] in ("native-gold", "native-blue", "native-red", "native-green", "native-purple") and len(fields) == 6:
                    data[fields[0].replace("-", "_")] = {
                        "operation": fields[1], "state": fields[2], "map": fields[3],
                        "pawn": fields[4], "guid": fields[5],
                    }
                elif fields[0] == "native-blue-route" and len(fields) == 5:
                    data["native_blue_route"] = {
                        "source": fields[1], "destination": fields[2], "bed": fields[3], "pawn": fields[4],
                    }
                elif fields[0] == "native-green-options" and len(fields) == 5:
                    data["native_green_options"] = {
                        "source": fields[1], "pawn": fields[2], "destinations": fields[3].split("|"),
                        "reputation": {int(group): int(rank) for group, rank in
                                       (entry.split(":") for entry in fields[4].split("|"))},
                    }
                elif fields[0] in ("native-green-arrival", "native-purple-arrival", "native-authored-arrival") and len(fields) == 7:
                    data[fields[0].replace("-", "_")] = {
                        "destination": fields[1], "actor": fields[2], "placement": fields[3],
                        "location": [_finite(value) for value in fields[4:7]],
                    }
                elif fields[0] == native_resident_wipe.STOCK_ARRIVAL:
                    if (len(fields) != 16 or fields[0] in data or data.get("state") != "hosting"
                            or fields[2] != data.get("map") or not native_resident_party.token(fields[1])
                            or not native_resident_wipe.valid_anchor(anchor := ["rest", *fields[3:]])):
                        raise ValueError("Invalid native wipe arrival")
                    data[fields[0]] = {"id": fields[1], "map": fields[2], "anchor": anchor}
                elif fields[0] == MATRIX_ARRIVAL:
                    if (len(fields) != 2 or fields[0] in data or data.get("state") != "hosting"
                            or not re.fullmatch(r"[0-9A-F]{32}", fields[1]) or fields[1] == "0" * 32):
                        raise ValueError("Invalid native Matrix arrival")
                    data[fields[0]] = fields[1]
                elif fields[0] == "native-blue-arrival" and len(fields) == 10:
                    data["native_blue_arrival"] = {
                        "destination": fields[1], "bed": fields[2], "actor": fields[3], "placement": fields[4],
                        "location": [_finite(value) for value in fields[5:8]], "points": int(fields[8]),
                        "min_safe_rep": int(fields[9]),
                    }
                elif fields[0] in ("native-stardust", "native-fruiting-stardust") and len(fields) == 8:
                    data[fields[0].replace("-", "_")] = {
                        "operation": fields[1], "state": fields[2], "map": fields[3], "pawn": fields[4],
                        "guid": fields[5], "quantity": int(fields[6]), "payload": fields[7],
                    }
                elif fields[0] == "native-dream-route" and len(fields) == 12:
                    data["native_dream_route"] = {
                        "source": fields[1], "destination": fields[2], "pawn": fields[3], "arrival": fields[4],
                        "visit_seconds": int(fields[5]), "startup_seconds": int(fields[6]), "fade_seconds": int(fields[7]),
                        "return_map": fields[8], "return_bed": fields[9], "kind": fields[10], "tarot": fields[11],
                    }
                elif fields[0] == "native-dream-effects" and len(fields) in (8, 9):
                    data["native_dream_effects"] = {
                        "source": fields[1], "pawn": fields[2], "kind": fields[3], "destination": fields[4],
                        "tarot": fields[5], "before": int(fields[6]), "after": int(fields[7]),
                    }
                    if len(fields) == 9 and fields[8]:
                        data["native_dream_effects"]["stock_event"] = fields[8]
                elif fields[0] in ("native-guest-armor", "native-guest-armor-projection") and len(fields) in (14, 17):
                    report = parse_guest_armor(fields)
                    if fields[0] == "native-guest-armor":
                        data["native_guest_armor"] = report
                    else:
                        data.setdefault("native_guest_armor_projection", {})[report["pawn"]] = report
                elif fields[0] == DISGUISE_PROBE:
                    proof = parse_recognition(fields)
                    if data.get("state") != "hosting" or data.get("map") != proof["map"] or "native_guest_disguise" in data:
                        raise ValueError("Invalid stock disguise report scope")
                    data["native_guest_disguise"] = proof
                elif fields[0] in ("native-guest-helmet", "native-guest-helmet-projection"):
                    report = parse_guest_armor(fields)
                    if data.get("state") != "hosting" or data.get("map") != report["map"]:
                        raise ValueError("Invalid stock helmet report scope")
                    if fields[0] == "native-guest-helmet":
                        if "native_guest_helmet" in data or report["action"] != "equip":
                            raise ValueError("Invalid stock helmet equip receipt")
                        data["native_guest_helmet"] = report
                    else:
                        projected = data.setdefault("native_guest_helmet_projection", {})
                        if report["pawn"] in projected or report["action"] != "project":
                            raise ValueError("Invalid stock helmet projection receipt")
                        projected[report["pawn"]] = report
                elif fields[0] == "native-guest-weapon" and len(fields) in (12, 14, 15, 16):
                    data["native_guest_weapon"] = {
                        "map": fields[1], "action": fields[2], "pawn": fields[3], "guid": fields[4],
                        "ok": fields[5] == "1", "status": fields[6],
                        **{key: (None if value == "-" else int(value))
                           for key, value in zip(("before", "after", "actor_ammo", "stored_ammo", "projectiles",
                                                  "reserve_before", "reserve_after"), fields[7:])},
                    }
                    if len(fields) >= 15 and fields[14] != "-":
                        data["native_guest_weapon"]["ammo_class"] = fields[14]
                    if len(fields) == 16 and fields[2] == "reload":
                        data["native_guest_weapon"]["transfer"] = fields[15]
                elif fields[0] == "native-rest" and len(fields) == 19:
                    data["native_rest"] = native_rest.parse_row(fields)
                elif fields[0] == "native-bandit":
                    data["native_bandit"] = parse_bandit(fields)
                elif fields[0] == "native-bandit-aim" and len(fields) in (8, 10):
                    data["native_bandit_aim"] = {"map": fields[1], "bandit": fields[2], "pawn": fields[3],
                                                 "range": _finite(fields[4]), "yaw": _finite(fields[5]), "pitch": _finite(fields[6]),
                                                 "component": fields[7]}
                    if len(fields) == 10:
                        data["native_bandit_aim"]["withdrawal"] = {
                            "distance": _finite(fields[8]), "return_error": _finite(fields[9]),
                        }
                elif fields[0] == "native-broker-input" and len(fields) == 6:
                    data["native_broker_input"] = {"map": fields[1], "pawn": fields[2], "station": fields[3],
                                                   "state": fields[4], "sequence": int(fields[5])}
                elif fields[0] in ("native-wire-board", "native-wire-board-stock") and len(fields) == 8:
                    data[fields[0].replace("-", "_")] = dict(zip(("map", "pawn", "board", "quest", "state"), fields[1:6]),
                                                             sequence=int(fields[6]), open=int(fields[7]))
                elif fields[0] == "native-turret-photo" and len(fields) == 16:
                    photo = dict(zip(("action", "map", "pawn", "quest", "target", "camera"), fields[1:7]))
                    photo["visibility"] = _finite(fields[7])
                    photo["step_before"], photo["step_after"] = (None if part == "-" else int(part) for part in fields[8:10])
                    balances = ("cash_before", "cash_after", "xp_before", "xp_after", "rep_before", "rep_after")
                    photo.update(zip(balances, map(int, fields[10:])))
                    data["native_turret_photo"] = photo
                elif fields[0] == "native-stock-photo-ready" and len(fields) == 2:
                    data["native_stock_photo_ready"] = fields[1]
                elif fields[0] == "native-stock-photo" and len(fields) == 9:
                    data["native_stock_photo"] = dict(zip(("map", "pawn", "quest", "target", "camera"), fields[1:6]),
                                                      step_before=int(fields[6]), step_after=int(fields[7]),
                                                      visibility=_finite(fields[8]))
                elif fields[0] == "native-npc-barter-frame":
                    if npc_barter_frame is not None:
                        raise ValueError("Duplicate NPC barter frame")
                    npc_barter_frame = fields
                elif fields[0] == "native-npc-barter-item":
                    npc_barter_items.append(fields)
                elif fields[0] == "native-npc-barter-preference":
                    npc_barter_preferences.append(fields)
                elif fields[0] == "native-npc-barter-transfer":
                    npc_barter_transfers.append(fields)
                elif fields[0] == "native-npc-barter-reputation":
                    if npc_barter_reputation is not None:
                        raise ValueError("Duplicate NPC barter reputation")
                    npc_barter_reputation = fields
                elif fields[0] == native_resident_barter_guest.SESSION_ROW:
                    with contextlib.suppress(ValueError):
                        row = native_resident_barter_guest.parse_session(fields)
                        if (data.get("state"), data.get("map")) == ("connected", row.screen.area):
                            data[native_resident_barter_guest.SESSION] = row
                elif fields[0] == native_resident_barter_guest.CONFIRM_ROW:
                    with contextlib.suppress(ValueError):
                        confirmation = native_resident_barter_guest.parse_event(fields)
                        if (view := data.get(native_resident_barter_guest.SESSION)) and (
                                view.state == "confirming" and confirmation.screen == view.screen):
                            data[fields[0]] = confirmation
                elif fields[0] == "native-npc-barter-view":
                    if native_npc_barter.VIEW in data or len(fields) != 9 or data.get("map") != fields[1]:
                        raise ValueError("Invalid NPC barter view")
                    data[native_npc_barter.VIEW] = native_npc_barter.parse_view(fields)
                elif fields[0] == "native-dialogue-view" and len(fields) in (6, 7):
                    pawn, state, serial, row, token = fields[1:6]
                    sequence = int(serial)
                    profile = native_dialogue.PROFILES.get(data.get("map"))
                    has_row = profile and native_dialogue.view_row(profile, row) and native_dialogue.valid_token(token)
                    if (not pawn.startswith("Player_FP_C ") or len(pawn) > 512 or not 0 <= sequence < 2**53
                            or state not in ("waiting", "armed", "pending", "open", "closed")
                            or not (has_row or (row, token) == ("-", "-")) or (state == "open" and not has_row)
                            or (has_row and state not in ("pending", "open"))):
                        raise ValueError("Invalid local stock dialogue view")
                    view = dict(pawn=pawn, state=state, sequence=sequence, row=row, token=token)
                    if len(fields) == 7:
                        stock_surface = (data.get("map"), row) in (
                            (native_dialogue.CISTERN, native_dialogue.SEWER_OFFERS),
                            (native_dialogue.OBSERVATORY, native_dialogue.ROOT),
                            (native_dialogue.OBSERVATORY, native_dialogue.STORY),
                        )
                        if fields[6] != "stock" or not stock_surface:
                            raise ValueError("Invalid local stock dialogue surface")
                        view["surface"] = "stock"
                    data["native_dialogue_view"] = view
                elif fields[0] == "native-dialogue-stock":
                    if dialogue_frame is not None:
                        raise ValueError("Duplicate stock dialogue frame")
                    dialogue_frame = fields
                elif fields[0] == "native-dialogue-sewer-host-menu":
                    if (len(fields) != 3 or fields[1] != native_dialogue.CISTERN or data.get("map") != fields[1]
                            or data.get("state") != "hosting" or fields[2] not in {"dialogue", "trade"}):
                        raise ValueError("Invalid host Sewer Thing menu")
                    data["native_dialogue_sewer_host_menu"] = fields[2]
                elif fields[0] == "native-dialogue-progress":
                    if dialogue_progress is not None:
                        raise ValueError("Duplicate stock dialogue progress")
                    dialogue_progress = fields
                elif fields[0] in ("native-borough-barter", native_borough_barter.CRAFT_ACTION, native_borough_barter.OFFER_TAG):
                    if fields[0] == native_borough_barter.CRAFT_ACTION:
                        key, proof = "native_crafting_bench", native_borough_barter.parse_crafting(fields)
                    elif fields[0] == native_borough_barter.OFFER_TAG:
                        key, proof = native_borough_barter.OFFER_KEY, native_borough_barter.parse_offer(fields)
                    else:
                        key, proof = "native_borough_barter", native_borough_barter.parse(fields)
                    if key in data or (data.get("state"), data.get("map")) != ("hosting", proof["map"]):
                        raise ValueError("Invalid stock trade frame scope")
                    data[key] = proof
                elif fields[0] in (native_sewer_barter.OFFERS, native_sewer_barter.ACTION, native_sewer_barter.FIXTURE):
                    if sewer_frame is not None:
                        raise ValueError("Duplicate Sewer Thing trade report")
                    sewer_frame = fields
                elif fields[0] in (native_sewer_barter.OFFER_ROW, native_sewer_barter.DEBIT_ROW):
                    if len(sewer_rows) >= 32:
                        raise ValueError("Too many Sewer Thing trade rows")
                    sewer_rows.append(fields)
                elif profile := native_mosby_tape.BY_PREFIX.get(fields[0]):
                    if profile.key in data:
                        raise ValueError("Duplicate stock tape station proof")
                    data[profile.key] = native_mosby_tape.parse_exchange(fields)
                elif fields[0] == "native-mindcore-scene":
                    if native_mindcore.SCENE in data or (data.get("state"), data.get("map")) != ("hosting", native_mindcore.MAP):
                        raise ValueError("Invalid Data Silo scene scope")
                    data[native_mindcore.SCENE] = native_mindcore.parse_scene(fields)
                elif fields[0] == "native-mindcore-tape":
                    if native_mindcore.PROOF in data or native_mindcore.SCENE not in data:
                        raise ValueError("Invalid Data Silo Results proof scope")
                    data[native_mindcore.PROOF] = native_mindcore.parse_proof(fields)
                elif fields[0] == "native-mindcore-replication":
                    role = {"hosting": "host", "connected": "guest"}.get(data.get("state"))
                    if role is None or data.get("map") != native_mindcore.MAP or native_mindcore.REPLICATION in data:
                        raise ValueError("Invalid Data Silo replication scope")
                    data[native_mindcore.REPLICATION] = native_mindcore.parse_replication(fields, role)
                elif fields[0] == native_datasilo_lift.TAG:
                    role = {"hosting": "host", "connected": "guest"}.get(data.get("state"))
                    if role is None or data.get("map") != native_mindcore.MAP or native_datasilo_lift.KEY in data:
                        raise ValueError("Invalid Data Silo lift frame scope")
                    data[native_datasilo_lift.KEY] = native_datasilo_lift.parse_lift(fields, role)
                elif fields[0] == native_datasilo_door.TAG:
                    role = {"hosting": "host", "connected": "guest"}.get(data.get("state"))
                    if role is None or data.get("map") != native_mindcore.MAP or native_datasilo_door.KEY in data:
                        raise ValueError("Invalid upper Data Silo door frame scope")
                    data[native_datasilo_door.KEY] = native_datasilo_door.parse(fields, role)
                elif fields[0] == "native-standing-fuel-tank":
                    area = data.get("map")
                    name = native_stock_door.actor_map(fields[2]) if len(fields) == 8 else None
                    if (name is None or area != name or fields[1] != area
                            or not fields[2].startswith("Prop_Standing_FuelTank_C ")
                            or data.get("state") not in ("hosting", "connected")
                            or any(value not in ("0", "1") for value in fields[3:5])):
                        raise ValueError("Invalid standing fuel tank report")
                    rotation = list(map(float, fields[5:]))
                    tanks = data.setdefault("native_standing_fuel_tanks", {})
                    if any(not -360 <= angle <= 360 for angle in rotation) or fields[2] in tanks or len(tanks) >= 12:
                        raise ValueError("Invalid standing fuel tank rotation")
                    tanks[fields[2]] = dict(movement=fields[3] == "1", simulating=fields[4] == "1", rotation=rotation)
                elif fields[0] == native_lantern.TAG:
                    if native_lantern.KEY in data:
                        raise ValueError("Duplicate Observatory lantern status")
                    data[native_lantern.KEY] = native_lantern.parse(fields, data.get("state"), data.get("map"))
                elif fields[0] == native_flashlight.SOURCE_TAG and len(fields) == 14 and native_flashlight.KEY not in data:
                    data[native_flashlight.KEY] = native_flashlight.parse_source(fields, data.get("state"))
                elif fields[0] == native_flashlight.VIEW_TAG and len(fields) in (8, 11) and native_flashlight.VIEW not in data:
                    data[native_flashlight.VIEW] = native_flashlight.parse_view(fields, data.get("state"))
                elif fields[0] == native_flashlight.GUEST_SOURCE_TAG and len(fields) in (5, 8) and native_flashlight.GUEST_SOURCE not in data:
                    data[native_flashlight.GUEST_SOURCE] = native_flashlight.parse_guest_source(fields, data.get("state"))
                elif fields[0] == native_flashlight.GUEST_AUTHORITY_TAG and len(fields) in (3, 4):
                    player, authority = native_flashlight.parse_guest_authority(fields, data.get("state"))
                    entries = data.setdefault(native_flashlight.GUEST_AUTHORITY, {})
                    if str(player) in entries or len(entries) >= native_flashlight.MAX_GUEST_SOURCES:
                        raise ValueError("Repeated or oversized guest flashlight authority")
                    entries[str(player)] = authority
                elif fields[0] == native_flashlight.GUEST_VIEW_TAG and len(fields) in (8, 11):
                    report = native_flashlight.parse_view(fields, data.get("state"))
                    entries = data.setdefault(native_flashlight.GUEST_VIEW, {})
                    player = str(report["player"])
                    if player in entries or len(entries) >= native_flashlight.MAX_GUEST_SOURCES:
                        raise ValueError("Repeated or oversized guest flashlight view")
                    entries[player] = report
                elif fields[0] == native_stock_switch.TAG:
                    data.setdefault(native_stock_switch.KEY, {})[fields[2]] = native_stock_switch.parse(
                        fields, data.get("state"), data.get("map"))
                elif fields[0] == native_stock_switch.RETAINED_TAG:
                    row = native_stock_switch.parse(fields, data.get("state"), data.get("map"))
                    entries = data.setdefault(native_stock_switch.RETAINED, {})
                    if fields[2] in entries:
                        raise ValueError("Duplicate retained stock power device")
                    entries[fields[2]] = row
                elif fields[0] == native_stock_switch.RETIRED_TAG:
                    native_stock_switch.read_retired(data, fields)
                elif fields[0] == native_stock_switch.CENSUS_TAG:
                    if (len(fields) != 3 or fields[1] != data.get("map") or data.get("state") != "hosting"
                            or native_stock_switch.CENSUS in data):
                        raise ValueError("Invalid stock switch census scope")
                    data[native_stock_switch.CENSUS] = native_stock_switch.parse_version(fields[2])
                elif fields[0] in (native_stock_door.TAG, native_stock_door.STATE_TAG):
                    actor, report = native_stock_door.parse_state(fields, data.get("state"), data.get("map"))
                    doors = data.setdefault(native_stock_door.KEY, {})
                    if actor in doors or len(doors) >= 240:
                        raise ValueError("Repeated or oversized stock hinged door frame")
                    doors[actor] = report
                elif fields[0] == "native-stock-door-pry":
                    data[native_stock_door.PRY_RESULT] = native_stock_door.parse_pry(fields, data.get("state"), data.get("map"))
                elif (fields[0] == native_stock_door.TRACE_FIXTURE and len(fields) == 5
                      and fields[1] == data.get("map") and native_stock_door.matches_area(fields[2], fields[1])
                      and fields[3] in ("0", "2") and fields[4] in ("0", "1")):
                    data[native_stock_door.TRACE_RESULT] = {"actor": fields[2], "query": int(fields[3]), "panel": fields[4] == "1"}
                elif fields[0] == native_datasilo_lift.RIDER_TAG:
                    slot, rider = native_datasilo_lift.parse_rider(fields)
                    lift = data.get(native_datasilo_lift.KEY)
                    riders = data.setdefault(native_datasilo_lift.RIDER_KEY, {})
                    if not lift or slot in riders or (lift["role"] == "guest" and slot != "local"):
                        raise ValueError("Invalid Data Silo lift rider scope")
                    riders[slot] = rider
                elif fields[0] == native_cistern_lockpick.TAG:
                    if ((data.get("state"), data.get("map")) != ("hosting", native_cistern_lockpick.CISTERN)
                            or native_cistern_lockpick.KEY in data):
                        raise ValueError("Invalid stock Cistern lockpick frame scope")
                    data[native_cistern_lockpick.KEY] = native_cistern_lockpick.parse(fields)
                elif fields[0] == native_resident_scientist.ACTION and data.get("map") == native_resident_scientist.SCIENTIST_SHOP:
                    data[native_resident_scientist.KEY] = native_resident_scientist.parse_progress(fields[1:])
                elif fields[0] in native_mindcore_carry.STATUS_ROWS:
                    key, state, parse = native_mindcore_carry.STATUS_ROWS[fields[0]]
                    if key in data or (data.get("state"), data.get("map")) != (state, native_mindcore.MAP):
                        raise ValueError("Invalid Core carrying bridge scope")
                    data[key] = parse(fields)
                elif fields[0] in (native_mindcore_fixture.CARRY_TAG, native_mindcore_fixture.CARRY_DIAGNOSTIC):
                    key, parse = (
                        (native_mindcore_fixture.CARRY_KEY, native_mindcore_fixture.parse_carry)
                        if fields[0] == native_mindcore_fixture.CARRY_TAG else
                        (native_mindcore_fixture.CARRY_DIAGNOSTIC_KEY, native_mindcore_fixture.parse_carry_diagnostic)
                    )
                    if key in data or (data.get("state"), data.get("map")) != ("hosting", native_mindcore.MAP):
                        raise ValueError("Invalid Data Silo Core carry scope")
                    data[key] = parse(fields)
                elif fields[0] == native_mindcore_fixture.POSE_TAG:
                    role = {"hosting": "host", "connected": "guest"}.get(data.get("state"))
                    if role is None or data.get("map") != native_mindcore.MAP or native_mindcore_fixture.POSE_KEY in data:
                        raise ValueError("Invalid Data Silo Core pose scope")
                    data[native_mindcore_fixture.POSE_KEY] = native_mindcore_fixture.parse_pose(fields, role)
                elif fields[0] == "native-mindcore-view":
                    if native_mindcore_view.KEY in data or (data.get("state"), data.get("map")) != ("connected", native_mindcore.MAP):
                        raise ValueError("Invalid Data Silo local input scope")
                    data[native_mindcore_view.KEY] = native_mindcore_view.parse(fields)
                elif fields[0] == "native-host-invite-journal":
                    if (len(fields) != 3 or data.get("mode") != "host" or data.get("state") != "hosting"
                            or fields[1] != data.get("map") or "native_host_invite_journal" in data
                            or fields[2] not in {"journal", "editing", "pending", "exported", "refused"}):
                        raise ValueError("Invalid host invitation Journal scope")
                    data["native_host_invite_journal"] = fields[2]
                elif fields[0] in (native_package_handoff_journal.JOURNAL_ROW, native_package_handoff_journal.INTENT_ROW):
                    native_package_handoff_journal.parse(fields, data)
                elif fields[0] in (native_package_handoff_journal.RESIDENT_JOURNAL, native_package_handoff_journal.RESIDENT_INTENT):
                    native_package_handoff_journal.parse_resident(fields, data)
                elif fields[0] == "native-mosby-station-view":
                    data[native_mosby_station_view.KEY] = native_mosby_station_view.parse(fields)
                elif fields[0] == "native-mosby-readings":
                    if mosby_frame is not None:
                        raise ValueError("Duplicate Stone Maze quest frame")
                    mosby_frame = fields
                elif fields[0] == "native-mosby-readings-rep":
                    mosby_reputation.append(fields)
                elif fields[0] == "native-mosby-reward":
                    data["native_mosby_reward"] = native_mosby_tape.parse_reward(fields)
                elif fields[0] == native_prototype_drill.TAG:
                    if drill_frame is not None or len(fields) != 23:
                        raise ValueError("Invalid Prototype Drill board frame")
                    drill_frame = fields
                elif fields[0] == native_prototype_drill.REP_TAG:
                    if len(fields) != 10 or len(drill_reputation) >= 3:
                        raise ValueError("Invalid Prototype Drill faction row")
                    drill_reputation.append(fields)
                elif fields[0] == native_prototype_drill.REWARD_TAG:
                    if (len(fields) != 7 or native_prototype_drill.REWARD_KEY in data
                            or (data.get("state"), data.get("map")) != ("hosting", fields[1])):
                        raise ValueError("Invalid Prototype Drill reward frame")
                    data[native_prototype_drill.REWARD_KEY] = native_prototype_drill.parse_reward(fields)
                elif fields[0] == "native-subway-valve-board":
                    if native_subway_valve.BOARD_KEY in data:
                        raise ValueError("Duplicate Flood Control board report")
                    data[native_subway_valve.BOARD_KEY] = native_subway_valve.parse_board(fields, data.get("state"), data.get("map"))
                elif fields[0] == "native-subway-valve-rep":
                    report = data.get(native_subway_valve.BOARD_KEY)
                    if len(fields) != 4 or not report or fields[1] not in native_subway_valve.FACTIONS or fields[1] in report["reputation"]:
                        raise ValueError("Invalid Flood Control reputation row")
                    report["reputation"][fields[1]] = {"before": int(fields[2]), "after": int(fields[3])}
                elif fields[0] == "native-subway-valve-objective":
                    data[native_subway_valve.OBJECTIVE] = native_subway_valve.parse_objective(fields, data.get("state"), data.get("map"))
                elif fields[0] == "native-subway-valve-scene":
                    data[native_subway_valve.SCENE] = native_subway_valve.parse_scene(fields, data.get("state"), data.get("map"))
                elif fields[0] == "native-subway-valve-reward":
                    data[native_subway_valve.REWARD] = native_subway_valve.parse_reward(fields, data.get("state"), data.get("map"))
                elif fields[0] == "native-subway-valve-fixture":
                    data[native_subway_valve.FIXTURE_KEY] = native_subway_valve.parse_fixture(fields, data.get("state"), data.get("map"))
                elif fields[0] == "native-dialogue-line":
                    dialogue_lines.append(fields)
                elif fields[0] == "native-dialogue-choice":
                    dialogue_choices.append(fields)
                elif fields[0] == "native-bounty-board" and len(fields) == 4:
                    data["native_bounty_board"] = dict(zip(("map", "pawn", "board"), fields[1:]))
                elif fields[0] in COLLECTION_PREFIXES and len(fields) == 15 and fields[14] in ("0", "1"):
                    proof = dict(zip(("operation", "map", "pawn", "board", "quest"), fields[1:6]))
                    for name, value in zip(("step_before", "step_after", "cash_before", "cash_after", "xp_before", "xp_after"), fields[6:12]):
                        proof[name] = None if value == "-" else int(value)
                    proof.update(objective_guid=fields[12], objective_owner=fields[13], can_turn_in=fields[14] == "1", reputation={})
                    data[COLLECTION_PREFIXES[fields[0]].key] = proof
                elif fields[0].endswith("-reputation") and len(fields) == 4 and (spec := COLLECTION_PREFIXES.get(fields[0].removesuffix("-reputation"))):
                    if spec.key in data and fields[1] in spec.factions:
                        data[spec.key]["reputation"][fields[1]] = {"before": int(fields[2]), "after": int(fields[3])}
                elif fields[0] == native_black_box.COMPLETION_TAG and native_black_box.KEY in data:
                    proof = data[native_black_box.KEY]
                    proof["completion"] = None if "completion" in proof else native_black_box.parse_completion(fields)
                elif fields[0] == "native-meet-broker" and len(fields) == 13:
                    proof = dict(zip(("operation", "map", "pawn", "board", "quest"), fields[1:6]))
                    numbers = ("step_before", "step_after", "cash_before", "cash_after", "xp_before", "xp_after")
                    proof.update((name, None if value == "-" else int(value)) for name, value in zip(numbers, fields[6:12]))
                    data["native_meet_broker"] = dict(proof, weapon_guid=fields[12])
                elif fields[0] == "native-meet-broker-reputation" and len(fields) == 3 and "native_meet_broker" in data:
                    data["native_meet_broker"].update(reputation_before=int(fields[1]), reputation_after=int(fields[2]))
                elif fields[0] == "native-lenny-objective" and len(fields) == 16 and fields[12] in ("host", "guest", "-"):
                    numbers = ("step_before", "step_after", "flag_before", "flag_after", "xp_before", "xp_after")
                    data["native_lenny_objective"] = {
                        **dict(zip(("map", "spawner", "target", "state"), fields[1:5])),
                        "replicated": fields[5] == "1",
                        **{key: None if value == "-" else int(value) for key, value in zip(numbers, fields[6:12])},
                        "shooter_role": fields[12], "shooter": fields[13], "projectile": fields[14],
                        "health": None if fields[15] == "-" else _finite(fields[15]),
                    }
                elif fields[0] == "native-lenny-client" and len(fields) == 5:
                    data["native_lenny_client"] = {"map": fields[1], "spawner": fields[2],
                                                   "local": int(fields[3]), "simulated": int(fields[4])}
                elif fields[0] == "native-lenny-aim" and len(fields) == 7 and valid_guid(fields[4]):
                    data["native_lenny_aim"] = dict(zip(("map", "pawn", "target", "guid"), fields[1:5]),
                                                   distance=_finite(fields[5]), component=fields[6])
                elif fields[0] == "native-spratt-objective":
                    if native_spratt.KEY in data:
                        raise ValueError("Repeated stock Spratt objective report")
                    if proof := native_spratt.parse_objective(fields, area=data.get("map"), phase=data.get("state")):
                        data[native_spratt.KEY] = proof
                elif fields[0] == "native-spratt-client":
                    if native_spratt.CLIENT_KEY in data:
                        raise ValueError("Repeated stock Spratt client report")
                    if proof := native_spratt.parse_client(fields, area=data.get("map"), phase=data.get("state")):
                        data[native_spratt.CLIENT_KEY] = proof
                elif fields[0] == native_spratt_fixture.AIM and len(fields) == 7 and valid_guid(fields[4]):
                    data[native_spratt_fixture.KEY] = dict(zip(("map", "pawn", "target", "guid"), fields[1:5]),
                                                         distance=_finite(fields[5]), component=fields[6])
                elif fields[0] in JAMMER_ROWS:
                    spec, kind = JAMMER_ROWS[fields[0]]
                    key = spec.key
                    if kind == "" and len(fields) == 12:
                        names = ("operation", "map", "pawn", "board", "quest")
                        numbers = ("step_before", "step_after", "cash_before", "cash_after", "xp_before", "xp_after")
                        proof = dict(zip(names, fields[1:6]))
                        proof.update((name, None if value == "-" else int(value)) for name, value in zip(numbers, fields[6:]))
                        data[key] = {**proof, "reputation": {}}
                    elif kind == "reputation" and len(fields) == 4 and fields[1] in spec.factions and key in data:
                        data[key]["reputation"][fields[1]] = {"before": int(fields[2]), "after": int(fields[3])}
                    elif kind == "objective" and len(fields) == 12 and fields[9] in ("host", "guest", "-"):
                        names = ("step_before", "step_after", "xp_before", "xp_after")
                        numeric = dict((name, None if value == "-" else int(value)) for name, value in zip(names, fields[5:9]))
                        data[f"{key}_objective"] = {
                            "map": fields[1], "jammer": fields[2], "trigger": fields[3], "state": fields[4],
                            **numeric, "shooter_role": fields[9], "shooter": fields[10], "projectile": fields[11],
                        }
                    elif kind == "aim" and len(fields) == 7 and valid_guid(fields[4]):
                        data[f"{key}_aim"] = dict(zip(("map", "pawn", "jammer", "guid"), fields[1:5]),
                                                  distance=_finite(fields[5]), component=fields[6])
                    elif kind == "projection" and len(fields) == 5 and fields[3] in ("present", "hidden", "absent"):
                        data[f"{key}_projection"] = dict(zip(("map", "actor", "state", "audio"), fields[1:]))
                    elif kind == "pose":
                        if native_flood_jammer.POSE in data:
                            raise ValueError("Duplicate authored jammer pose")
                        data[native_flood_jammer.POSE] = native_flood_jammer.parse_pose(
                            fields, data.get("state"), data.get("map"), spec)
                elif fields[0] == "native-guest-clock" and len(fields) == 9 and fields[6] in ("armed", "projected"):
                    data[native_guest_clock.KEY] = native_guest_clock.parse_report(fields)
                elif fields[0] == "native-guest-clock-fixture" and len(fields) == 8:
                    data["native_guest_clock_fixture"] = {
                        "map": fields[1], "pawn": fields[2], "epoch": fields[3], "sequence": int(fields[4]),
                        "milliseconds": int(fields[5]), "calls": int(fields[6]), "text": fields[7],
                    }
                elif fields[0] == "native-network-timeout" and len(fields) == 2:
                    data["native_network_timeout"] = _finite(fields[1])
                elif fields[0] == "native-guest-stock-creator" and len(fields) in (4, 5):
                    creator_state, attempt, appearance = fields[1:4]
                    profile = fields[4] if len(fields) == 5 else "-"
                    if (creator_state not in {"opening", "creating", "returning", "captured", "cancelled", "failed"}
                            or not re.fullmatch(r"[a-f0-9]{32}", attempt)
                            or (creator_state == "captured" and not native_player_avatar.character_appearance(appearance))
                            or (creator_state == "captured" and profile != "-" and not valid_profile(profile))
                            or (creator_state != "captured" and (appearance, profile) != ("-", "-"))):
                        raise ValueError("Invalid guest character creator receipt")
                    data["native_guest_stock_creator"] = {"state": creator_state, "attempt": attempt,
                                                          "appearance": None if appearance == "-" else appearance,
                                                          "profile": None if profile == "-" else profile}
                elif fields[0] == "native-guest-hurt" and len(fields) == 8 and data.get("state") == "hosting":
                    cues = data.setdefault(native_damage_feedback.KEY, [])
                    if len(cues) < native_damage_feedback.STATUS_LIMIT and (cue := native_damage_feedback.parse(fields)):
                        cues.append(cue)
                elif fields[0] == "native-voice-speaker" and len(fields) in {4, 7} and data.get("state") == "hosting":
                    name, personality, pitch = fields[1:4]
                    pitch = _finite(pitch)
                    position = [_finite(axis) for axis in fields[4:]]
                    if name.startswith("Player_FP_C ") and native_voice.speaker(personality, pitch):
                        profile = [personality, pitch]
                        if native_guest_drop_record.valid_position(position):
                            profile.append(position)
                        data.setdefault("native_voice_speakers", {})[name] = profile
                elif fields[0] == "native-voice-event" and len(fields) == 4 and data.get("state") in {"hosting", "connected"}:
                    events = data.setdefault("native_voice_events", [])
                    nonce, kind, name = fields[1:]
                    if (len(events) < native_voice.LIMIT and nonce.isdecimal() and len(nonce) <= 15
                            and kind in native_voice.EVENTS and name.startswith("Player_FP_C ")):
                        events.append([int(nonce), kind, name])
                elif fields[0] == "native-stock-creator" and len(fields) == 4:
                    creator_state, area, slot = fields[1:]
                    if (creator_state not in {"opening", "creating", "cancelled", "failed", "travelling", "verified"}
                            or not re.fullmatch(r"SFCoopLive_[a-f0-9]{32}", slot)
                            or area != "-" and not re.fullmatch(r"/Game/Classes/Maps/[A-Za-z0-9_/]+", area)):
                        raise ValueError("Invalid stock character creator receipt")
                    data["native_stock_creator"] = {"state": creator_state, "map": None if area == "-" else area,
                                                    "working_slot": slot}
                elif fields[0] == "native-fresh-campaign" and len(fields) == 17:
                    fresh = dict(zip(("state", "preset", "difficulty", "map", "working_slot"), fields[1:6]))
                    seeds_and_counters = ("instance_seed", "world_seed", "artifact_seed", "storm_seed", "cash", "debt", "xp", "backpack_count")
                    fresh.update(zip(seeds_and_counters, map(int, fields[6:14])))
                    fresh.update(zip(("armor", "rest_level", "proof"), fields[14:]))
                    data["native_fresh_campaign"] = fresh
                elif fields[0] == native_stock_enemy_drops.TAG:
                    report = native_stock_enemy_drops.parse(fields, data.get("state"), data.get("map"))
                    drops = data.setdefault(native_stock_enemy_drops.KEY, {})
                    if len(drops) >= 128 or report["actor"] in drops:
                        raise ValueError("Repeated or oversized stock enemy drop observation")
                    drops[report["actor"]] = report
                elif fields[0] == native_stock_enemy_drops.BROKER_CUE_TAG:
                    if (fields[1:] != [native_stock_enemy_drops.BLACK_MARKET] or data.get("map") != fields[1]
                            or data.get("state") not in {"hosting", "connected"}):
                        raise ValueError("Invalid stock Broker dialogue collision observation")
                    data[native_stock_enemy_drops.BROKER_CUE] = True
                elif fields[0] == native_stock_enemy_drops.PROOF_TAG:
                    data[native_stock_enemy_drops.PROOF_KEY] = native_stock_enemy_drops.parse_escrow(fields, data)
                elif fields == ["native-stock-enemy-memory", "1"] and data.get("state") == "hosting":
                    data[native_stock_enemy_drops.MEMORY_CAPABILITY] = True
                elif fields[0] == native_stock_enemy_drops.BANKED:
                    data[native_stock_enemy_drops.BANK_KEY] = native_stock_enemy_drops.parse_bank(fields, data)
                elif fields[0] == native_stock_enemy_drops.CLAIMED:
                    data[native_stock_enemy_drops.CLAIM_KEY] = native_stock_enemy_drops.parse_claim(fields, data)
                elif fields[0] == "native-enemy-loot" and len(fields) == 18 and fields[13] in ("0", "1"):
                    _enemy_row(data, "native_enemy_loot", fields[2], {"map": fields[1], "bandit": fields[2], "state": fields[3], "hits": int(fields[4]),
                                                 "killer_role": fields[5], "killer_pawn": fields[6], "projectile": fields[7],
                                                 "damage": _finite(fields[8]), "hp_before": _finite(fields[9]), "hp_after": _finite(fields[10]),
                                                 "loot_calls": int(fields[11]), "bounty_calls": int(fields[12]), "bounty_active": fields[13] == "1",
                                                 "bounty_instances": int(fields[14]), "ammo_actor": fields[15], "ammo_class": fields[16],
                                                 "ammo_quantity": int(fields[17])})
                elif fields[0] == "native-enemy-bounty" and len(fields) == 11:
                    _enemy_row(data, "native_enemy_bounty", fields[2], {
                        "map": fields[1], "bandit": fields[2], "source": fields[3], "override_count": int(fields[4]),
                        "original_active": fields[5] == "1", "original_instances": int(fields[6]),
                        "permanent_count": int(fields[7]), "timed_count": int(fields[8]), "gear_count": int(fields[9]),
                        "cache_unchanged": fields[10] == "1",
                    })
                elif (len(fields) == 2 and fields[0] == "native-enemy-loot-cqc-capability" and fields[1] in ("1", "2", "3")):
                    data["native_enemy_loot_cqc_capability"] = True
                    data["native_enemy_loot_cqc_version"] = int(fields[1])
                elif fields in (["native-enemy-shell-view-capability", "1"], ["native-enemy-shell-view-capability", "2"]):
                    data["native_enemy_shell_view_capability"] = True
                    data["native_enemy_shell_view_version"] = int(fields[1])
                elif fields[0] == "native-enemy-shell-authority" and len(fields) == 5 and fields[1] == data.get("map"):
                    if authority := native_enemy_shells.parse_authority(*fields[1:]):
                        data[native_enemy_shells.AUTHORITY_KEY] = authority
                elif fields[0] == "native-enemy-shell-view" and len(fields) == 5 and fields[1] == data.get("map"):
                    if view := native_enemy_shells.parse_view(*fields[1:]):
                        data[native_enemy_shells.KEY] = view
                elif fields[0] == "native-enemy-loot-cqc" and len(fields) == 6 and all(value in ("0", "1") for value in fields[4:]):
                    _enemy_row(data, "native_enemy_loot_cqc", fields[2], {"map": fields[1], "bandit": fields[2],
                                                     "killer_character": None if fields[3] == "-" else fields[3],
                                                     "reserved": fields[4] == "1", "captured": fields[5] == "1"})
                elif fields[0] == "native-enemy-loot-cqc-target" and len(fields) == 6 and fields[2] in ENEMY_LOOT_ACTORS:
                    data.setdefault("native_enemy_loot_cqc_targets", {})[fields[2]] = dict(
                        zip(("map", "actor", "target", "character", "ai_controller"), fields[1:]))
                elif fields[0] == "native-enemy-loot-death-view" and len(fields) == 8:
                    area, actor, mode, epoch, guid, hidden, collision = fields[1:]
                    if (hidden in ("0", "1") and collision in ("0", "1")
                            and (mode == "projected" and len(epoch) == 32
                                 and all(char in "0123456789abcdef" for char in epoch) and valid_guid(guid)
                                 and (hidden, collision) == ("1", "0")
                                 or mode in ("present", "stock") and (epoch, guid) == ("-", "-"))):
                        _enemy_row(data, "native_enemy_loot_death_view", actor, {
                            "map": area, "actor": actor, "state": mode, "epoch": None if epoch == "-" else epoch,
                            "guid": None if guid == "-" else guid, "hidden": hidden == "1", "collision": collision == "1",
                        })
                elif fields == ["native-enemy-loot-memory", "1"] and data.get("state") == "hosting":
                    data["native_enemy_loot_memory"] = True
                elif fields[0] == "native-enemy-loot-escrow" and len(fields) in (11, 12, 15):
                    proof = dict(zip(("map", "state", "pawn", "actor", "slot", "guid"), fields[1:7]),
                                 units=None if fields[7] == "-" else int(fields[7]),
                                 position=[_finite(axis) for axis in fields[8:11]])
                    if proof["state"] == "merged":
                        if (len(fields) != 15 or data.get("state") != "hosting" or proof["map"] != data.get("map")
                                or not SLOT.fullmatch(proof["slot"]) or fields[7:11] != ["-"] * 4):
                            raise ValueError("Invalid stock enemy shell merge proof")
                        proof["merge"] = native_loot.parse_stack_merge((proof["guid"], *fields[11:]))
                    elif proof["state"] == "captured" and fields[11:] == ["memory"]:
                        proof["memory"] = True
                    elif len(fields) != 11:
                        raise ValueError("Unexpected stock enemy shell escrow proof")
                    data["native_enemy_loot_escrow"] = proof
                elif (fields[0] == "native-enemy-loot-retire-proof" and len(fields) == 6 and fields[1] == "1"
                        and fields[2] == data.get("map") and SLOT.fullmatch(fields[4]) and valid_guid(fields[5])):
                    data["native_enemy_loot_retire_proof"] = dict(schema=1, map=fields[2], actor=fields[3],
                                                                 slot=fields[4], guid=fields[5])
                elif fields[0] == "native-campaign-npc" and len(fields) == 10:
                    data["native_campaign_npc"] = {
                        "map": fields[1], "viewer": fields[2], "stock_receipts": int(fields[3]), "stage": fields[4],
                        "spawner": fields[5], "squad_data": fields[6], "cohort_size": int(fields[7]),
                        "replicated": int(fields[8]), "spawn_denials": int(fields[9]), "members": [],
                    }
                elif fields[0] == "native-campaign-npc-host-roster" and len(fields) == 5 and data.get("state") == "hosting":
                    data["native_campaign_npc_host_roster"] = {
                        "map": fields[1], "husks": int(fields[2]), "boars": int(fields[3]), "defeated": int(fields[4]),
                    }
                elif fields[0] == "native-campaign-npc-census" and len(fields) == 10 and "native_campaign_npc" in data:
                    metrics = ("natural_calls", "authority", "simulated", "other", "simulated_controllers",
                               "ai_denials", "antfarm")
                    data["native_campaign_npc"].update(zip(metrics, map(int, fields[3:])))
                elif fields[0] == "native-campaign-npc-network" and len(fields) == 10 and "native_campaign_npc" in data:
                    npc = data["native_campaign_npc"]
                    counts = tuple(map(int, fields[3:7]))
                    if fields[1:3] != [npc["map"], npc["viewer"]] or any(count < 0 for count in counts):
                        raise ValueError("Invalid native campaign NPC network report")
                    npc["network"] = {
                        **dict(zip(("authority_network_ready", "local_authority_begins", "local_authority_initializes",
                                    "early_spawn_denials"), counts)),
                        **dict(zip(("last_actor", "last_caller", "last_script"), fields[7:])),
                    }
                elif fields[0] == "native-campaign-npc-member" and len(fields) == 4 and "native_campaign_npc" in data:
                    data["native_campaign_npc"]["members"].append(fields[3])
                elif fields[0] == "native-campaign-npc-notdeer":
                    npc = data.get("native_campaign_npc", {})
                    viewer = npc.get("viewer")
                    if (len(fields) != 4 or "family" in npc or fields[1:3] != [npc.get("map"), npc.get("viewer")]
                            or npc.get("map") != CROSSROADS or viewer not in ("host", "client")
                            or (data.get("map"), data.get("mode"), data.get("state"), data.get("server_connection"))
                            != (CROSSROADS, viewer, "hosting" if viewer == "host" else "connected", viewer == "client")):
                        raise ValueError("Invalid stock NotDeer family report")
                    replica = fields[3]
                    if replica != "-":
                        prefix = f"NPC_NotDeer_C {CROSSROADS}.CrossRoads_P:PersistentLevel.NPC_NotDeer_C_"
                        serial = replica.removeprefix(prefix)
                        if (npc["viewer"] != "client" or npc.get("simulated") != 1 or npc.get("simulated_controllers") != 0
                                or not serial.isascii() or not serial.isdigit() or len(serial) > 10):
                            raise ValueError("Invalid stock NotDeer replica identity")
                    npc.update(family="notdeer", replica=None if replica == "-" else replica)
                elif fields[0] == "native-campaign-npc-saved-squads" and len(fields) == 8:
                    data["native_campaign_npc_saved_squads"] = {
                        "map": fields[1], "viewer": fields[2], "observed_calls": int(fields[3]), "denials": int(fields[4]),
                        "qualification": fields[5], "spawner": fields[6], "data": fields[7],
                    }
                elif fields[0] == "native-campaign-npc-approach" and len(fields) == 7:
                    data["native_campaign_npc_approach"] = {"map": fields[1], "member": fields[2], "host_pawn": fields[3],
                                                           "guest_pawn": fields[4], "host_distance": _finite(fields[5]),
                                                           "guest_distance": _finite(fields[6])}
                elif fields[0] == "native-campaign-flayer-projectile" and len(fields) == 9:
                    area, serial, shooter, victim, projectile, before, after, amount = fields[1:]
                    level = area + ".CrossRoads_P:PersistentLevel."
                    sequence = int(serial)
                    before, after, amount = map(_finite, (before, after, amount))
                    rows = data.setdefault("native_campaign_flayer_projectile_hits", [])
                    suffixes = [name.removeprefix(f"{kind} {level}{kind}_") for kind, name in (
                        ("Player_FP_C", shooter), ("NPC_Flayer_C", victim), ("Projectile_Pistol_Light_C", projectile))]
                    if (area != "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P" or data.get("map") != area
                            or data.get("state") != "hosting" or not 1 <= sequence < 2**53 or len(rows) >= 16
                            or (rows and rows[-1]["sequence"] <= sequence) or None in (before, after, amount)
                            or not 0 < after < before <= 180 or not 0 < amount <= 180
                            or abs(before - after - amount) > 1e-6
                            or any(not suffix.isascii() or not suffix.isdecimal() for suffix in suffixes)):
                        raise ValueError("Invalid exact stock Flayer projectile hit")
                    rows.append(dict(map=area, sequence=sequence, shooter=shooter, victim=victim, projectile=projectile,
                                     before=before, after=after, damage=amount))
                elif fields[0] == "native-campaign-flayer-projectile-status" and len(fields) == 3:
                    area, proof = fields[1:]
                    if (area == "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P" and data.get("map") == area
                            and data.get("state") == "hosting" and len(proof) <= 64
                            and proof.isascii() and proof.islower() and proof.replace("_", "").isalpha()):
                        data["native_campaign_flayer_projectile_status"] = proof
                elif fields[0] == "native-campaign-flayer-shot-aim" and len(fields) in (5, 6):
                    area, victim, shooter, reach = fields[1:5]
                    stage = fields[5] if len(fields) == 6 else "applied"
                    reach = _finite(reach)
                    if (area != "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P" or data.get("map") != area
                            or data.get("state") != "hosting" or not (stage == "armed" and reach is None
                            or stage == "applied" and reach is not None and 300 <= reach <= 660)):
                        raise ValueError("Invalid exact stock Flayer shooting fixture")
                    data["native_campaign_flayer_shot_aim"] = dict(map=area, victim=victim, shooter=shooter, reach=reach, state=stage)
                elif fields[0] == "native-campaign-npc-approach-geometry" and len(fields) == 8:
                    data["native_campaign_npc_approach_geometry"] = {
                        "map": fields[1], "member": fields[2], "sweep": _finite(fields[3]),
                        "floor_pairs": int(fields[4]), "placed_pairs": int(fields[5]),
                        "trace": fields[6], "component": fields[7],
                    }
                elif fields[0] == "native-campaign-npc-refresh" and len(fields) == 13:
                    keys = ("population", "capacity", "markers", "eligible_markers", "stock_calls")
                    data["native_campaign_npc_refresh"] = {
                        "map": fields[1], "mode": fields[2], "state": fields[3],
                        **dict(zip(keys, map(int, fields[4:9]))),
                        "spawner": fields[9], "data": fields[10],
                        "husk_receipts_before": int(fields[11]), "husk_receipts_after": int(fields[12]),
                    }
                elif fields[0] == "native-campaign-npc-combat" and len(fields) == 16:
                    identifiers = ("map", "state", "host_pawn", "guest_pawn", "attacker", "current_target")
                    counters = ("attempts", "guest_hits", "host_hits")
                    health = ("host_baseline", "host_at_hit", "host_current", "guest_before", "guest_after", "guest_current")
                    data["native_campaign_npc_combat"] = {
                        **dict(zip(identifiers, fields[1:7])), **dict(zip(counters, map(int, fields[7:10]))),
                        **dict(zip(health, map(_finite, fields[10:]))),
                    }
                elif fields[0] == "native-campaign-npc-melee-sickness" and len(fields) == 15:
                    identities = ("map", "host_pawn", "guest_pawn", "attacker")
                    counters = ("guest_before", "guest_after", "host_before", "host_after", "host_current",
                                "reads_before", "reads_after", "writes_before", "writes_after", "stock_dose")
                    data["native_campaign_npc_melee_sickness"] = {
                        **dict(zip(identities, fields[1:5])), **dict(zip(counters, map(int, fields[5:]))),
                    }
                elif fields[0] == "native-guest-reload-intent":
                    if intent := _guest_reload_intent(fields):
                        data["native_guest_reload_intent"] = intent
                elif (fields[0] == "native-guest-equipment-selection" and len(fields) == 5 and valid_guid(fields[4])
                      and (selection := _held_input_sequence(fields[3]))):
                    data["native_guest_equipment_selection"] = {"map": fields[1], "pawn": fields[2],
                                                                  "sequence": selection, "guid": fields[4]}
                elif (fields[0] == "native-guest-fire-mode" and len(fields) == 6 and valid_guid(fields[4])
                      and fields[5] in (*FIRE_MODES, *BARREL_MODES) and (sequence := _held_input_sequence(fields[3]))
                      and data.get("state") == "connected" and fields[1] == data.get("map") and len(fields[2]) <= 512):
                    data.setdefault("native_guest_fire_modes", []).append(
                        (sequence, fields[1], fields[2], fields[4], fields[5]))
                elif (fields[0] == "native-guest-equipped-weapon" and len(fields) in (4, 5, 6, 7, 9, 10)
                      and fields[3] in PRIMARY_KINDS):
                    equipped = {"guid": fields[2], "kind": fields[3]}
                    if len(fields) >= 5 and re.fullmatch(r"[0-9]{1,4}", fields[4]) and int(fields[4]) <= 4096:
                        equipped["rounds"] = int(fields[4])
                    if len(fields) >= 6 and fields[3] in native_smg_hold.HOLD_KINDS and fields[5] in ("semi", "auto"):
                        equipped["fire_mode"] = fields[5]
                    if len(fields) >= 7 and valid_mounted_ammo(fields[3], fields[6]):
                        equipped["ammo_class"] = fields[6]
                    if (len(fields) >= 9 and fields[3] in LOKI_KINDS and fields[7] in ("0", "1", "2", "3", "4")
                            and fields[8] in LOKI_AMMO):
                        equipped["underbarrel_rounds"], equipped["underbarrel_ammo"] = int(fields[7]), fields[8]
                        if len(fields) == 10 and fields[9] in BARREL_MODES:
                            equipped["barrel_mode"] = fields[9]
                    data.setdefault("native_guest_equipped_weapons", {})[fields[1]] = equipped
                elif fields[0] == "native-guest-primary-fixture" and len(fields) == 6:
                    data["native_guest_primary_fixture"] = {"map": fields[1], "pawn": fields[2], "guid": fields[3],
                                                            "sequence": int(fields[4]), "stock_wrappers": int(fields[5])}
                elif (fields[0] == "native-guest-spade-intent" and len(fields) in (5, 6) and valid_guid(fields[3])
                      and fields[1] == data.get("map") and data.get("state") == "connected" and len(fields[2]) <= 512
                      and (sequence := _held_input_sequence(fields[4]))
                      and (len(fields) == 5 or native_host_dig_live.qualified_input(fields[5]))):
                    data[native_host_dig_live.GUEST_INTENT] = (sequence, fields[1], fields[2], fields[3], "spade", *fields[5:])
                elif fields[0] == "native-guest-primary-scope" and len(fields) in {6, 7}:
                    data["native_guest_primary_scope"] = dict(zip(("map", "pawn", "guid", "kind", "mode"), fields[1:6]))
                    if len(fields) == 7 and fields[6] == "1":
                        data["native_guest_primary_scope"]["pump_trigger_held"] = True
                elif (fields[0] == "native-guest-primary-publication" and len(fields) == 7 and valid_guid(fields[3])
                      and fields[4] in ("tap", "held") and (sequence := _held_input_sequence(fields[5]))
                      and fields[6] in ("memory", "file")):
                    published = data.setdefault("native_guest_primary_publication", {})
                    if fields[4] in published:
                        raise ValueError("Repeated stock primary publication channel")
                    published[fields[4]] = dict(zip(("map", "pawn", "guid"), fields[1:4]),
                                                sequence=sequence, lane=fields[6])
                elif (fields[0] == "native-guest-held-fire" and len(fields) == 7 and valid_guid(fields[3])
                      and (stroke := _held_input_sequence(fields[4])) and fields[5] == "held"
                      and fields[6] in ("mapped-key", "edge-window", "headless-fixture")):
                    data["native_guest_held_fire"] = dict(zip(("map", "pawn", "guid"), fields[1:4]),
                                                         stroke=stroke, state=fields[5], proof=fields[6])
                elif (fields[0] == "native-guest-held-fire-fixture" and len(fields) == 7 and valid_guid(fields[3])
                      and (sequence := _held_input_sequence(fields[4])) and (stroke := _held_input_sequence(fields[5]))
                      and (fields[6] == "press" and sequence == stroke or fields[6] == "release" and sequence > stroke)):
                    data["native_guest_held_fire_fixture"] = dict(zip(("map", "pawn", "guid"), fields[1:4]),
                                                                 sequence=sequence, stroke=stroke, edge=fields[6])
                elif fields[0] == "native-host-camera-ready" and len(fields) == 4 and valid_guid(fields[3]):
                    data["native_host_camera_ready"] = dict(zip(("map", "pawn", "guid"), fields[1:]))
                elif fields[0] == "native-host-camera-scope" and len(fields) == 5 and fields[4] == "stock_held" and valid_guid(fields[3]):
                    data["native_host_camera_scope"] = dict(zip(("map", "pawn", "guid", "mode"), fields[1:]))
                elif fields[0] == "native-host-camera-fixture" and len(fields) == 6 and valid_guid(fields[3]):
                    data["native_host_camera_fixture"] = {"map": fields[1], "pawn": fields[2], "guid": fields[3],
                                                          "sequence": int(fields[4]), "stock_wrappers": int(fields[5])}
                elif fields[0] == "native-host-camera-equip-fixture" and len(fields) == 5 and valid_guid(fields[3]):
                    data["native_host_camera_equip_fixture"] = dict(zip(("map", "pawn", "guid", "state"), fields[1:]))
                elif fields[0] == native_host_dig.TAG:
                    if native_host_dig.KEY in data:
                        raise ValueError("Repeated stock host dig report")
                    data[native_host_dig.KEY] = native_host_dig.parse(fields, data.get("state"), data.get("map"))
                elif fields == ["native-host-dig-live-capability", "1"]:
                    data["native_host_dig_live_capability"] = True
                elif fields[0] == native_host_dig_live.TAG:
                    if native_host_dig_live.KEY in data:
                        raise ValueError("Duplicate live stock dig report")
                    data[native_host_dig_live.KEY] = native_host_dig_live.parse(fields, data.get("state"), data.get("map"))
                elif fields[0] == native_host_dig_live.DIAGNOSTIC:
                    diagnostic = native_host_dig_live.parse_diagnostic(fields, data.get("state"), data.get("map"))
                    if diagnostic is not None:
                        data[native_host_dig_live.DIAGNOSTIC_KEY] = diagnostic
                elif fields[0] == "native-host-landmine":
                    report = parse_host_landmine(fields)
                    if report:
                        data["native_host_landmine"] = report
                elif fields[0] == "native-guest-bandage" and len(fields) == 13 and fields[12] in ("0", "1"):
                    data["native_guest_bandage"] = {"state": fields[1], "map": fields[2], "pawn": fields[3], "guid": fields[4],
                                                   "quantity_before": int(fields[5]), "quantity_after": int(fields[6]),
                                                   "regen_before": _finite(fields[7]), "regen_after": _finite(fields[8]),
                                                   "health_before": _finite(fields[9]), "health_after": _finite(fields[10]),
                                                   "max_health": _finite(fields[11]), "hemophilia": fields[12] == "1"}
                elif fields[0] in STOCK_CONSUMABLES or fields[0] in (
                    STARTER_BAG, native_guest_consumable.MAIL_PACKAGE, native_guest_consumable.MISSING_CONTACT,
                    native_guest_consumable.STOCK_CONTAINER,
                ):
                    if fields[0] == STARTER_BAG:
                        proof = parse_starter_bag(fields)
                    elif fields[0] == native_guest_consumable.MAIL_PACKAGE:
                        proof = native_guest_consumable.parse_mail_package(fields)
                    elif fields[0] == native_guest_consumable.MISSING_CONTACT:
                        proof = native_guest_consumable.parse_missing_contact_package(fields)
                    elif fields[0] == native_guest_consumable.STOCK_CONTAINER:
                        proof = native_guest_consumable.parse_stock_container(fields)
                    else:
                        proof = parse_meal(fields)
                    key = CONSUMABLE_RESULT[fields[0]]
                    if key in data or data.get("state") != "hosting" or data.get("map") != proof["map"]:
                        raise ValueError("Invalid stock item use report scope")
                    data[key] = proof
                elif fields[0] in (native_guest_consumable.PERSONAL, native_guest_consumable.PERSONAL_PREVIEW):
                    preview = fields[0] == native_guest_consumable.PERSONAL_PREVIEW
                    proof = native_guest_consumable.parse_personal(fields, preview=preview)
                    key = native_guest_consumable.PERSONAL_PREVIEW_KEY if preview else native_guest_consumable.PERSONAL_KEY
                    if (key in data or data.get("state") != ("connected" if preview else "hosting")
                            or data.get("map") != proof["map"]
                            or preview and data.get("pawns", {}).get("local", {}).get("name") != proof["pawn"]):
                        raise ValueError("Invalid personal consumable receipt scope")
                    data[key] = proof
                elif fields[0] == "native-guest-mre-fixture" and len(fields) in (6, 10, 11):
                    area, pawn, food, intox, host_intox = fields[1:6]
                    if (data.get("state") != "hosting" or data.get("map") != area or not pawn.startswith("Player_FP_C " + area + ".")
                            or (float(food), int(intox)) != (17, 42) or not 0 <= int(host_intox) <= 100
                            or "native_guest_mre_fixture" in data):
                        raise ValueError("Invalid detached MRE fixture report")
                    data["native_guest_mre_fixture"] = {"map": area, "pawn": pawn, "food": 17, "intoxication": 42,
                                                         "host_intoxication": int(host_intox)}
                    if len(fields) == 10:
                        vitals = tuple(map(_finite, fields[6:]))
                        if vitals != (250, 210, 250, 230):
                            raise ValueError("Invalid detached MRE fixture wound baseline")
                        data["native_guest_mre_fixture"]["wound_baseline"] = dict(zip(
                            ("hp_before", "hp_after", "regen_before", "regen_after"), vitals))
                    elif len(fields) == 11:
                        damage = tuple(map(_finite, fields[6:]))
                        if damage != (40, 250, 210, 250, 230):
                            raise ValueError("Invalid stock MRE fixture nonlethal damage proof")
                        data["native_guest_mre_fixture"]["damage"] = dict(zip(
                            ("amount", "hp_before", "hp_after", "regen_before", "regen_after"), damage))
                elif fields[0] == "native-guest-regen" and len(fields) in (4, 16):
                    effect = {"state": fields[1], "map": fields[2], "pawn": fields[3]}
                    if len(fields) == 16:
                        keys = ("total_seconds", "pulse_seconds", "health_before", "health_after", "ceiling", "delay_before",
                                "delay_after", "food_before", "food_after", "stim_before", "stim_after")
                        effect.update(zip(keys, map(_finite, fields[5:])))
                        effect["pulses"] = int(fields[4])
                    data.setdefault("native_guest_regen", {})[fields[3]] = effect
                elif fields[0] == "native-guest-sickness" and len(fields) == 11:
                    keys = ("infect_reads", "infect_writes", "slow_reads", "slow_writes",
                            "guest_sickness", "host_sickness", "guest_before", "guest_after")
                    values = tuple(map(int, fields[3:]))
                    if any(value < 0 for value in values[:4]):
                        raise ValueError("Stock guest sickness counters must be nonnegative")
                    data.setdefault("native_guest_sickness", {})[fields[1]] = {
                        "state": fields[2], **dict(zip(keys, values)),
                    }
                elif fields[0] == "native-guest-sickness-status" and len(fields) == 3:
                    data.setdefault("native_guest_sickness", {})[fields[1]] = {"state": fields[2]}
                elif fields[0] == "native-guest-sickness-fixture" and len(fields) == 5:
                    data["native_guest_sickness_fixture"] = {
                        "map": fields[1], "pawn": fields[2], "amount": int(fields[3]), "state": fields[4],
                    }
                elif fields[0] == "native-guest-revive" and len(fields) == 6:
                    data.setdefault("native_guest_revivals", {})[fields[2]] = {
                        "map": fields[1], "pawn": fields[2], "owner": fields[3], "health": _finite(fields[4]), "maximum": _finite(fields[5]),
                    }
                elif fields[0] == "native-wipe-view" and len(fields) in (13, 14):
                    data["native_wipe_view"] = {"state": fields[1], "id": fields[2], "map": fields[3], "pawn": fields[4],
                                                "owner": fields[5], "deadline": int(fields[6]), "offset": int(fields[7]),
                                                "total": int(fields[8]), "guid": fields[9], "selected": int(fields[10]),
                                                "limit": int(fields[11]), "sequence": int(fields[12])}
                    if len(fields) == 14:
                        data["native_wipe_view"]["screen"] = fields[13]
                elif fields[0] == "native-loot-crate-state":
                    _read_crate_state(data, fields)
                elif (fields[0] == "native-runtime-crate-ended" and len(fields) == 3
                        and data.get("state") == "hosting" and runtime_crate(fields[2])
                        and crate_area(fields[2]) == fields[1] == data.get("map")):
                    data.setdefault(native_loot.RUNTIME_ENDED, {})[fields[2]] = True
                elif (fields[0] == "native-loot-crate-input" and len(fields) in (4, 5)
                      and AUTHORED_CRATES.get(fields[2]) == fields[1] and fields[3] in ("ready", "exhausted")):
                    _store_crate_state(data, *fields[1:])
                elif (fields[0] == "native-resident-crate-unlocked" and len(fields) == 3
                      and data.get("state") == "hosting" and fields[1] == data.get("map")
                      and native_loot.resident_unlock_actor(fields[2], fields[1])):
                    unlocked = data.setdefault(native_loot.CRATE_UNLOCKS, [])
                    if len(unlocked) < 128 and fields[2] not in unlocked:
                        unlocked.append(fields[2])
                elif (fields[0] == "native-resident-unlock-stream-generation" and len(fields) == 3
                      and data.get("state") == "connected" and fields[1] == data.get("map")
                      and (generation := _held_input_sequence(fields[2]))):
                    data[native_loot.UNLOCK_STREAM_GENERATION] = generation
                elif fields[0] == "loot-lockpick" and len(fields) == 9 and data.get("state") == "connected":
                    data.setdefault(native_loot.LOCKPICK_INPUTS, []).append(native_loot.parse_lockpick(fields))
                elif (fields[0] == "native-loot-vehicle-lock" and len(fields) == 4
                      and lockable_container(fields[2], fields[1]) and fields[3] in {"0", "1"}):
                    data.setdefault("native_loot_vehicle_locks", {})[fields[2]] = fields[3] == "1"
                elif (fields[0] == "native-loot-guest-pry" and len(fields) == 5 and data.get("state") == "hosting"
                      and lockable_container(fields[2], fields[1]) and 1 <= (sequence := int(fields[4])) < 2**53):
                    data.setdefault("native_loot_guest_pries", {})[fields[2]] = dict(map=fields[1], pawn=fields[3], sequence=sequence)
                elif (fields[0] == "native-loot-guest-blowtorch-use" and len(fields) == 7 and data.get("state") == "hosting"
                      and lockable_container(fields[2], fields[1]) and valid_guid(fields[4])
                      and 1 <= (before := int(fields[5])) <= 3 and int(fields[6]) == before - 1):
                    data[native_loot.TORCH_RESULT] = dict(map=fields[1], crate=fields[2], pawn=fields[3], guid=fields[4],
                                                         before=before, after=before - 1)
                elif (fields[0] == "native-loot-guest-crowbar-use" and len(fields) == 7 and data.get("state") == "hosting"
                      and lockable_container(fields[2], fields[1]) and valid_guid(fields[4]) and fields[5:] == ["-1", "-1"]):
                    data[native_loot.CROWBAR_RESULT] = dict(map=fields[1], crate=fields[2], pawn=fields[3], guid=fields[4],
                                                           before=-1, after=-1)
                elif (fields[0] == native_loot.CRATE_DIAGNOSTIC and len(fields) == 10
                      and crate_area(fields[2]) == fields[1]):
                    row = {"map": fields[1], "crate": fields[2], "phase": fields[3],
                           "scope": fields[4], "door": fields[5], "box": fields[6],
                           "looted": None if fields[7] == "-" else fields[7] == "1",
                           "collision": _finite(fields[8]), "roll": _finite(fields[9])}
                    data.setdefault(native_loot.CRATE_DIAGNOSTICS, {})[fields[2]] = row
                elif (fields[0] == "native-loot-crate-replenished" and len(fields) == 4
                        and AUTHORED_CRATES.get(fields[2]) == fields[1] and data.get("state") == "hosting"):
                    row = {"map": fields[1], "crate": fields[2], "pawn": fields[3]}
                    data.setdefault("native_replenished_crates", {})[fields[2]] = row
                elif (fields[0] == "native-loot-replenishment-fixture" and len(fields) == 4
                        and AUTHORED_CRATES.get(fields[2]) == fields[1] and data.get("state") == "hosting"
                        and 1 <= (days := int(fields[3])) <= 12):
                    data["native_loot_replenishment_fixture"] = dict(map=fields[1], crate=fields[2], days=days)
                elif fields[0] == "native-loot-crate-interaction" and len(fields) == 6:
                    proof = dict(map=fields[1], crate=fields[2], pawn=fields[3], sequence=int(fields[4]), entry=fields[5])
                    data.setdefault("native_loot_crate_interactions", []).append(proof)
                    if proof["sequence"] > data.get("native_loot_crate_interaction", {}).get("sequence", 0):
                        data["native_loot_crate_interaction"] = proof
                elif (fields[0] == "native-loot-electronic-powered-open" and len(fields) == 5
                      and data.get("state") == "hosting" and fields[1] == data.get("map")
                      and AUTHORED_CRATES.get(fields[2]) == fields[1] and fields[2].startswith("ElectronicLocker_01_BP_C ")
                      and fields[3] == data.get("pawns", {}).get("local", {}).get("name")
                      and 0 < (sequence := int(fields[4])) < 2**53):
                    data.setdefault("native_loot_electronic_powered_opens", {})[fields[2]] = dict(
                        map=fields[1], crate=fields[2], pawn=fields[3], sequence=sequence)
                elif (fields[0] == "native-loot-stock-alarm" and len(fields) == 5
                      and data.get("state") in {"hosting", "connected"} and fields[1] == data.get("map")
                      and AUTHORED_CRATES.get(fields[2]) == fields[1]
                      and fields[2].partition(" ")[0] in {"ElectronicLocker_01_BP_C", "Loot_Machine_01_BP_C"}
                      and all(flag in {"0", "1"} for flag in fields[3:])):
                    data.setdefault("native_loot_stock_alarms", {})[fields[2]] = dict(
                        map=fields[1], lit=fields[3] == "1", audible=fields[4] == "1")
                elif (fields[0] == "native-loot-power-box" and len(fields) == 5
                      and data.get("state") in {"hosting", "connected"} and fields[1] == data.get("map")
                      and AUTHORED_CRATES.get(fields[2]) == fields[1] and fields[2].startswith("PowerBox_Small_BP_C ")
                      and all(flag in {"0", "1"} for flag in fields[3:])):
                    data.setdefault("native_loot_power_boxes", {})[fields[2]] = dict(
                        map=fields[1], powered=fields[3] == "1", audible=fields[4] == "1")
                elif fields[0] == "native-guest-reload-fixture" and len(fields) == 5:
                    data["native_guest_reload_fixture"] = {"map": fields[1], "pawn": fields[2],
                                                           "sequence": int(fields[3]), "stock_wrappers": int(fields[4])}
                elif fields[0] == "native-inventory-view" and len(fields) == 8:
                    data["native_inventory_view"] = {"state": fields[1], "sequence": int(fields[2]),
                                                    "map": fields[3], "pawn": fields[4], "offset": int(fields[5]),
                                                    "total": int(fields[6]), "count": int(fields[7])}
                elif fields == ["native-stash-view-memory", "1"] and data.get("state") == "connected":
                    data[native_stash.MEMORY_VIEW] = True
                elif fields == ["native-stash-view-memory-large", "1"] and data.get("state") == "connected":
                    data[native_stash.LARGE_MEMORY_VIEW] = True
                elif fields[0] == "native-stash-view" and len(fields) in (9, 10, 11):
                    data[native_stash.VIEW] = native_stash.parse_view(fields, data.get("map"), data.get("state"))
                elif fields == ["native-inventory-sort-capability", "1"]:
                    data["native_inventory_sort_capability"] = 1
                elif fields[0] == native_guest_drop_projection.ROW:
                    key = native_guest_drop_projection.KEY
                    if key in data:
                        raise ValueError("Duplicate stock drop projection")
                    data[key] = native_guest_drop_projection.parse(fields, data.get("state"), data.get("map"))
                elif len(fields) == 2 and fields[1] == "1" and fields[0] in (
                    native_guest_stack_drop.BIRTH + "-capability", native_guest_stack_drop.ACTION + "-capability",
                ):
                    area = data.get("map")
                    if data.get("state") == "hosting" and native_guest_drop_record.supported_map(area):
                        if fields[0] == native_guest_stack_drop.BIRTH + "-capability":
                            data[native_guest_drop_record.CAPABILITY] = 1
                        elif area == native_guest_stack_drop.OBSERVATORY:
                            data[native_guest_stack_drop.CAPABILITY] = 1
                elif (fields == ["native-guest-stack-drop-memory", "1"] and data.get("state") == "hosting"
                      and native_guest_drop_record.supported_map(data.get("map"))):
                    data[native_guest_stack_drop.MEMORY_CAPABILITY] = True
                elif fields[0] in (native_guest_stack_drop.ACTION, native_guest_stack_drop.BIRTH):
                    if native_guest_stack_drop.KEY in data:
                        raise ValueError("Duplicate isolated stack drop report")
                    data[native_guest_stack_drop.KEY] = native_guest_stack_drop.parse(fields, data.get("state"), data.get("map"))
                elif (fields == ["native-generic-inventory-drop", "1"] and data.get("state") == "hosting"
                        and native_guest_drop_record.supported_map(data.get("map"))):
                    data[native_guest_drop_record.GENERIC_CAPABILITY] = 1
                elif fields[0] == native_guest_stack_drop.SETTLE:
                    if native_guest_stack_drop.SETTLE_KEY in data:
                        raise ValueError("Duplicate isolated stack drop settlement")
                    data[native_guest_stack_drop.SETTLE_KEY] = native_guest_stack_drop.parse(fields, data.get("state"), data.get("map"))
                elif fields == ["native-host-stack-drop-menu-capability", "1"] and data.get("state") == "hosting":
                    data[native_host_stack_drop.CAPABILITY] = 1
                elif fields[0] in (native_host_stack_drop.SCOPE_ROW, native_host_stack_drop.INTENT_ROW):
                    key = fields[0].replace("-", "_")
                    if key in data:
                        raise ValueError("Duplicate stock host inventory drop report")
                    data[key] = native_host_stack_drop.parse(fields, data.get("state"), data.get("map"))
                elif fields[0] == "native-inventory-sort" and len(fields) == 5:
                    data["native_inventory_sort"] = {"map": fields[1], "pawn": fields[2], "state": fields[3],
                                                     "count": int(fields[4])}
                elif fields == [native_inventory.STORE_EQUIPMENT + "-capability", "1"]:
                    data[native_inventory.STORE_CAPABILITY] = 1
                elif fields[0] == native_inventory.STORE_EQUIPMENT and len(fields) == 7:
                    data[native_inventory.STORE_KEY] = native_inventory.equipment_receipt(fields, data.get("map"))
                elif fields == [native_inventory.UNEQUIP + "-capability", "1"]:
                    data[native_inventory.UNEQUIP_CAPABILITY] = 1
                elif fields == [native_inventory.UNEQUIP + "-worn-capability", "1"]:
                    data[native_inventory.UNEQUIP_WORN_CAPABILITY] = 1
                elif fields[0] == native_inventory.UNEQUIP and len(fields) == 7:
                    data[native_inventory.UNEQUIP_KEY] = native_inventory.unequip_receipt(fields, data.get("map"))
                elif fields == ["native-inventory-split-capability", "1"]:
                    data[native_inventory.SPLIT_CAPABILITY] = 1
                elif (fields[0] == native_inventory.SPLIT and len(fields) == 9 and data.get("map") == fields[1]
                      and valid_guid(fields[3]) and valid_guid(fields[4]) and fields[3] != fields[4]
                      and native_inventory.split_class_path(fields[5])):
                    data[native_inventory.SPLIT_KEY] = dict(
                        map=fields[1], pawn=fields[2], source_guid=fields[3], new_guid=fields[4], class_path=fields[5],
                        quantity_before=int(fields[6]), remaining=int(fields[7]), split=int(fields[8]),
                    )
                elif fields == [native_inventory.TAKE_AMMO + "-capability", "1"]:
                    data[native_inventory.TAKE_AMMO_CAPABILITY] = 1
                elif fields == [native_inventory.TAKE_AMMO + "-preview-capability", "1"]:
                    data[native_inventory.TAKE_AMMO_PREVIEW_CAPABILITY] = 1
                elif fields == [native_inventory.MERGE + "-capability", "1"]:
                    data[native_inventory.MERGE_CAPABILITY] = 1
                elif (fields[0] == native_inventory.MERGE and len(fields) == 9 and data.get("map") == fields[1]
                      and valid_guid(fields[3]) and valid_guid(fields[4]) and fields[3] != fields[4]
                      and native_inventory.split_class_path(fields[5])):
                    before, after, moved = map(int, fields[6:9])
                    if not 0 < before < after < 2**31 or after - before != moved:
                        raise ValueError("Invalid stock stack-merge receipt")
                    data[native_inventory.MERGE_KEY] = dict(map=fields[1], pawn=fields[2], source_guid=fields[3],
                        destination_guid=fields[4], class_path=fields[5], quantity_before=before, quantity_after=after,
                        quantity_moved=moved)
                elif (fields[0] == native_inventory.TAKE_AMMO and len(fields) == 10 and data.get("map") == fields[1]
                      and valid_guid(fields[3]) and valid_guid(fields[4]) and fields[3] != fields[4]
                      and native_inventory.valid_take_ammo_result(fields[9], fields[5], int(fields[6]),
                                                                  reflected=reflected_take_ammo)):
                    data[native_inventory.TAKE_AMMO_KEY] = dict(
                        map=fields[1], pawn=fields[2], source_guid=fields[3], new_guid=fields[4], class_path=fields[5],
                        quantity_before=int(fields[6]), remaining=int(fields[7]), split=int(fields[8]), weapon_class=fields[9],
                    )
                elif fields[0] == native_guest_drop_record.STOCK_ACTION_ROW and len(fields) in (9, 10, 13, 14):
                    data[native_guest_drop_record.STOCK_ACTION_KEY] = native_guest_drop_record.parse_stock_action(fields, data)
                elif (fields[0] == "native-inventory-view-binding" and len(fields) == 2
                      and fields[1] in {"ready", "blocked", "hooks_unavailable", "class_unavailable", "scope_unavailable"}):
                    data["native_inventory_view_binding"] = fields[1]
                elif fields[0] == "native-bag-projection" and len(fields) == 7:
                    data["native_bag_projection"] = {"map": fields[1], "epoch": fields[2], "owner": fields[3],
                                                     "count": int(fields[4]), "requested": int(fields[5]), "status": fields[6]}
                elif fields[0] == "native-bag-projection-interaction" and len(fields) == 6:
                    data["native_bag_projection_interaction"] = {"map": fields[1], "epoch": fields[2], "bag": fields[3],
                                                                 "sequence": int(fields[4]), "entry": fields[5]}
                elif fields[0] == "native-finite-shop-stock-revision" and len(fields) == 4:
                    revision = native_finite_shop.parse_stock_revision(
                        fields, data.get("state"), data.get("map"), resident=data.get(NATIVE_RESIDENT_HOST_STATUS) is True)
                    revisions = data.setdefault(native_finite_shop.STOCK_REVISION, {})
                    if revision["actor"] in revisions:
                        raise ValueError("Duplicate stock merchant revision")
                    revisions[revision["actor"]] = revision["revision"]
                elif fields[0] == "native-finite-shop" and len(fields) == 10:
                    data["native_finite_shop"] = parse_finite_shop_summary(fields)
                elif fields[0] == "native-finite-shop-item" and len(fields) in {11, 12} and "native_finite_shop" in data:
                    data["native_finite_shop"]["offers"].append(parse_finite_shop_item(fields))
                elif fields[0] == "native-shop-view" and len(fields) in {12, 13}:
                    data["native_shop_view"] = native_shop_view.parse_stock_row(fields)
                elif fields[0] == "native-shop-view-request" and len(fields) == 7:
                    data["native_shop_view_request"] = native_shop_view.parse_request_row(fields)
                elif fields[0] in native_dust_cabinet.STATUS_KEYS:
                    key = native_dust_cabinet.STATUS_KEYS[fields[0]]
                    if key in data:
                        raise ValueError("Repeated stock cabinet report")
                    data[key] = native_dust_cabinet.parse(fields, data.get("state"), data.get("map"))
                elif fields[0] == native_savlo_locker.TAG:
                    if native_savlo_locker.KEY in data:
                        raise ValueError("Repeated stock secure locker report")
                    data[native_savlo_locker.KEY] = native_savlo_locker.parse(fields, data.get("state"), data.get("map"))
                elif fields[0] == "native-savlo-locker-diagnostic" and len(fields) == 3 and fields[1] == native_savlo_locker.TRENCH:
                    data["native_savlo_locker_diagnostic"] = fields[2]
                elif fields[0] == native_dead_drop.TAG:
                    if native_dead_drop.KEY in data:
                        raise ValueError("Repeated stock Dead Drop report")
                    data[native_dead_drop.KEY] = native_dead_drop.parse(fields, data.get("state"), data.get("map"))
                elif fields[0] in (native_loose_pickup.QUEST_HEADER, native_loose_pickup.QUEST_ROW):
                    placement_rows.append(fields)
                elif fields[0] == "native-loose-pickup-capability" and len(fields) == 3:
                    data[native_loose_pickup.CAPABILITY] = int(fields[1])
                    data["native_loose_pickup_count"] = int(fields[2])
                elif fields[0] == "native-loose-pickup-view-scope" and len(fields) == 2:
                    generation = int(fields[1])
                    if data.get("state") not in ("connected", "hosting") or not 0 < generation < 2**53:
                        raise ValueError("Invalid loose pickup view scope")
                    data[native_loose_pickup.VIEW_SCOPE] = generation
                elif fields == ["native-mushroom-capability", "1"]:
                    data[native_mushrooms.CAPABILITY] = 1
                elif fields[0] == "native-mushroom-suppression" and len(fields) == 2:
                    data[native_mushrooms.SUPPRESSION] = int(fields[1])
                elif fields[0] == native_mushrooms.ROW:
                    mushroom = native_mushrooms.parse(fields, data.get("state"), data.get("map"))
                    active = data.setdefault(native_mushrooms.KEY, {})
                    if mushroom["id"] in active or len(active) >= native_mushrooms.LIMIT:
                        raise ValueError("Repeated stock mushroom source or oversized patch roster")
                    active[mushroom["id"]] = mushroom
                elif fields[0] == native_critters.ROW:
                    data[native_critters.PROOF] = native_critters.parse(fields, data.get("state"), data.get("map"))
                elif fields[0] == native_mushrooms.CLAIM:
                    data[native_mushrooms.PROOF] = native_mushrooms.parse_claim(fields, data.get("state"), data.get("map"))
                elif fields[0] in (native_flare.ACTION, native_flare.INPUT):
                    key = native_flare.PROOF if fields[0] == native_flare.ACTION else native_flare.INTENT
                    data[key] = native_flare.parse(fields, data.get("state"), data.get("map"))
                elif fields[0] in (native_prop_carry.ACTION, native_prop_carry.FIXTURE, native_prop_carry.BARREL_ROW,
                                   native_prop_carry.PLACED_PROP_ROW, native_prop_carry.HELD_ROW,
                                   native_prop_carry.FILTER_ROW, native_prop_carry.FILTER_READY_ROW,
                                   "native-prop-carry-input", "native-prop-carry-target"):
                    prop = native_prop_carry.parse(fields, data.get("state"), data.get("map"))
                    if fields[0] == "native-prop-carry-input":
                        data.setdefault(native_prop_carry.INPUT, []).append(prop)
                    elif fields[0] == native_prop_carry.FIXTURE:
                        data[native_prop_carry.FIXTURE] = prop
                    elif fields[0] == native_prop_carry.BARREL_ROW:
                        data.setdefault(native_prop_carry.BARRELS, {})[prop["actor"]] = prop
                    elif fields[0] == native_prop_carry.PLACED_PROP_ROW:
                        data.setdefault(native_prop_carry.PLACED_PROPS, {})[prop["actor"]] = prop
                    elif fields[0] == native_prop_carry.HELD_ROW:
                        data.setdefault(native_prop_carry.HELD, {})[prop["lease"]] = prop
                    elif fields[0] == native_prop_carry.FILTER_ROW:
                        data[native_prop_carry.FILTER] = prop
                    elif fields[0] == native_prop_carry.FILTER_READY_ROW:
                        data[native_prop_carry.FILTER_READY] = prop
                    else:
                        key = native_prop_carry.PROOF if fields[0] == native_prop_carry.ACTION else native_prop_carry.TARGET
                        data[key] = prop
                elif fields[0] == native_loose_pickup.ROW:
                    placed = native_loose_pickup.parse(fields, data.get("state"), data.get("map"))
                    data.setdefault(native_loose_pickup.KEY, {})[placed["actor"]] = placed
                elif fields[0] == native_loose_pickup.CLAIM:
                    data[native_loose_pickup.PROOF] = native_loose_pickup.parse_claim(fields, data.get("state"), data.get("map"))
                elif fields[0] == native_loose_pickup.CHECK_ROW and len(fields) == 4:
                    _, area, actor, available = fields
                    if (data.get("state"), data.get("map"), native_loose_pickup.actor_map(actor)) != (
                            "hosting", area, area) or available not in ("0", "1"):
                        raise ValueError("Invalid placed stock pickup availability")
                    data.setdefault(native_loose_pickup.CHECK_KEY, {})[actor] = available == "1"
                elif fields[0] == native_loose_pickup.RESPAWN_HIDDEN_ROW and len(fields) == 3:
                    _, area, actor = fields
                    if (data.get("state"), data.get("map"), native_loose_pickup.actor_map(actor)) != (
                            "hosting", area, area):
                        raise ValueError("Invalid host-only stock pickup respawn")
                    data.setdefault(native_loose_pickup.RESPAWN_HIDDEN, []).append(actor)
                elif fields[0] == "native-authored-pickup" and len(fields) in (6, 7):
                    source, area, actor, item_class, state = fields[1:6]
                    placed = data.setdefault(native_authored_pickup.SOURCES_KEY, {})
                    if (source in placed or native_authored_pickup.SOURCES.get(source) != (area, actor, item_class)
                            or state not in ("available", "claimed")):
                        raise ValueError("Invalid authored pickup status")
                    placed[source] = {"source": source, "map": area, "actor": actor, "class_path": item_class, "state": state}
                    if len(fields) == 7:
                        amount = int(fields[6])
                        if (data.get("state"), data.get("map")) != ("hosting", area) or not (
                                native_authored_pickup.valid_cash_amount(source, amount)):
                            raise ValueError("Invalid authority authored stock cash value")
                        placed[source]["wallet_value"] = amount
                elif fields[0] == "native-authored-pickup-interaction" and len(fields) == 6:
                    source, area, pawn, serial, entry = fields[1:]
                    intents = data.setdefault(native_authored_pickup.INTERACTIONS_KEY, {})
                    if (source in intents or source not in native_authored_pickup.MAP_SOURCES.get(area, ())
                            or not pawn or not 0 < int(serial) < 2**53 or entry not in ("fixture", "stock")):
                        raise ValueError("Invalid authored pickup interaction status")
                    intents[source] = {"source": source, "map": area, "pawn": pawn, "sequence": int(serial), "entry": entry}
                elif fields == ["native-authored-pickup-memory", "1"] and data.get("state") == "hosting":
                    data[native_authored_pickup.MEMORY_CAPABILITY] = True
                elif fields[0] == "native-authored-pickup-claim" and len(fields) in (9, 10):
                    data["native_authored_pickup_claim"] = {"source": fields[1], "map": fields[2], "pawn": fields[3],
                                                            "ok": fields[4] == "1", "applied": fields[5] == "1",
                                                            "status": fields[6], "guid": fields[7], "slot": fields[8]}
                    if len(fields) == 10:
                        if fields[9] not in ("disk", "memory"):
                            raise ValueError("Invalid authored pickup save mode")
                        data["native_authored_pickup_claim"]["memory"] = fields[9] == "memory"
                elif fields[0] == native_authored_pickup.EFFECT_TAG:
                    if native_authored_pickup.EFFECT_KEY in data:
                        raise ValueError("Repeated level pickup effect receipt")
                    data[native_authored_pickup.EFFECT_KEY] = native_authored_pickup.parse_effect(fields, data)
                elif fields[0] == native_authored_pickup.MERGE_TAG:
                    if native_authored_pickup.MERGE_KEY in data:
                        raise ValueError("Repeated authored supply merge report")
                    data[native_authored_pickup.MERGE_KEY] = native_authored_pickup.parse_merge(fields, data)
                elif fields[0] == native_authored_pickup.CASH_TAG:
                    if native_authored_pickup.CASH_KEY in data:
                        raise ValueError("Repeated exact authored cash credit")
                    data[native_authored_pickup.CASH_KEY] = native_authored_pickup.parse_cash(fields, data)
                elif fields[0] == native_authored_pickup.PROTOTYPE_TAG:
                    if native_authored_pickup.PROTOTYPE_KEY in data:
                        raise ValueError("Repeated authored Prototype Drill progress")
                    data[native_authored_pickup.PROTOTYPE_KEY] = native_authored_pickup.parse_prototype(fields, data)
                elif fields[0] == "native-rest-guard" and len(fields) == 4:
                    data["native_rest_guard"] = {"armed": fields[1] == "1", "status": fields[2],
                                               "guest_denials": int(fields[3])}
                elif fields[0] == "native-rest-hook" and len(fields) == 5:
                    data["native_rest_hook"] = {"installed": fields[1] == "1", "armed": fields[2] == "1",
                                               "fresh": fields[3] == "1", "status": fields[4]}
                elif fields[0] == "native-cistern-keypad" and len(fields) == 7:
                    data["native_cistern_keypad"] = {
                        "map": fields[1], "pawn": fields[2], "door": fields[3], "key": int(fields[4]),
                        "locked": fields[5] == "1", "unlocked": fields[6] == "1",
                    }
                elif fields[0] == "native-weather-siren" and len(fields) == 5 and data.get("state") == "hosting":
                    cues = data.setdefault(native_weather_view.KEY, [])
                    if len(cues) < native_weather_view.MAX_SIRENS:
                        cues.append(native_weather_view.parse_siren(fields))
                elif fields[0] == native_storm_ambience.HOST_TAG and data.get("state") == "hosting":
                    if native_storm_ambience.KEY in data:
                        raise ValueError("Repeated stock storm report")
                    data[native_storm_ambience.KEY] = native_storm_ambience.parse_host(fields)
                elif fields[0] == native_storm_ambience.HOST_FOG_TAG and native_storm_ambience.KEY in data:
                    native_storm_ambience.add_fog(data[native_storm_ambience.KEY], fields)
                elif fields[0] == native_storm_ambience.GUEST_TAG and data.get("state") == "connected":
                    if native_storm_ambience.GUEST in data:
                        raise ValueError("Repeated stock storm projection")
                    data[native_storm_ambience.GUEST] = native_storm_ambience.parse_guest(fields)
                elif fields[0] == native_storm_ambience.GUEST_FOG_TAG and native_storm_ambience.GUEST in data:
                    native_storm_ambience.add_fog(data[native_storm_ambience.GUEST], fields, guest=True)
                elif fields[0] == native_storm_ambience.GUARD_TAG and len(fields) == 2 and data.get("state") == "connected":
                    blocked = int(fields[1])
                    if blocked < 1:
                        raise ValueError("Invalid stock storm guard count")
                    data[native_storm_ambience.GUARD] = blocked
                elif fields[0] == native_weather_view.LIGHTNING_TAG and len(fields) == 9 and data.get("state") == "hosting":
                    strikes = data.setdefault(native_weather_view.LIGHTNING, [])
                    if len(strikes) < native_weather_view.MAX_LIGHTNING:
                        strikes.append(native_weather_view.parse_lightning(fields))
                elif fields[0] == native_weather_view.LIGHTNING_PLAYED_TAG and len(fields) == 13 and data.get("state") == "connected":
                    data[native_weather_view.LIGHTNING_PLAYBACK] = native_weather_view.parse_lightning_playback(fields)
                elif fields[0] == native_weather_view.LIGHTNING_FLASH_TAG and len(fields) == 3 and data.get("state") == "connected":
                    if not native_guest_drop_record.valid_id(fields[1]) or len(fields[2]) != 1 or fields[2] not in "012345678":
                        raise ValueError("Invalid resident lightning flash count")
                    data[native_weather_view.LIGHTNING_FLASHES] = {"epoch": fields[1], "active": int(fields[2])}
                elif fields == [native_weather_view.LOCAL_APPLY, "1"] and data.get("state") == "connected":
                    data[native_weather_view.LOCAL_CAPABILITY] = True
                elif fields[0] == "native-world-view" and len(fields) in (21, 27, 32) and fields[1] in ("sample", "applied"):
                    data["native_world_view"] = _parse_world_view(fields, data.get("state"))
                elif fields == ["native-loot-special-memory", "1"] and data.get("state") == "hosting":
                    data[native_loot.SPECIAL_MEMORY_CAPABILITY] = True
                elif fields[0] == "native-loot" and len(fields) in (14, 15, 16, 17):
                    data["native_loot"] = _parse_stock_loot_receipt(fields)
                elif (fields[0] == "native-stock-photo-visit" and len(fields) == 2 and data.get("state") == "hosting"
                      and (visit := _held_input_sequence(fields[1]))):
                    data[native_stock_quest_journal.PHOTO_VISIT] = visit
                elif fields == ["native-resident-stock-inventory-drops", "1"] and data.get("state") in {"hosting", "connected"}:
                    data[native_resident_inventory_drop.CAPABILITY] = True
                elif (fields[0] == native_resident_placed_pickup.RESPAWN_STATUS and len(fields) == 2
                      and data.get("state") == "hosting" and (revision := _held_input_sequence(fields[1]))):
                    data[native_resident_placed_pickup.RESPAWN_REVISION] = revision
                elif fields == ["native-buried-birth-pending", "1"] and data.get("state") == "hosting":
                    data["native_buried_birth_pending"] = True
                elif fields[0] == "native-world-loot-capability" and len(fields) == 2 and fields[1] in {"1", "2"}:
                    data[native_world_loot.CAPABILITY] = int(fields[1])
                elif fields == ["native-world-loot-pickup-presentation", "1"] and data.get("state") in {"hosting", "connected"}:
                    data[native_world_loot.PRESENTATION] = True
                elif fields[0] == native_world_loot.ROW:
                    item = native_world_loot.parse(fields, data.get("state"), data.get("map"))
                    projected = data.setdefault(native_world_loot.KEY, {})
                    if item["id"] in projected:
                        raise ValueError("Duplicate stock world loot actor identity")
                    projected[item["id"]] = item
                elif fields[0] == native_world_loot.PHYSICS_ROW:
                    observed = native_world_loot.parse_physics(fields, data.get("state"), data.get("map"))
                    rows = data.setdefault(native_world_loot.PHYSICS, {})
                    if observed["id"] in rows or len(rows) >= 64:
                        raise ValueError("Duplicate or oversized shared loot physics report")
                    rows[observed["id"]] = observed
                elif fields[0] == native_world_loot.ERROR_ROW:
                    failure = native_world_loot.parse_projection_error(fields, data.get("state"), data.get("map"))
                    errors = data.setdefault(native_world_loot.ERROR_KEY, {})
                    if failure["id"] in errors:
                        raise ValueError("Duplicate stock world loot projection error")
                    errors[failure["id"]] = failure
                elif fields[0] == "native-loot-item" and len(fields) in (3, 4, 13, 14) and "native_loot" in data:
                    loot = data["native_loot"]
                    if len(loot["items"]) >= loot["item_count"]:
                        raise ValueError("Stock container reported more rows than its receipt")
                    loot["items"].append(_parse_stock_loot_item(fields))
                elif fields[0] == "native-loot-cash" and len(fields) == 5 and "native_loot" in data:
                    loot = data["native_loot"]
                    if loot.get("action") != "claim" or "cash" in loot or "merge" in loot:
                        raise ValueError("Stock crate cash proof is out of scope")
                    loot["cash"] = dict(zip(("guid", "amount", "before", "after"),
                                            (fields[1], *map(int, fields[2:]))))
                elif fields[0] == native_loot.STACK_MERGE_TAG:
                    loot = data.get("native_loot", {})
                    if (len(fields) != 6 or loot.get("action") != "claim" or loot.get("status") != "merged"
                            or not loot.get("ok") or not loot.get("invoked") or "merge" in loot or "cash" in loot
                            or data.get("state") != "hosting" or loot.get("map") != data.get("map")):
                        raise ValueError("Stock crate merge proof is out of scope")
                    loot["merge"] = native_loot.parse_stack_merge(fields[1:])
                elif fields[0] == native_inventory_grant.PICKUP_TAG:
                    if (len(fields) == 3 and data.get("state") == "hosting" and native_inventory_grant.PICKUP not in data
                            and valid_guid(fields[1]) and fields[2].startswith("(") and fields[2].endswith(")")
                            and len(fields[2].encode("utf-8")) <= native_inventory_grant.MAX_ITEM_BYTES):
                        data[native_inventory_grant.PICKUP] = {"guid": fields[1], "text": fields[2]}
                elif fields[0] == "native-wipe-inventory" and len(fields) == 8:
                    data["native_wipe_inventory"] = {
                        "map": fields[1], "source": fields[2], "replacement": fields[3],
                        "escrow": None if fields[4] == "-" else fields[4],
                        "kept": int(fields[5]), "dropped": int(fields[6]), "discarded": int(fields[7]),
                    }
                elif fields[0] == "native-wipe-inventory-action" and len(fields) == 9:
                    data["native_wipe_inventory_action"] = {
                        "action": fields[1], "map": fields[2], "pawn": fields[3], "source": fields[4],
                        "replacement": None if fields[5] == "-" else fields[5],
                        "ok": fields[6] == "1", "status": fields[7], "count": int(fields[8]),
                    }
                elif fields == ["native-live-inventory-census", "1"] and data.get("state") == "hosting":
                    data["native_live_inventory_census"] = True
                elif fields[0] == "native-inventory-census" and len(fields) in (6, 7):
                    data["native_inventory_census"] = {
                        "slot": fields[1], "map": fields[2], "total": int(fields[3]), "offset": int(fields[4]),
                        "count": int(fields[5]), "items": [],
                    }
                    if len(fields) == 7:
                        data["native_inventory_census"]["pawn"] = fields[6]
                elif (fields[0] == "native-stash-setting" and len(fields) == 3 and data.get("state") == "hosting"
                        and data.get("map") == fields[1] and fields[2] in {"0", "1"}):
                    data[native_stash.SETTING] = fields[2] == "1"
                elif (fields[0] == "native-stash-site" and len(fields) == 7 and data.get("state") == "hosting"
                        and data.get("map") == fields[1] and valid_guid(fields[2])
                        and native_stash.valid_site(fields[1], fields[3])):
                    sites = data.setdefault(native_stash.SITES, {})
                    if fields[2] in sites:
                        raise ValueError("Duplicate live stash identity")
                    location = list(map(_finite, fields[4:7]))
                    if not native_guest_drop_record.valid_position(location):
                        raise ValueError("Invalid live stash position")
                    sites[fields[2]] = dict(map=fields[1], actor=fields[3], location=location)
                elif fields == ["native-stash-live-census", "1"] and data.get("state") == "hosting":
                    data[native_stash.LIVE_CENSUS] = True
                elif (fields == ["native-stash-census-snapshot", "1"] and data.get("state") == "hosting"
                        and data.get(native_stash.LIVE_CENSUS) is True):
                    data[native_stash.CENSUS_SNAPSHOT] = True
                elif fields == ["native-stash-live-move", "1"] and data.get("state") == "hosting":
                    data[native_stash.LIVE_MOVE] = True
                elif fields == ["native-stash-live-reorder", "1"] and data.get("state") == "hosting":
                    data[native_stash.LIVE_REORDER] = True
                elif fields == ["native-stash-live-split", "1"] and data.get("state") == "hosting":
                    data[native_stash.LIVE_SPLIT] = True
                elif fields == ["native-stash-live-split-merge", "1"] and data.get("state") == "hosting":
                    data[native_stash.LIVE_SPLIT_MERGE] = True
                elif fields[0] == native_stash.CENSUS and len(fields) == 9 and data.get("state") == "hosting":
                    live = fields[3] == "-" and data.get(native_stash.LIVE_CENSUS) is True
                    page_size = (native_stash.SNAPSHOT_PAGE_SIZE if live and data.get(native_stash.CENSUS_SNAPSHOT)
                                 else native_inventory.PAGE_SIZE)
                    if (fields[1] != data.get("map") or not (live or SLOT.fullmatch(fields[3])) or not valid_guid(fields[4])
                            or fields[5] not in {"0", "1"} or not 0 <= int(fields[6]) <= 4096
                            or not 0 <= int(fields[7]) <= 4096 or not 0 <= int(fields[8]) <= page_size):
                        raise ValueError("Invalid stash census")
                    data["native_stash_census"] = dict(map=fields[1], pawn=fields[2], slot=fields[3], site=fields[4],
                        combined=fields[5] == "1", total=int(fields[6]), offset=int(fields[7]), count=int(fields[8]), items=[])
                elif fields[0] == native_stash.MOVE and len(fields) in (10, 11, 12, 14) and data.get("state") == "hosting":
                    live = fields[3] == "-" and data.get(native_stash.LIVE_MOVE) is True
                    reorder = fields[6] == "reorder"
                    split = fields[6] in native_stash.SPLIT_DIRECTIONS
                    anchor = fields[10] if len(fields) == 11 else None
                    merge = dict(guid=fields[11], before=int(fields[12]), after=int(fields[13])) if len(fields) == 14 else None
                    if (fields[1] != data.get("map") or not (live or SLOT.fullmatch(fields[3])) or not valid_guid(fields[4])
                            or not valid_guid(fields[5]) or not (reorder or split or fields[6] in {"deposit", "withdraw"})
                            or fields[7] not in {"0", "1"} or not fields[8].startswith("/Game/")
                            or not 1 <= int(fields[9]) < 2**31 or reorder != (anchor is not None) or split != (len(fields) >= 12)
                            or reorder and (not live or data.get(native_stash.LIVE_REORDER) is not True
                                            or not native_stash.valid_reorder_anchor(fields[5], anchor))
                            or split and (not live or data.get(native_stash.LIVE_SPLIT) is not True
                                          or not 1 <= int(fields[10]) < 2**31 - int(fields[9])
                                          or not valid_guid(fields[11]) or fields[11] == fields[5])
                            or merge is not None and (data.get(native_stash.LIVE_SPLIT_MERGE) is not True
                                or not native_stash.valid_stack_merge(merge, fields[5], int(fields[9])))):
                        raise ValueError("Invalid stash move receipt")
                    data[native_stash.MOVED] = dict(map=fields[1], pawn=fields[2], slot=fields[3], site=fields[4],
                        guid=fields[5], direction=fields[6], combined=fields[7] == "1", class_path=fields[8],
                        quantity=int(fields[9]))
                    if reorder:
                        data[native_stash.MOVED]["before"] = anchor
                    if split:
                        data[native_stash.MOVED]["remaining"] = int(fields[10])
                        if merge is None:
                            data[native_stash.MOVED]["created_guid"] = fields[11]
                        else:
                            data[native_stash.MOVED]["stack_merge"] = merge
                elif fields[0] in {"native-inventory-census-item", "native-stash-census-item"} and len(fields) in (9, 10, 11, 14):
                    key = fields[0].removesuffix("-item").replace("-", "_")
                    if key not in data:
                        raise ValueError("Item report without an inventory census")
                    row = {
                        "guid": fields[1], "source": fields[2], "index": int(fields[3]), "class_path": fields[4],
                        "quantity": int(fields[5]), "stackable": fields[6] == "1",
                        "important": fields[7] == "1", "cannot_keep": fields[8] == "1",
                    }
                    if len(fields) >= 10:
                        if fields[9] not in {"0", "1"}:
                            raise ValueError("Invalid stock inventory drop eligibility")
                        row["droppable"] = fields[9] == "1"
                    if len(fields) >= 11:
                        if key != "native_stash_census" or data[key]["slot"] != "-" or not -2**31 <= int(fields[10]) < 2**31:
                            raise ValueError("Invalid live stash item ammunition")
                        row["ammo"] = int(fields[10])
                    if len(fields) == 14:
                        weight, value, never_drop = _finite(fields[11]), int(fields[12]), fields[13]
                        if weight is None or not 0 <= weight <= 100000 or not -2**31 <= value < 2**31 or never_drop not in {"0", "1"}:
                            raise ValueError("Invalid live stash item display values")
                        row.update(weight=weight, value=value, never_drop=never_drop == "1")
                    data[key]["items"].append(row)
                elif fields[0] == "native-dream-arrival" and len(fields) == 6:
                    data["native_dream_arrival"] = {
                        "destination": fields[1], "actor": fields[2], "location": [_finite(value) for value in fields[3:6]],
                    }
                elif fields[0] == "native-nothing-return" and len(fields) == 8:
                    data["native_nothing_return"] = {
                        "map": fields[1], "installed": fields[2] == "1", "armed": fields[3] == "1",
                        "fresh": fields[4] == "1", "status": fields[5],
                        "pawn": None if fields[6] == "-" else fields[6], "volume": None if fields[7] == "-" else fields[7],
                    }
                elif fields[0] == "native-anomaly-field" and len(fields) in {3, 4}:
                    live, suppressed = map(int, fields[1:3])
                    blocked = int(fields[3]) if len(fields) == 4 else 0
                    if 0 <= live <= 1024 and suppressed >= 0 and blocked >= 0 and data.get("state") in {"hosting", "connected"}:
                        data["native_anomaly_field"] = {"live": live, "suppressed": suppressed, "blocked_triggers": blocked}
                elif fields[0] == "native-placed-anomaly" and len(fields) == 8:
                    placed = data.setdefault("native_placed_anomalies", {})
                    area = data.get("map", "")
                    path, kind, x, y, z, collision, role = fields[1:]
                    # Map-loaded guest actors can have ROLE_None until they enter replication range.
                    if (area.startswith("/Game/Classes/Maps/") and path.startswith(f"{area}.{area.rsplit('/', 1)[-1]}:")
                            and len(path) <= 512 and len(placed) < 1024
                            and kind in {"starburst", "burner", "vortex", "gravity", "electrode", "wandering-teleport", "shadow-sphere", "spinning-ball"}
                            and collision in {"0", "1"} and role in {"0", "1", "3"}):
                        placed[path] = {"kind": kind, "location": [_finite(axis) for axis in (x, y, z)],
                                        "collision": collision == "1", "role": int(role)}
                elif fields[0] == "native-anomaly-cue" and len(fields) in {7, 8, 9, 12, 15} and data.get("state") == "hosting":
                    cues = data.setdefault(native_anomaly_effects.KEY, [])
                    serial, kind, *components = fields[1:]
                    location = [_finite(axis) for axis in components[:3]]
                    scale = _finite(components[3])
                    volume = _finite(components[4]) if len(components) >= 5 else 1
                    origin = components.pop() if len(fields) == 9 else None
                    if origin is not None and (kind not in native_anomaly_effects.PROJECTILE_CUES
                                               or not named_actor(data.get("map"), origin, "Player_FP_C")):
                        continue
                    if kind == native_anomaly_effects.AUTHORED_GRENADE:
                        shape = components[5:]
                        valid_shape = native_anomaly_effects.valid_grenade_media(shape)
                    else:
                        shape = [_finite(axis) for axis in components[5:]]
                        valid_shape = (native_anomaly_effects.valid_glass_shape(shape)
                                       if kind == native_anomaly_effects.GLASS_THREAD else not shape)
                    if (valid_shape and len(cues) < native_anomaly_effects.MAX_CUES and serial.isascii() and serial.isdecimal()
                            and 0 < len(serial) <= 15 and 0 < int(serial) and kind in native_anomaly_effects.KINDS
                            and None not in location and scale is not None and 0 < scale <= 10
                            and volume is not None and 0 <= volume <= 10):
                        cue_id = int(serial)
                        cues.append([cue_id, kind, location, scale, volume, *([shape] if shape else [])])
                        if origin:
                            data.setdefault(native_anomaly_effects.CUE_ORIGINS, {})[cue_id] = origin
                elif fields[0] == "native-wandering-teleport-capture" and len(fields) == 2 and data.get("state") == "hosting":
                    captured = int(fields[1])
                    if captured >= 0:
                        data["native_wandering_teleport_capture"] = captured
                elif fields[0] == "native-anomaly-capture" and len(fields) in {4, 5, 6, 7} and data.get("state") == "hosting":
                    charge, blast, vortex = map(int, fields[1:4])
                    electrode = int(fields[4]) if len(fields) >= 5 else 0
                    canister = int(fields[5]) if len(fields) >= 6 else 0
                    drum = int(fields[6]) if len(fields) == 7 else 0
                    if min(charge, blast, vortex, electrode, canister, drum) >= 0:
                        data["native_starburst_capture"] = {"charge": charge, "blast": blast}
                        data["native_vortex_capture"] = vortex
                        data["native_electrode_capture"] = electrode
                        data["native_canister_capture"] = canister
                        data["native_fuel_drum_capture"] = drum
                elif fields[0] == "native-drum-fire-host" and 2 <= len(fields) <= 2 + native_drum_fire.MAX_FIELDS:
                    if data.get("state") == "hosting" and (frame := native_drum_fire.parse_host(fields[1], fields[2:])):
                        data[native_drum_fire.KEY] = frame
                elif (fields[0] == "native-resident-jammer-state" and len(fields) == 2
                      and data.get("state") == "hosting" and data.get(NATIVE_RESIDENT_HOST_STATUS)
                      and data.get("map") in native_flood_jammer.OBJECTIVES
                      and native_flood_jammer.valid_resident_state(fields[1])):
                    data[native_flood_jammer.RESIDENT_STATE] = fields[1]
                elif (fields[0] == "native-resident-jammer-instance" and len(fields) == 2
                      and data.get("mode") == "client" and data.get(NATIVE_RESIDENT_GUEST_STATUS)
                      and data.get("map") in native_flood_jammer.OBJECTIVES
                      and 0 < len(fields[1]) <= 20 and fields[1].isascii() and fields[1].isdecimal()
                      and 0 < (instance := int(fields[1])) < 2**64):
                    data[native_flood_jammer.RESIDENT_INSTANCE] = instance
                elif (fields[0] == "native-resident-electrodes-roster" and len(fields) == 2
                      and data.get("state") == "hosting" and data.get(NATIVE_RESIDENT_HOST_STATUS)):
                    if (len(fields[1]) <= native_anomaly_effects.MAX_ELECTRODE_ROSTER_BYTES
                            and native_anomaly_effects.valid_electrode_roster(roster := fields[1].split("|"))):
                        data[native_anomaly_effects.ELECTRODE_ROSTER] = roster
                elif (fields[0] == "native-mobile-canisters-roster" and len(fields) == 2
                        and data.get("state") == "hosting" and data.get(NATIVE_RESIDENT_HOST_STATUS)):
                    if (len(fields[1]) <= native_anomaly_effects.MAX_MOBILE_CANISTER_BYTES
                            and native_anomaly_effects.valid_mobile_canisters(roster := fields[1].split("|"))):
                        data[native_anomaly_effects.MOBILE_CANISTERS] = roster
                elif fields[0] == "native-drum-fire-view" and len(fields) == 5 and data.get("state") == "connected":
                    epoch = fields[1]
                    revision, desired, rendered = map(int, fields[2:])
                    limit = native_drum_fire.MAX_FIELDS * native_drum_fire.MAX_PARTICLES
                    if native_drum_fire.valid_id(epoch) and 0 < revision < 2**31 and max(desired, rendered) <= limit and min(desired, rendered) >= 0:
                        data[native_drum_fire.VIEW] = {"epoch": epoch, "revision": revision, "desired": desired, "rendered": rendered}
                elif fields[0] == "native-canister-blocked" and len(fields) == 2 and data.get("state") == "connected":
                    blocked = int(fields[1])
                    if blocked >= 0:
                        data["native_canister_blocked"] = blocked
                elif fields[0] in {"native-fixed-explosive-capture", "native-fixed-explosive-blocked"} and len(fields) == 2:
                    state = "hosting" if fields[0].endswith("capture") else "connected"
                    count = int(fields[1])
                    if data.get("state") == state and count >= 0:
                        data[fields[0].replace("-", "_")] = count
                elif fields[0] == "native-destructible-roster" and len(fields) in {3, 4} and data.get("state") == "hosting":
                    area, roster = fields[1:3]
                    ids = [] if roster == "-" else roster.split("|")
                    if area == data.get("map") and native_destructibles.valid_roster(ids):
                        data[native_destructibles.KEY] = ids
                        if len(fields) == 4 and (retired := native_destructibles.parse_streamed_retirements(fields[3])):
                            data[native_destructibles.RETIRED_KEY] = retired
                elif fields[0] == "native-destructible-view" and len(fields) == 3 and data.get("state") == "connected":
                    if fields[1] == data.get("map"):
                        data["native_destructible_view"] = {"map": fields[1], "epoch": fields[2]}
                elif fields[0] == "native-acid-pool-roster" and len(fields) == 3 and data.get("state") == "hosting":
                    area, roster = fields[1:]
                    states = [] if roster == "-" else roster.split("|")
                    if area == data.get("map") and native_anomaly_effects.valid_acid_pools(states, area):
                        data[native_anomaly_effects.ACID_POOLS] = states
                elif fields[0] == "native-acid-pool-view" and len(fields) == 3 and data.get("state") == "connected":
                    area, epoch = fields[1:]
                    if area == data.get("map") and (epoch == "-" or native_guest_drop_record.valid_id(epoch)):
                        data[native_anomaly_effects.ACID_POOL_VIEW] = {"map": area, "epoch": epoch}
                elif (fields[0] in ("native-fixed-explosive", "native-resident-fixed-explosive")
                        and len(fields) in {6, 7} and data.get("state") in {"hosting", "connected"}):
                    resident_fixed = fields[0] == "native-resident-fixed-explosive"
                    if resident_fixed and (data.get("state") != "hosting" or not data.get(NATIVE_RESIDENT_HOST_STATUS)):
                        continue
                    props = data.setdefault(native_anomaly_effects.FIXED_EXPLOSIVES, {})
                    area = data.get("map", "")
                    path, destroyed, damaged, mesh, health = fields[1:6]
                    burning = fields[6] if len(fields) == 7 else "-"
                    prefix = f"{area}.{area.rsplit('/', 1)[-1]}:PersistentLevel."
                    if path.startswith("@"):
                        path = prefix + path[1:]
                    valid_map = valid_campaign_package(area) if resident_fixed else area.startswith("/Game/Classes/Maps/")
                    valid_mesh = (mesh == "-" or mesh.startswith("/Game/")
                                  or (resident_fixed and asset_name(mesh) is not None))
                    valid_actor = (native_anomaly_effects.fixed_explosive_identity(area, path) if resident_fixed else
                                   path.startswith(prefix) and re.fullmatch(
                                       r"(Prop_Explosive_PowerBox|Explosive_Prop_Master_BP|Z_TestExplosiveObject|Prop_FuelTank|Prop_Standing_FuelTank)_C(?:_[0-9]+)?",
                                       path[len(prefix):]))
                    if (valid_map and valid_actor and len(path) <= 512
                            and len(props) < native_anomaly_effects.MAX_SENSORS
                            and all(bit in {"0", "1"} for bit in (destroyed, damaged))
                            and burning in {"-", "0", "1"} and (destroyed != "1" or burning != "1")
                            and len(mesh) <= 512 and valid_mesh):
                        props[path] = {"destroyed": destroyed == "1", "damaged_mesh": damaged == "1",
                                       "mesh": mesh, "health": _finite(health)}
                        if burning != "-":
                            props[path]["burning"] = burning == "1"
                elif fields[0] == "native-explosive-canister" and len(fields) == 9 and data.get("state") in {"hosting", "connected"}:
                    props = data.setdefault(native_anomaly_effects.CANISTERS, {})
                    area = data.get("map", "")
                    path, mode, lit, changed, health, *coordinates = fields[1:]
                    prefix = f"{area}.{area.rsplit('/', 1)[-1]}:PersistentLevel."
                    if path.startswith("@"):
                        path = prefix + path[1:]
                    if (area.startswith("/Game/Classes/Maps/") and path.startswith(prefix) and len(path) <= 512
                            and len(props) < native_anomaly_effects.MAX_SENSORS
                            and mode in {"0", "1", "2"} and lit in {"0", "1"} and changed in {"0", "1"}
                            and re.fullmatch(r"Prop_(?:PropaneTank_(?:Small|Tall)|FuelDrum|FeulDrum)_C(?:_[0-9]+)?",
                                             path[len(prefix):])):
                        props[path] = {"phase": int(mode), "particles_active": lit == "1", "changed": changed == "1",
                                       "health": _finite(health)}
                        if mode != "2" and None not in (point := [_finite(axis) for axis in coordinates]):
                            props[path]["location"] = point
                elif fields[0] == "native-electrode-phase" and len(fields) == 10 and data.get("state") in {"hosting", "connected"}:
                    phases = data.setdefault(native_anomaly_effects.ELECTRODE_PHASES, [])
                    area = data.get("map", "")
                    path, x, y, z, mode, lit = fields[1:7]
                    location = [_finite(axis) for axis in (x, y, z)]
                    center = [_finite(axis) for axis in fields[7:]]
                    placed = (area.startswith("/Game/Classes/Maps/") and len(path) <= 512
                              and path.startswith(f"{area}.{area.rsplit('/', 1)[-1]}:"))
                    if (len(phases) < native_anomaly_effects.MAX_SENSORS and None not in location + center and lit in {"0", "1"}
                            and (placed or path == "-") and
                            (mode in {"0", "1"} or mode == "2" and placed and data["state"] == "hosting")):
                        phases.append({"path": path if placed else None, "location": location, "phase": int(mode), "center": center,
                                       "particles_active": lit == "1"})
                elif (fields[0] == "native-vortex-sensor" and len(fields) == 14
                      or fields[0] == "native-vortex-placement" and len(fields) == 5):
                    sensors = data.setdefault(native_anomaly_effects.VORTEX_SENSORS, [])
                    area = data.get("map", "")
                    path = fields[1]
                    placement = fields[0] == "native-vortex-placement"
                    coords = [_finite(axis) for axis in fields[2:]]
                    placed = (area.startswith("/Game/Classes/Maps/") and len(path) <= 512
                              and path.startswith(f"{area}.{area.rsplit('/', 1)[-1]}:"))
                    if (len(sensors) < native_anomaly_effects.MAX_SENSORS and None not in coords and
                            (placed or not placement and path == "-")):
                        if placement:
                            sensors.append({"path": path, "relative": coords})
                        else:
                            sensors.append({"path": None if path == "-" else path, "root": coords[:3],
                                            "relative": coords[3:6], "center": coords[6:9], "visual": coords[9:]})
                elif fields[0] == "native-burner-jet" and len(fields) == 6:
                    jets = data.setdefault("native_burner_jets", [])
                    if len(jets) < 64 and all(bit in {"0", "1"} for bit in fields[4:]):
                        jets.append({"location": [_finite(axis) for axis in fields[1:4]], "collision": fields[4] == "1",
                                     "particles_active": fields[5] == "1"})
                elif (fields[0] == "native-angler-colors" and len(fields) == 10
                      and valid_campaign_package(data.get("map")) and data.get("state") in {"hosting", "connected"}):
                    lights = data.setdefault(native_anomaly_effects.ANGLER_COLORS, [])
                    values = [_finite(field) for field in fields[1:]]
                    row = [values[:3], values[3:]]
                    if len(lights) < native_anomaly_effects.MAX_ANGLER_LAMPS and native_anomaly_effects.valid_angler_colors(row):
                        lights.append(row)
                elif (fields[0] == "native-observer-opacity" and len(fields) == 6
                      and data.get("map") == native_anomaly_effects.ANGLER_MAP and data.get("state") in {"hosting", "connected"}):
                    observers = data.setdefault(native_anomaly_effects.OBSERVER_OPACITY, [])
                    values = [_finite(field) for field in fields[1:]]
                    row = [values[:3], *values[3:]]
                    if len(observers) < native_anomaly_effects.MAX_ANGLER_LAMPS and native_anomaly_effects.valid_observer_opacity(row):
                        observers.append(row)
                elif (fields[0] == "native-glass-thread-work" and len(fields) == 6
                      and data.get("state") == "hosting"):
                    batches, peak, micros, deferred, pending = map(int, fields[1:])
                    if 0 < peak <= 8 and 0 <= deferred <= batches <= 100000 and micros >= 0 and pending in {0, 1}:
                        data["native_glass_thread_work"] = {
                            "batches": batches, "peak": peak, "max_us": micros,
                            "deferred_batches": deferred, "pending": bool(pending),
                        }
                elif fields[0] == "native-glass-thread-mesh" and len(fields) == 14:
                    meshes = data.setdefault("native_glass_thread_meshes", [])
                    if len(meshes) < 2048 and fields[4] in {"0", "1"}:
                        meshes.append({"anchor": [_finite(axis) for axis in fields[1:4]], "main": fields[4] == "1",
                                       "location": [_finite(axis) for axis in fields[5:8]],
                                       "rotation": [_finite(axis) for axis in fields[8:11]],
                                       "scale": [_finite(axis) for axis in fields[11:14]]})
                elif fields[0] == "native-anomaly-position" and len(fields) == 6:
                    positions = data.setdefault("native_anomaly_positions", [])
                    if (len(positions) < 1024 and fields[1] in {
                            "starburst", "burner", "vortex", "electrode", "wandering-teleport", "lingering-teleport", "gravity",
                            "pyrogeist", "shadow-sphere", "angler-lamp", "observer", "glass-thread", "spinning-ball",
                        }
                            and fields[5] in {"0", "1"}):
                        positions.append({"kind": fields[1], "location": [_finite(value) for value in fields[2:5]],
                                          "collision": fields[5] == "1"})
                elif fields[0] == "native-kill-volume":
                    if native_kill_volume.KEY in data:
                        raise ValueError("Duplicate CrossRoads KillVolume state")
                    data[native_kill_volume.KEY] = native_kill_volume.parse_state(fields, data.get("state"), data.get("map"))
                elif fields[0] == "native-kill-volume-recovered":
                    recovery = native_kill_volume.parse_recovered(fields, data.get("state"), data.get(native_kill_volume.KEY))
                    recoveries = data.setdefault(native_kill_volume.RECOVERED, {})
                    pawn = recovery["pawn"]
                    if pawn in recoveries or len(recoveries) >= 5 or any(row["sequence"] == recovery["sequence"] for row in recoveries.values()):
                        raise ValueError("Duplicate or excessive CrossRoads KillVolume recovery proof")
                    recoveries[pawn] = recovery
                elif fields[0] == "native-dream-isolation" and len(fields) == 6:
                    data["native_dream_isolation"] = {
                        "state": fields[1], "map": fields[2], "actor": fields[3], "detail": fields[4],
                        "early_requested": fields[5] == "1",
                    }
                elif fields[0] == "native-black-stone" and len(fields) == 9:
                    data["native_black_stone"] = {
                        "map": fields[1], "installed": fields[2] == "1", "armed": fields[3] == "1",
                        "fresh": fields[4] == "1", "status": fields[5], "guid": fields[6],
                        "entry": fields[7], "pawn": fields[8],
                    }
                elif fields[0] == "native-dream-formation" and len(fields) in (3, 5):
                    data["native_dream_formation"] = {"map": fields[1], "adjustments": int(fields[2])}
                    if len(fields) == 5:
                        data["native_dream_formation"].update(enrolled=int(fields[3]), detail=fields[4])
                elif fields[0] == "native-pickup" and len(fields) in (9, 10):
                    data["native_pickup"] = {
                        "state": fields[1], "guid": fields[2], "class_path": fields[3],
                        "ammo": int(fields[4]) if fields[4] != "-" else None, "weight": _finite(fields[5]),
                        "value": int(fields[6]) if fields[6] != "-" else None,
                        "never_drop": fields[7] == "1", "actor": fields[8] if fields[8] != "-" else None,
                    }
                    if len(fields) == 10:
                        data["native_pickup"]["pawn"] = fields[9] if fields[9] != "-" else None
                elif fields[0] == "native-weapon-roundtrip" and len(fields) == 8:
                    data["native_weapon_roundtrip"] = {
                        "state": fields[1], "class_path": fields[2], "payload_type": fields[3], "guid": fields[4],
                        "ammo": int(fields[5]), "item_text_chars": int(fields[6]), "payload_text_chars": int(fields[7]),
                    }
                elif fields[0] == "native-shop-purchase" and len(fields) == 12:
                    data["native_shop_purchase"] = {
                        "state": fields[1], "guid": fields[2], "shop": fields[3], "pawn": fields[4],
                        "offer": fields[5], "price": int(fields[6]), "class_path": fields[7], "ammo": int(fields[8]),
                        "weight": _finite(fields[9]), "value": int(fields[10]), "never_drop": fields[11] == "1",
                    }
                elif fields[0] == "native-damage-canary" and len(fields) == 8:
                    data["native_damage_canary"] = {
                        "slot": fields[1], "guest_before": _finite(fields[2]), "guest_after": _finite(fields[3]),
                        "host_before": _finite(fields[4]), "host_after": _finite(fields[5]),
                        "binding_restored": fields[6] == "1", "sequence": int(fields[7]),
                    }
                elif fields[0] == "native-death-pawn" and len(fields) == 3:
                    data.setdefault("native_dead_flags", {})[fields[1]] = fields[2] == "1"
                elif fields[0] == "native-client-damage" and len(fields) == 8:
                    area, pawn, dead = fields[1:4]
                    deal, direct, die, faults = map(int, fields[4:])
                    if (data.get("state") != "connected" or data.get("map") != area
                            or not pawn.startswith(f"Player_FP_C {area}.") or dead not in {"0", "1"}
                            or min(deal, direct, die, faults) < 0 or "native_client_damage" in data):
                        raise ValueError("Invalid native client damage report")
                    data["native_client_damage"] = {"pawn": pawn, "dead": dead == "1", "blocked": deal + direct,
                                                    "deal": deal, "direct": direct, "die": die, "output_faults": faults}
                elif fields[0] == "native-friendly-fire" and len(fields) == 2:
                    data["native_friendly_fire"] = {"blocked": int(fields[1])}
                elif fields[0] == "native-host-revive" and len(fields) == 2:
                    data["native_host_revived_health"] = _finite(fields[1])
                elif fields[0] == "native-hazard" and len(fields) == 10:
                    data["native_hazard"] = {
                        "state": fields[1], "tank": fields[2], "gas": fields[3], "guest": fields[4],
                        "guest_before": _finite(fields[5]), "guest_health": _finite(fields[6]),
                        "host_before": _finite(fields[7]), "host_health": _finite(fields[8]), "detail": fields[9],
                    }
                elif fields[0] == "native-death" and len(fields) >= 3:
                    data["native_death_hook"] = {
                        "state": fields[1], "sequence": int(fields[2]),
                        "failure": fields[3] if len(fields) >= 4 else "",
                        "backend": fields[4] if len(fields) >= 5 else "overlay",
                        "scope": fields[5] if len(fields) >= 6 and fields[5] else None,
                    }
                elif fields[0] == "native-fall" and len(fields) == 13:
                    fall = {
                        "state": fields[1], "pawn": fields[2], "mode_changes": int(fields[3]), "starts": int(fields[4]),
                        "landings": int(fields[5]), "forwarded": int(fields[6]), "mode": int(fields[7]),
                        "elapsed": _finite(fields[8]), "vertical_speed": _finite(fields[9]),
                        "original_fall_time": _finite(fields[10]), "actor_tick": fields[11] == "1", "reason": fields[12],
                    }
                    data.setdefault("native_fall_members", {})[fall["pawn"]] = fall
                    if "native_fall" not in data:
                        data["native_fall"] = fall
                elif fields[0] == "native-scene" and len(fields) == 18:
                    keys = ("active_map", "saved_level", "entrance", "rest_level", "bed", "instance_seed",
                            "game_seconds", "weather_offset", "ongoing_storm", "artifact_area_count",
                            "temporary_activation_count", "storm_activation_count", "storm_seed",
                            "storm_activated", "storm_class", "status", "message")
                    numeric = {"instance_seed", "game_seconds", "weather_offset", "artifact_area_count",
                               "temporary_activation_count", "storm_activation_count", "storm_seed"}
                    flags = {"ongoing_storm", "storm_activated"}
                    data["native_scene"] = {
                        key: None if value == "-" else _finite(value) if key in numeric
                        else value == "1" if key in flags else value
                        for key, value in zip(keys, fields[1:], strict=True)
                    }
                elif fields[0] == "native-seed" and len(fields) == 8:
                    data["native_seed"] = {
                        "state": fields[1], "source": fields[2], "destination": fields[3], "expected": int(fields[4]),
                        "observed": int(fields[5]) if fields[5] != "-" else None,
                        "stock_stream": int(fields[6]) if fields[6] != "-" else None, "reason": fields[7],
                    }
                elif fields[0] == "native-host-save" and len(fields) in (8, 9):
                    data["native_host_save"] = {
                        "state": fields[1], "slot": fields[2], "map": fields[3], "pawn": fields[4],
                        "seed": int(fields[5]), "backpack_count": int(fields[6]), "equipment_count": int(fields[7]),
                    }
                    if len(fields) == 9 and fields[8] != "-":
                        data["native_host_save"]["eather_remainder"] = _finite(fields[8])
                elif fields[0] == "native-world-flush" and len(fields) == 6:
                    data["native_world_flush"] = {"map": fields[1], "state": fields[2], "antfarm": fields[3],
                                                  "explosives": fields[4], "reason": fields[5]}
                elif fields[0] == "native-guest-save-rebound" and len(fields) == 3:
                    data.setdefault("native_guest_save_rebound", {})[fields[1]] = fields[2]
                elif fields[0] == "native-guest-save-retained-frame" and len(fields) == 6:
                    data.setdefault("native_guest_save_retained_frames", {})[fields[1]] = {
                        "slot": fields[2], "map": fields[3], "pawn": fields[4], "health": _finite(fields[5])}
                elif fields[0] in ("native-guest-save-frame", "native-guest-save-member-frame") and len(fields) == 7:
                    frame = {
                        "state": fields[1], "slot": fields[2], "map": fields[3], "pawn": fields[4],
                        "backpack_count": int(fields[5]), "equipment_count": int(fields[6]),
                    }
                    if fields[0] == "native-guest-save-frame":
                        data["native_guest_save_frame"] = frame
                    else:
                        data.setdefault("native_guest_save_member_frames", {})[frame["pawn"]] = frame
                elif fields == ["native-roster-spawn-capability", "1"]:
                    data["native_roster_spawn_ready"] = True
                elif fields[0] == "native-roster-spawn" and len(fields) == 9 and fields[1] == "restarted":
                    data["native_roster_spawn"] = {
                        "map": fields[2], "connection": fields[3], "controller": fields[4], "pawn": fields[5],
                        "location": [_finite(axis) for axis in fields[6:]],
                    }
                elif fields[0] == "native-roster-state" and len(fields) == 5:
                    roster = data.setdefault("native_roster", {"connections": []})
                    roster.update(state=fields[1], driver=fields[2], count=int(fields[3]), reason=fields[4])
                elif fields[0] == "native-roster" and len(fields) == 6:
                    data.setdefault("native_roster", {"connections": []})["connections"].append({
                        "state": fields[1], "id": fields[2], "connection": fields[3],
                        "controller": None if fields[4] == "-" else fields[4],
                        "pawn": None if fields[5] == "-" else fields[5],
                    })
                elif fields[0] == "native-rule" and len(fields) == 3:
                    data.setdefault("native_rules", {})[fields[1]] = None if fields[2] == "-" else int(fields[2])
                elif fields[0] == "native-reputation" and len(fields) == 3:
                    data.setdefault("native_reputation", {})[fields[1]] = int(fields[2])
                elif fields[0] == native_board_contract.CATALOG:
                    if native_board_contract.CATALOG_KEY in data:
                        raise ValueError("Repeated stock board catalog")
                    data[native_board_contract.CATALOG_KEY] = native_board_contract.parse_catalog(fields)
                elif fields[0] == native_board_contract.COMMAND:
                    if native_board_contract.KEY in data:
                        raise ValueError("Repeated native board result")
                    data[native_board_contract.KEY] = native_board_contract.parse(fields)
                elif fields[0] in ("native-quest-catalog", "native-quest-entry", "native-quest-reward-item"):
                    (board_rows if len(fields) >= 2 and fields[1] == "board" else quest_rows).append(fields)
                elif fields[0] == "native-matrix" or fields[0].startswith("native-matrix-"):
                    matrix_rows.append(fields)
                elif fields[0] == "native-quest" and len(fields) == 7:
                    data["native_quest"] = {
                        "id": fields[1], "state": fields[2], "step": fields[3], "final_step": fields[4],
                        "reward_cash": fields[5], "message": fields[6],
                    }
                elif fields[0] == "native-broker" and len(fields) in (15, 27):
                    data["native_broker"] = {
                        "operation": fields[1], "map": fields[2], "pawn": fields[3], "id": fields[4], "state": fields[5],
                        "step": None if fields[6] == "-" else int(fields[6]), "final_step": int(fields[7]),
                        "cash": int(fields[8]), "xp": int(fields[9]), "manifest_guid": fields[10],
                        "native_cash": int(fields[11]), "native_xp": int(fields[12]), "changed": fields[13] == "1",
                        "consumed_guid": fields[14],
                    }
                    if len(fields) == 27:
                        data["native_broker"].update({
                            key: int(value) for key, value in zip(("native_debt", "topic_epc", "topic_drill_lab",
                                "topic_micro_drill", "freelancer_rep", "fae_rep", "debt_reward", "voucher_rows",
                                "menu_guard_armed", "guarded_ping", "guarded_menu", "guarded_gameplay"),
                                fields[15:], strict=True)
                        })
                elif fields[0] == "native-wire-quest" and len(fields) == 18:
                    data["native_wire_quest"] = dict(zip(("operation", "map", "pawn", "board", "id", "state"), fields[1:7]))
                    data["native_wire_quest"].update(
                        step=None if fields[7] == "-" else int(fields[7]), final_step=int(fields[8]),
                        cash_reward=int(fields[9]), xp_reward=int(fields[10]), commune_base_reward=int(fields[11]),
                        changed=fields[12] == "1", native_cash=int(fields[13]), native_xp=int(fields[14]),
                        native_commune_rep=int(fields[15]), objective_guid=fields[16], objective_owner=fields[17],
                    )
                elif fields[0] == "native-wire-quest-redemption" and len(fields) == 13:
                    data["native_wire_quest_redemption"] = dict(zip(("map", "pawn", "board", "id", "weapon_guid"), fields[1:6]))
                    data["native_wire_quest_redemption"].update(zip(
                        ("ammo_units", "native_cash", "native_xp", "rep_before", "rep_after"), map(int, fields[6:11])))
                    data["native_wire_quest_redemption"].update(objective_guid=fields[11], objective_owner=fields[12])
                elif fields[0] in ("native-wire-reward", "native-meet-broker-reward") and len(fields) == 9:
                    reward = "native_wire_quest_reward" if fields[0] == "native-wire-reward" else "native_meet_broker_reward"
                    data[reward] = dict(zip(
                        ("state", "map", "pawn", "slot", "weapon_guid", "ammo_guid"), fields[1:7]))
                    data[reward].update(weapon_mag=int(fields[7]), ammo_units=int(fields[8]))
                elif fields[0] == "native-broker-position" and len(fields) == 8:
                    data["native_broker_position"] = {"map": fields[1], "pawn": fields[2], "target": fields[3],
                                                     "point": fields[4], "location": [_finite(axis) for axis in fields[5:]]}
                elif fields[0] == "native-shop" and len(fields) == 9:
                    data.setdefault("native_shops", []).append({
                        "id": fields[1], "actor": fields[2], "location": [_finite(v) for v in fields[3:6]],
                        "cash": _finite(fields[6]), "state": fields[7], "message": fields[8],
                    })
                elif fields[0] == "native-offer" and len(fields) == 8:
                    data.setdefault("native_offers", []).append({
                        "shop": fields[1], "bucket": fields[2], "index": int(fields[3]), "asset": fields[4],
                        "id": None if fields[5] == "-" else fields[5],
                        "ammo": _finite(fields[6]), "value": _finite(fields[7]),
                    })
                elif fields[0] == "wallet" and len(fields) == 2:
                    data["native_wallet"] = None if fields[1] == "-" else int(fields[1])
                elif fields == ["campaign-escaped", "1"] and data.get("state") == "hosting":
                    data[native_wallet.ESCAPE_STATUS] = True
                elif fields[0] == "campaign-debt" and len(fields) == 2 and data.get("state") == "hosting":
                    debt = int(fields[1])
                    if native_wallet.MIN_CASH <= debt <= native_wallet.MAX_CASH:
                        data[native_wallet.DEBT_STATUS] = debt
                elif fields[0] == native_stock_reputation.STATUS and len(fields) == 3 and data.get("state") == "hosting":
                    if reputation := native_stock_reputation.parse_status(*fields[1:]):
                        data[native_stock_reputation.STATUS] = reputation
                elif fields[0] == "wallet-guest-change" and len(fields) == 5 and data.get("state") == "connected":
                    data[native_wallet.CHANGE] = native_wallet.parse_change(fields)
                elif fields[0] == "vitals" and len(fields) == 6:
                    data["native_vitals_probe"] = {
                        "mode": fields[1], "host_health": _finite(fields[2]), "guest_health": _finite(fields[3]),
                        "host_uses_game_slot": fields[4] == "1", "shared_save": fields[5] == "1",
                    }
                elif fields[0] == "loot" and len(fields) == 6:
                    data["loot_actors"].append({
                        "id": None if fields[1] == "-" else fields[1],
                        "location": [_finite(axis) for axis in fields[2:5]], "name": fields[5],
                    })
                elif (fields[0] == "native-zone-loading-cover" and len(fields) == 2
                      and valid_campaign_package(fields[1])):
                    data["native_zone_loading_cover"] = fields[1]
                elif fields == ["native-zone-loading-support", "1"]:
                    data["native_zone_loading_support"] = True
                elif (fields[0] == "native-zone-loading-cue" and len(fields) == 4
                      and valid_campaign_package(fields[1]) and fields[2] in ("host", "guest")
                      and fields[3] in ("0", "1")):
                    data["native_zone_loading_cue"] = {"destination": fields[1], "seat": fields[2],
                                                       "dispatched": fields[3] == "1"}
                elif fields[0] == "native-replication-rate" and len(fields) == 4 and data.get("state") == "hosting":
                    before, effective = _finite(fields[2]), _finite(fields[3])
                    if fields[1].startswith("Player_FP_C ") and 0 < effective <= before <= 1000:
                        data.setdefault("native_replication_rates", {})[fields[1]] = {"stock_hz": before, "cap_hz": effective}
                elif fields[0] == "pawn" and len(fields) in (8, 9):
                    data["pawns"][fields[1]] = {"name": fields[2], "health": _finite(fields[3]),
                                               "location": [_finite(axis) for axis in fields[4:7]],
                                               "controller": fields[7],
                                               "max_health": _finite(fields[8]) if len(fields) == 9 else None}
                elif (fields[0] == "native-guest-vitals" and len(fields) in (4, 5, 7, 8, 9)
                      and data.get("state") in ("hosting", "connected") and fields[1].startswith("Player_FP_C ")):
                    vitals = dict(zip(("food", "regen", "stim"), map(_finite, fields[2:5])))
                    for key, value in zip(("fatigue", "intox"), fields[5:7]):
                        if value.isascii() and value.isdecimal() and len(value) <= 3 and int(value) <= 100:
                            vitals[key] = int(value)
                    if len(fields) >= 8 and re.fullmatch(r"-?[0-9]{1,10}", fields[7]):
                        sickness = int(fields[7])
                        if -2**31 <= sickness < 2**31:
                            vitals["sickness"] = sickness
                    if len(fields) == 9 and (rads := _finite(fields[8])) is not None and 0 <= rads <= 1_000_000:
                        vitals["rads"] = rads
                    data.setdefault("native_guest_vitals", {})[fields[1]] = vitals
                elif fields[0] == "native-player-avatar" and len(fields) in (5, 8, 10, 11, 14):
                    area, pawn, status, diagnostic = fields[1:5]
                    if area == data.get("map") and status in ("default_body", "stock_body", "unavailable"):
                        avatar = {"state": status, "diagnostic": diagnostic}
                        if len(fields) >= 8:
                            player_id, body, head = fields[5:8]
                            if (player_id == "-" or native_player_avatar.valid_id(player_id)) and all(
                                    map(native_player_avatar.valid_path, (body, head))):
                                avatar.update(player_id=None if player_id == "-" else int(player_id), body=body, head=head)
                        if len(fields) >= 10:
                            head_roll = _finite(fields[8])
                            meshes = native_player_avatar.weapon_meshes(fields[9])
                            if meshes is not None:
                                avatar.update(head_roll=head_roll, weapon_meshes=meshes)
                        if len(fields) >= 11:
                            appearance = native_player_avatar.character_appearance(fields[10])
                            if appearance is not None:
                                avatar["appearance"] = appearance
                        if len(fields) == 14:
                            clip, height, mode = fields[11:]
                            avatar.update(pose_clip=None if clip == "-" else clip, weapon_socket_height=_finite(height),
                                          animation_mode=int(mode) if mode in ("0", "1", "2") else None)
                        data.setdefault("native_player_avatars", {})[pawn] = avatar
                elif fields[0] == "native-avatar-melee" and len(fields) == 6:
                    pawn, serial, clip, movement, active = fields[1:]
                    movement = _finite(movement)
                    if (pawn.startswith("Player_FP_C ") and re.fullmatch(r"[1-9][0-9]{0,14}", serial)
                            and clip in native_weapon_fire_view.MELEE_CLIPS.values() and active in ("0", "1")
                            and movement is not None and 0 <= movement <= 500):
                        data.setdefault("native_avatar_melee", {})[pawn] = {
                            "serial": int(serial), "clip": clip, "weapon_hand_motion_cm": movement, "active": active == "1"}
                elif fields[0] == "native-avatar-use" and len(fields) in (7, 8, 10, 11):
                    pawn, serial, item, mesh, movement, active = fields[1:7]
                    movement = _finite(movement)
                    if (pawn.startswith("Player_FP_C ") and re.fullmatch(r"[1-9][0-9]{0,14}", serial)
                            and item_class_name(item) and mesh.startswith("StaticMesh ")
                            and asset_name(mesh.removeprefix("StaticMesh "))
                            and active in ("0", "1") and movement is not None and 0 <= movement <= 300):
                        use = {"serial": int(serial), "item": item, "mesh": mesh, "prop_displacement_cm": movement,
                               "active": active == "1"}
                        data.setdefault("native_avatar_use", {})[pawn] = use
                        reach = _finite(fields[7]) if len(fields) >= 8 else None
                        if reach is not None and -100 <= reach <= 100:
                            use["food_forward_of_head_cm"] = reach
                            if len(fields) >= 10:
                                height, angle = map(_finite, fields[8:10])
                                if height is not None and -100 <= height <= 100 and angle is not None and -180 <= angle <= 180:
                                    use.update(food_height_from_head_cm=height, food_head_pitch_deg=angle)
                        if len(fields) == 11 and (size := _finite(fields[10])) is not None and 0 < size <= 1000:
                            use["prop_longest_axis_cm"] = size
                elif fields[0] == "native-avatar-recoil" and len(fields) == 9:
                    pawn, weapon, serial, count, peak, angle, active, restored = fields[1:]
                    peak, angle = _finite(peak), _finite(angle)
                    if (pawn.startswith("Player_FP_C ") and native_weapon_fire_view.stock_weapon_class(weapon)
                            and re.fullmatch(r"[1-9][0-9]{0,14}", serial) and re.fullmatch(r"[1-9][0-9]{0,14}", count)
                            and peak is not None and 0 <= peak <= 53 and angle is not None and 0 <= angle <= 45.1
                            and active in ("0", "1") and restored in ("0", "1")):
                        data.setdefault("native_avatar_recoil", {})[pawn] = {
                            "serial": int(serial), "weapon": weapon, "count": int(count), "kick_cm": peak,
                            "rotation_degrees": angle, "active": active == "1", "restored": restored == "1"}
                elif fields[0] == "native-avatar-cycle" and len(fields) == 8:
                    pawn, weapon, clip, serial, count, motion, active = fields[1:]
                    motion = _finite(motion)
                    if (pawn.startswith("Player_FP_C ") and native_weapon_fire_view.stock_weapon_class(weapon)
                            and native_weapon_fire_view.stock_cycle_clip(clip)
                            and re.fullmatch(r"[1-9][0-9]{0,14}", serial) and re.fullmatch(r"[1-9][0-9]{0,14}", count)
                            and motion is not None and 0 <= motion <= 100 and active in ("0", "1")):
                        data.setdefault("native_avatar_cycle", {})[pawn] = {
                            "serial": int(serial), "weapon": weapon, "clip": clip, "count": int(count),
                            "travel_cm": motion, "active": active == "1"}
                elif (fields[0] == native_footsteps.PLAYER_ROW and len(fields) == 3
                        and (data.get(NATIVE_RESIDENT_HOST_STATUS) or data.get(NATIVE_RESIDENT_GUEST_STATUS))
                        and data.get("state") in {"hosting", "connected"}):
                    player, pawn = fields[1:]
                    players = data.setdefault(native_footsteps.PLAYER_ROWS, {})
                    if (native_player_avatar.valid_id(player) and pawn.startswith("Player_FP_C ")
                            and native_player_avatar.actor_map(pawn) == data.get("map")
                            and len(players) < 17 and pawn not in players and int(player) not in players.values()):
                        players[pawn] = int(player)
                elif (fields[0] == resident_avatar.STATUS_TAG and data.get("state") in {"hosting", "connected"}
                      and (data.get(NATIVE_RESIDENT_HOST_STATUS) or data.get(NATIVE_RESIDENT_GUEST_STATUS))):
                    if look := resident_avatar.parse_local(fields, data.get("map")):
                        data[resident_avatar.LOCAL] = look
                elif fields[0] == native_player_avatar.TAG:
                    player_id, outfit = native_player_avatar.parse(fields, data.get("state"), data.get("map"))
                    outfits = data.setdefault(native_player_avatar.KEY, {})
                    if player_id in outfits or any(row["pawn"] == outfit["pawn"] for row in outfits.values()):
                        raise ValueError("Duplicate authoritative outfit identity")
                    outfits[player_id] = outfit
                elif (fields[0] == "native-avatar-outfits-receipt" and len(fields) == 2
                      and data.get("state") == "connected" and native_player_avatar.REQUEST_ID.fullmatch(fields[1])):
                    data[native_player_avatar.RECEIPT] = fields[1]
                elif (fields[0] == "native-avatar-host-aim-receipt" and len(fields) == 2
                      and data.get("state") == "hosting" and native_player_avatar.REQUEST_ID.fullmatch(fields[1])):
                    data[native_player_avatar.HOST_AIM_RECEIPT] = fields[1]
                elif fields[0] == "native-avatar-lean" and len(fields) == 3:
                    pawn, displayed = fields[1], float(fields[2])
                    if pawn.startswith("Player_FP_C ") and -40 <= displayed <= 40:
                        data.setdefault("native_avatar_lean", {})[pawn] = displayed
                elif (fields[0] == "native-avatar-local-aim" and len(fields) == 2
                      and data.get("state") == "connected" and fields[1] in ("0", "1")):
                    data[native_player_avatar.LOCAL_AIM] = fields[1] == "1"
                elif (fields[0] == "native-avatar-local-lighter" and len(fields) == 2
                      and data.get("state") == "connected" and fields[1] in native_player_avatar.LIGHTER_MODES):
                    data[native_player_avatar.LOCAL_LIGHTER] = fields[1]
                elif (fields[0] == "native-avatar-local-visor" and len(fields) == 2 and fields[1] != "-"
                      and data.get("state") == "connected" and native_player_avatar.valid_path(fields[1])):
                    data[native_player_avatar.LOCAL_VISOR] = fields[1]
                elif (fields[0] in ("native-avatar-visor-source", "native-avatar-visor-view") and len(fields) == 2
                      and data.get("state") in ("hosting", "connected") and native_player_avatar.valid_id(fields[1])):
                    if fields[0] == "native-avatar-visor-view":
                        data.setdefault(native_player_avatar.VISOR_VIEW, []).append(fields[1])
                    elif data["state"] == "hosting":
                        data.setdefault(native_player_avatar.VISOR_SOURCE, []).append(fields[1])
                elif (fields[0] == "player-local-sprint" and len(fields) == 2
                      and data.get("state") == "connected" and fields[1] in ("0", "1")):
                    data["player_local_sprint"] = fields[1] == "1"
            if data.get("schema") == 1 and "state" in data:
                local_input = data.get("player_local_input")
                if local_input and local_input["pawn"] != data["pawns"].get("local", {}).get("name"):
                    del data["player_local_input"]
                station = data.get(native_mosby_station_view.KEY)
                if station and (data.get("state"), data.get("map"), data["pawns"].get("local", {}).get("name")) != (
                        "connected", station["map"], station["pawn"]):
                    del data[native_mosby_station_view.KEY]
                primary = data.get("native_guest_primary_scope", {})
                held_kind = primary.get("kind") in native_smg_hold.HOLD_KINDS
                for name in ("native_guest_held_fire", "native_guest_held_fire_fixture"):
                    held_input = data.get(name)
                    if held_input and (data["state"] != "connected" or not held_kind
                            or data.get("map") != held_input["map"]
                            or any(held_input[field] != primary.get(field) for field in ("map", "pawn", "guid"))):
                        del data[name]
                published = data.pop("native_guest_primary_publication", {})
                if published and data["state"] == "connected":
                    current = {channel: entry for channel, entry in published.items()
                               if entry["map"] == data.get("map")
                               and (channel == "tap" or held_kind)
                               and all(entry[field] == primary.get(field) for field in ("map", "pawn", "guid"))}
                    if current:
                        data["native_guest_primary_publication"] = current
                if marker_frame is not None and not malformed_markers:
                    with contextlib.suppress(ValueError):
                        data[native_downed_markers.KEY] = native_downed_markers.parse(marker_frame, marker_rows, data.get("map"))
                placed = data.get(native_authored_pickup.SOURCES_KEY, {})
                intents = data.get(native_authored_pickup.INTERACTIONS_KEY, {})
                configured = native_authored_pickup.MAP_SOURCES.get(data.get("map"), ())
                if any(source not in configured for source in placed) or intents.keys() - placed.keys():
                    raise ValueError("Authored pickup status does not match the current world")
                if len(configured) == 1:
                    source = configured[0]
                    if source in placed:
                        data["native_authored_pickup"] = placed[source]
                    if source in intents:
                        data["native_authored_pickup_interaction"] = intents[source]
                if npc_barter_frame or npc_barter_items or npc_barter_transfers or npc_barter_preferences or npc_barter_reputation:
                    if (not npc_barter_frame or len(npc_barter_frame) != 10 or data.get("state") != "hosting"
                            or data.get("map") != npc_barter_frame[1]):
                        raise ValueError("Invalid host NPC barter frame")
                    data[native_npc_barter.STOCK] = native_npc_barter.parse(npc_barter_frame, npc_barter_items,
                                                                          npc_barter_transfers, npc_barter_preferences,
                                                                          npc_barter_reputation)
                if dialogue_frame or dialogue_progress or dialogue_lines or dialogue_choices:
                    if not dialogue_frame or len(dialogue_frame) != 6 or data.get("state") != "hosting" or data.get("map") != dialogue_frame[1]:
                        raise ValueError("Stock dialogue frame has no qualified listen world")
                    data["native_dialogue_stock"] = native_dialogue.parse_stock(dialogue_frame, dialogue_lines, dialogue_choices, dialogue_progress)
                if sewer_frame or sewer_rows:
                    if not sewer_frame or (data.get("state"), data.get("map")) != ("hosting", native_sewer_barter.CISTERN):
                        raise ValueError("Sewer Thing trade report has no qualified listen world")
                    key, data_value = native_sewer_barter.parse(sewer_frame, sewer_rows)
                    data[key] = data_value
                if mosby_frame or mosby_reputation:
                    if not mosby_frame:
                        raise ValueError("Missing Stone Maze quest frame")
                    data["native_mosby_readings"] = native_mosby_tape.parse_readings(mosby_frame, mosby_reputation)
                if drill_frame or drill_reputation:
                    if not drill_frame or (data.get("state"), data.get("map"), drill_frame[2]) != (
                        "hosting", SCIENTIST_SHOP, SCIENTIST_SHOP,
                    ):
                        raise ValueError("Prototype Drill proof is outside its authoritative map")
                    data[native_prototype_drill.KEY] = native_prototype_drill.parse_redemption(drill_frame, drill_reputation)
                for key in (*(profile.key for profile in native_mosby_tape.BY_MAP.values()),
                            "native_mosby_readings", "native_mosby_reward"):
                    if key in data and (data.get("state"), data.get("map")) != ("hosting", data[key]["map"]):
                        raise ValueError("Stock tape proof is outside its authoritative map")
                if placement_rows:
                    try:
                        data[native_loose_pickup.QUEST_SOURCES] = native_loose_pickup.parse_quest_census(
                            placement_rows, data.get("state"), data.get("map"))
                    except ValueError:
                        # An incomplete census cannot retire guest placements or invalidate unrelated status.
                        pass
                if quest_rows:
                    try:
                        data["native_quest_catalog"] = parse_quest_catalog(quest_rows, sequence=data.get("sequence"))
                    except ValueError:
                        data["native_quest_catalog_error"] = "invalid_stock_report"
                if board_rows:
                    try:
                        data["native_bounty_offers"] = parse_quest_catalog(board_rows, sequence=data.get("sequence"), board=True)
                    except ValueError:
                        data["native_bounty_board_error"] = "invalid_stock_report"
                if matrix_rows:
                    try:
                        data["native_matrix"] = parse_matrix_report(matrix_rows)
                    except ValueError:
                        data["native_matrix_error"] = "invalid_stock_report"
                if (data.get(NATIVE_RESIDENT_TITLE_STATUS) and
                        (data.get("mode"), data.get("state"), data.get("map"), data.get("remote_clients"),
                         data.get("server_connection"), data.get("save_scope", False)) != ("idle", "ready", MENU, 0, False, None)):
                    raise ValueError("Invalid unowned native title status")
                if cache:
                    self._status_snapshot = data
                return data
        except (OSError, UnicodeError, ValueError) as error:
            if cache:
                self.status_error = f"{fields[0]}: {str(error)[:200]}"
            return None
        return None

    async def wait_for(self, condition, timeout: float = 30, *, interval: float = .15,
                       file_reply: bool = False) -> dict:
        loop = asyncio.get_running_loop()
        deadline = loop.time() + timeout
        while loop.time() < deadline:
            if self.process.poll() is not None:
                raise RuntimeError(f"Staged game exited with code {self.process.returncode}")
            if file_reply:
                try:
                    reply = self._parse_status((self.directory / "command-reply.tsv").read_text(encoding="utf-8"))
                except (OSError, UnicodeError):
                    reply = None
                if reply is not None and condition(reply):
                    return reply
            snapshot = self.snapshot()
            if snapshot is not None and condition(snapshot):
                return snapshot
            await asyncio.sleep(interval)
        raise TimeoutError("The game bridge did not reach the requested state")

    @staticmethod
    def _local_world_view_reply(raw: str, fields: tuple[str, ...]) -> dict:
        rows = [line.split("\t") for line in raw.splitlines()] if len(raw) <= 2048 and raw.endswith("\n") else []
        if not 2 <= len(rows) <= 3 or len(rows[0]) != 4 or rows[0][:2] != ["native-world-view-reply", "1"]:
            raise RuntimeError("The resident world view receipt was malformed")
        _, _, sequence, pawn = rows[0]
        ack = rows[1]
        if len(ack) != 4 or ack[:2] != ["ack", fields[0]]:
            raise RuntimeError("The resident world view receipt did not match the request")
        if ack[2] != "accepted":
            raise RuntimeError(ack[3] or "The resident world view was refused")
        if len(rows) != 3 or len(fields) < 6 or not _held_input_sequence(sequence) or not pawn or len(pawn) > 512:
            raise RuntimeError("The resident world view receipt had no qualified local scope")
        epoch, frame, area, actor = fields[2:6]
        proof = rows[2]
        if len(proof) != 32 or proof[:6] != ["native-world-view", "applied", area, actor, epoch, frame]:
            raise RuntimeError("The resident world view receipt did not verify the requested frame")
        try:
            observed = _parse_world_view(proof, "connected")
        except ValueError as error:
            raise RuntimeError("The resident world view receipt was malformed") from error
        return {"native_world_view": observed, "native_world_view_local_scope": (int(sequence), pawn)}

    def remember_local_world_view(self, game: dict, snapshot: dict) -> dict:
        sequence, pawn = snapshot["native_world_view_local_scope"]
        proof = snapshot["native_world_view"]
        if (self.local_bridge is None or game.get("sequence", 0) > sequence
                or (game.get("state"), game.get("map"), game.get("pawns", {}).get("local", {}).get("name"))
                != ("connected", proof["map"], pawn)):
            raise RuntimeError("The resident world view receipt did not match the current guest")
        self._local_world_view = sequence, pawn, proof
        return {**game, "native_world_view": proof}

    @staticmethod
    def _local_guest_health_reply(raw: str, fields: tuple[str, ...]) -> dict:
        if fields and fields[-1].startswith("vitals:"):
            fields = fields[:-1]
        row = raw[:-1].split("\t") if len(raw) <= 2048 and raw.endswith("\n") and "\n" not in raw[:-1] else []
        if (len(row) < 11 or len(fields) not in (9, 11, 12, 14, 15, 16)
                or row[:3] != [GUEST_HEALTH_REPLY, "1", fields[0]] or "\r" in raw
                or not (sequence := _held_input_sequence(row[3])) or row[4:9] != list(fields[2:7])):
            raise RuntimeError("The resident guest health receipt did not match the request")
        if row[9] != "accepted" or row[10] != GUEST_HEALTH_PROJECTED:
            raise RuntimeError(row[10] or "The resident guest health update was refused")
        if len(row) != len(fields) + 4:
            raise RuntimeError("The resident guest health receipt had incomplete readback")
        proof = {}
        for key, observed, requested in zip(("health", "max_health", *GUEST_VITAL_FIELDS), row[11:], fields[7:]):
            if requested == "-" and observed == "-" and key in GUEST_VITAL_FIELDS:
                continue
            try:
                actual, expected = _finite(observed), _finite(requested)
            except ValueError as error:
                raise RuntimeError("The resident guest health receipt contained a malformed value") from error
            integer = key in ("fatigue", "intox", "sickness")
            if (actual is None or expected is None or abs(actual - expected) > .0001
                    or integer and (not actual.is_integer() or actual != expected)):
                raise RuntimeError("The resident guest health receipt did not verify the stock values")
            proof[key] = int(actual) if integer else actual
        return {GUEST_HEALTH_REPLY: True, "sequence": sequence, "map": row[4], "save_scope": row[7], "pawn": row[8],
                "health": proof.pop("health"), "max_health": proof.pop("max_health"), GUEST_VITALS: proof,
                "ack": {"id": row[2], "result": row[9], "message": row[10]}}

    @staticmethod
    def _with_local_guest_health(game: dict, receipt: dict) -> dict | None:
        pawn = game.get("pawns", {}).get("local", {})
        guard = game.get("native_client_damage", {})
        name = receipt["pawn"]
        if (game.get("sequence", 0) > receipt["sequence"]
                or (game.get("state"), game.get("map"), game.get("save_scope"), pawn.get("name"), guard.get("pawn"))
                != ("connected", receipt["map"], receipt["save_scope"], name, name) or guard.get("dead") is not False):
            return None
        projected_pawn = {**pawn, "health": receipt["health"], "max_health": receipt["max_health"]}
        vitals = game.get(GUEST_VITALS, {})
        return {**game, "pawns": {**game["pawns"], "local": projected_pawn},
                GUEST_VITALS: {**vitals, name: {**vitals.get(name, {}), **receipt[GUEST_VITALS]}}}

    def remember_local_guest_health(self, game: dict, receipt: dict) -> dict:
        updated = self._with_local_guest_health(game, receipt)
        if updated is not None:
            self._local_guest_health = receipt
        return updated if updated is not None else game

    @staticmethod
    def _local_avatar_outfit_reply(raw: str, fields: tuple[str, ...]) -> dict:
        row = raw[:-1].split("\t") if len(raw) <= 2048 and raw.endswith("\n") and "\n" not in raw[:-1] else []
        tag = native_player_avatar.REPLY
        if (len(row) != 10 or len(fields) < 4 or row[:5] != [tag, "1", fields[0], "connected", fields[2]]
                or not 0 < len(row[5]) <= 512 or not (sequence := _held_input_sequence(row[6]))):
            raise RuntimeError("The resident avatar outfit receipt did not match the request")
        _, _, _, _, area, pawn, _, receipt, result, message = row
        if result != "accepted":
            raise RuntimeError(message or "The resident avatar outfit update was refused")
        if receipt != fields[3] or not native_player_avatar.REQUEST_ID.fullmatch(receipt):
            raise RuntimeError("The resident avatar outfit receipt did not verify the requested outfit")
        return {tag: True, "sequence": sequence, "map": area, "pawn": pawn, native_player_avatar.RECEIPT: receipt}

    def remember_local_avatar_receipt(self, game: dict, snapshot: dict, *, hosted: bool = False) -> dict:
        sequence, area, pawn = snapshot["sequence"], snapshot["map"], snapshot["pawn"]
        phase = "hosting" if hosted else "connected"
        key = native_player_avatar.HOST_AIM_RECEIPT if hosted else native_player_avatar.RECEIPT
        if (game.get("sequence", 0) > sequence
                or (game.get("state"), game.get("map"), game.get("pawns", {}).get("local", {}).get("name"))
                != (phase, area, pawn)):
            raise RuntimeError(f"The resident avatar receipt did not match the current {'host' if hosted else 'guest'}")
        receipt = snapshot[key]
        self._local_avatar_receipt = sequence, phase, area, pawn, key, receipt
        return {**game, key: receipt}

    @staticmethod
    def _local_host_control_reply(raw: str, fields: tuple[str, ...]) -> dict:
        row = raw[:-1].split("\t") if len(raw) <= 2048 and raw.endswith("\n") and "\n" not in raw[:-1] else []
        tag = native_player_avatar.HOST_CONTROL_REPLY
        if (len(fields) < 3 or len(row) != 10 or row[:5] != [tag, "1", *fields[:3]] or "\r" in raw
                or not row[5].startswith("Player_FP_C ") or len(row[5]) > 512
                or not (sequence := _held_input_sequence(row[6]))):
            raise RuntimeError("The resident host control receipt did not match the request")
        _, _, nonce, action, area, pawn, _, receipt, result, message = row
        if result != "accepted":
            raise RuntimeError(message or "The resident host control update was refused")
        reply = {tag: True, "state": "hosting", "map": area, "pawn": pawn, "sequence": sequence,
                 "ack": {"id": nonce, "result": result, "message": message}, "local_reply_bytes": len(raw.encode("utf-8"))}
        if action == native_player_avatar.HOST_AIM:
            if len(fields) < 4 or receipt != fields[3] or not native_player_avatar.REQUEST_ID.fullmatch(receipt):
                raise RuntimeError("The resident host aim receipt did not verify the requested pose")
            reply[native_player_avatar.HOST_AIM_RECEIPT] = receipt
        elif receipt != "-":
            raise RuntimeError("The resident guest sprint receipt returned an unexpected readback")
        return reply

    @staticmethod
    def _local_storm_ambience_reply(raw: str, fields: tuple[str, ...]) -> dict:
        rows = [line.split("\t") for line in raw.splitlines()] if len(raw) <= 4096 and raw.endswith("\n") else []
        if (not 2 <= len(rows) <= 4 or len(rows[0]) != 5
                or rows[0][:2] != [native_storm_ambience.REPLY, "1"]):
            raise RuntimeError("The resident storm ambience receipt was malformed")
        _, _, sequence, area, pawn = rows[0]
        ack = rows[1]
        if len(ack) != 4 or ack[:2] != ["ack", fields[0]]:
            raise RuntimeError("The resident storm ambience receipt did not match the request")
        if ack[2] != "accepted":
            raise RuntimeError(ack[3] or "The resident storm ambience was refused")
        if (not 3 <= len(rows) <= 4 or len(fields) < 4 or not _held_input_sequence(sequence)
                or not 0 < len(pawn) <= 512 or rows[2][:3] != [native_storm_ambience.GUEST_TAG, *fields[2:4]]
                or (len(rows) == 4 and rows[3][0] != native_storm_ambience.GUEST_FOG_TAG)):
            raise RuntimeError("The resident storm ambience receipt did not verify the requested visit")
        try:
            proof = native_storm_ambience.parse_guest(rows[2])
            if len(rows) == 4:
                native_storm_ambience.add_fog(proof, rows[3], guest=True)
        except (IndexError, ValueError) as error:
            raise RuntimeError("The resident storm ambience receipt had invalid playback readback") from error
        return {"state": "connected", "map": area, "native_weather_ambience_local_scope": (int(sequence), pawn),
                "ack": {"id": ack[1], "result": ack[2], "message": ack[3]}, native_storm_ambience.GUEST: proof}

    @staticmethod
    def _local_siren_reply(raw: str, fields: tuple[str, ...]) -> dict:
        row = raw[:-1].split("\t") if len(raw) <= 2048 and raw.endswith("\n") and "\n" not in raw[:-1] else []
        tag = native_weather_view.SIREN_REPLY
        if (len(row) != 9 or row[:3] != [tag, "1", fields[0]]
                or len(fields) != 7 or row[5:7] != list(fields[2:4]) or not 0 < len(row[4]) <= 512):
            raise RuntimeError("The siren playback receipt did not match the request")
        _, _, nonce, area, pawn, _, _, result, message = row
        if result != "accepted":
            raise RuntimeError(message or "The stock siren playback was refused")
        return {"state": "connected", "map": area, native_weather_view.SIREN_LOCAL_PAWN: pawn,
                "ack": {"id": nonce, "result": result, "message": message}, "local_reply_bytes": len(raw.encode("utf-8"))}

    @staticmethod
    def _local_guest_clock_reply(raw: str, fields: tuple[str, ...]) -> dict:
        rows = [line.split("\t") for line in raw.splitlines()] if len(raw) <= 2048 and raw.endswith("\n") else []
        if (not rows or len(rows[0]) != 6 or rows[0][:3] != [native_guest_clock.REPLY, "1", fields[0]]
                or not _held_input_sequence(rows[0][3])):
            raise RuntimeError("The resident guest clock receipt did not match the request")
        _, _, nonce, sequence, result, message = rows[0]
        if result != "accepted":
            raise RuntimeError(message or "The resident guest clock update was refused")
        fixture = len(fields) == 6 and fields[1] == native_guest_clock.FIXTURE
        if len(rows) != (3 if fixture else 2) or len(fields) != 6 or len(rows[1]) != 9:
            raise RuntimeError("The resident guest clock receipt was malformed")
        epoch, revision, area, milliseconds = fields[2:]
        row = rows[1]
        if (row[0] != "native-guest-clock" or not 0 < len(row[2]) <= 512
                or (row[1], *row[3:6]) != (area, epoch, revision, milliseconds)
                or row[6] not in ("armed", "projected")):
            raise RuntimeError("The resident guest clock receipt did not verify the requested time")
        try:
            proof = native_guest_clock.parse_report(row)
        except ValueError as error:
            raise RuntimeError("The resident guest clock receipt was malformed") from error
        if not 0 <= proof["calls"] <= 100000 or (proof["calls"] > 0) != (proof["state"] == "projected"):
            raise RuntimeError("The resident guest clock receipt contained invalid readback")
        verified = {"state": "connected", "map": area, "native_guest_clock_snapshot_sequence": int(sequence),
                    "ack": {"id": nonce, "result": result, "message": message}, native_guest_clock.KEY: proof}
        if fixture:
            widget = rows[2]
            if (len(widget) != 4 or widget[0] != "native-guest-clock-widget"
                    or not 0 < len(widget[3].encode("utf-8")) <= 512
                    or any(ord(char) < 32 or ord(char) == 127 for char in widget[3])
                    or widget[1] != widget[2] or not 0 < len(widget[1]) <= 19
                    or not widget[1].isascii() or not widget[1].isdecimal()
                    or not 0 <= (saved_ticks := int(widget[1])) < 2**63
                    or proof["state"] != "projected" or saved_ticks // 10_000 != proof["original_client_milliseconds"]):
                raise RuntimeError("The stock guest clock widget receipt could not be verified")
            verified["native_guest_clock_widget"] = {"text": widget[3], "saved_ticks": saved_ticks}
        return verified

    @staticmethod
    def _local_board_menu_reply(raw: str, fields: tuple[str, ...]) -> dict:
        tag = native_board_contract.MENU_REPLY
        limit = (native_board_contract.MAX_CATALOG_BODY if fields[1] == native_board_contract.CATALOG
                 else native_board_contract.MAX_SETTLEMENT_BODY)
        rows = [line.split("\t") for line in raw[:-1].split("\n")] if len(raw) <= limit and raw.endswith("\n") else []
        if not rows or len(rows[0]) != 7 or rows[0][:3] != [tag, "1", fields[0]]:
            raise LocalCommandReplyUnavailable("The stock board receipt did not match the request")
        _, _, nonce, phase, area, result, message = rows[0]
        if result == "error" and len(rows) == 1:
            raise RuntimeError(message or "The stock board command was refused")
        wallet = None
        if len(fields) == 7 and fields[3] == "recover" and rows[-1][0] == "wallet":
            balance = rows.pop()
            if len(balance) != 2 or not re.fullmatch(r"0|[1-9][0-9]{0,9}", balance[1]) or int(balance[1]) >= 2**31:
                raise LocalCommandReplyUnavailable("The stock board receipt returned an invalid wallet")
            wallet = int(balance[1])
        if result != "accepted" or not 2 <= len(rows) <= 2 + native_board_contract.MAX_INVENTORY_ROWS:
            raise LocalCommandReplyUnavailable("The stock board receipt did not verify the requested menu")
        row = rows[1]
        reply = {"state": phase, "map": area, tag: True, "ack": {"id": nonce, "result": result, "message": message}}
        if (fields[1] in (native_board_contract.COMMAND, native_board_contract.BROKER_COMMAND,
                         native_board_contract.BROKER_OFFER_COMMAND, native_board_contract.DIALOGUE_COMMAND)
                and len(fields) in (7, 10, 11)):
            verb, mode, pawn, board, quest = fields[2:7]
            receipt_mode = "apply" if mode == "recover" else mode
            if native_board_contract.broker_station_discovery(fields[1], verb, mode, quest) and len(row) >= 7:
                quest = row[6]
            if (phase != "hosting" or not native_board_contract.board_matches_map(board, area)
                    or fields[1] == native_board_contract.BROKER_COMMAND and
                    (board != native_broker.STATION or verb != "turnin" or not native_board_contract.quest_id(quest))
                    or fields[1] == native_board_contract.BROKER_OFFER_COMMAND and
                    (verb != "start" or not native_broker.stock_offer(area, board, quest))
                    or fields[1] == native_board_contract.DIALOGUE_COMMAND and verb != "turnin"
                    or row[:7] != [native_board_contract.COMMAND, verb, receipt_mode, area, pawn, board, quest]):
                raise LocalCommandReplyUnavailable("The stock board action receipt did not match the request")
            try:
                proof = native_board_contract.parse(row)
                if len(rows) > 2:
                    proof[native_board_contract.INVENTORY_KEY] = native_board_contract.parse_inventory(rows[2:], proof)
            except ValueError as error:
                raise LocalCommandReplyUnavailable("The stock board action receipt was malformed") from error
            reply[native_board_contract.KEY] = {**proof, "bridge_reply_bytes": len(raw.encode("utf-8"))}
            if wallet is not None:
                reply["native_wallet"] = wallet
            return reply
        if len(rows) != 2:
            raise RuntimeError("A non-settlement board receipt returned an unexpected award")
        if fields[1] == native_board_contract.CATALOG and len(fields) in (4, 5, 6):
            if (phase != "hosting" or not native_board_contract.board_matches_map(fields[3], area)
                    or row[:4] != [fields[1], area, *fields[2:4]]):
                raise RuntimeError("The stock board catalog did not match the current world")
            try:
                reply[native_board_contract.CATALOG_KEY] = native_board_contract.parse_catalog(row)
            except ValueError as error:
                raise RuntimeError("The stock board catalog receipt was malformed") from error
            return reply
        if fields[1] == native_board_contract.MENU_OPEN and len(fields) == 7 and len(row) == 8:
            sequence, expected_area, pawn = fields[2:5]
            board = row[3]
            if (phase in ("hosting", "connected") and expected_area == area
                    and native_board_contract.board_matches_map(board, area) and _held_input_sequence(sequence)
                    and row == ["native-wire-board-stock", area, pawn, board, "-", "visible", sequence, sequence]):
                reply[native_board_contract.MENU_KEY] = {"map": area, "pawn": pawn, "board": board, "quest": "-",
                                                        "state": "visible", "sequence": int(sequence), "open": int(sequence)}
                return reply
        if fields[1] == native_board_contract.MENU_RESULT and len(fields) == 7 and len(row) == 8:
            sequence, expected_area, pawn, quest, state = fields[2:7]
            board, opened = row[3], row[7]
            if (phase in ("hosting", "connected") and expected_area == area
                    and native_board_contract.board_matches_map(board, area) and _held_input_sequence(sequence)
                    and _held_input_sequence(opened) and int(opened) < int(sequence)
                    and native_board_contract.quest_id(quest) and state in ("accepted", "completed", "unavailable")
                    and row == ["native-wire-board-stock", area, pawn, board, quest, state, sequence, opened]):
                reply[native_board_contract.MENU_KEY] = {"map": area, "pawn": pawn, "board": board, "quest": quest,
                                                        "state": state, "sequence": int(sequence), "open": int(opened)}
                return reply
        raise RuntimeError("The stock board receipt did not verify the requested menu")

    def _local_inventory_action_reply(self, raw: str, fields: tuple[str, ...]) -> dict:
        body = raw.removeprefix(native_inventory.ACTION_REPLY_HEADER)
        lines = body.splitlines()
        reflected = len(fields) == 9 and fields[1] == native_inventory.TAKE_AMMO
        status = (self._parse_status(body, cache=False, reflected_take_ammo=reflected)
                  if len(raw) <= 4096 and body.endswith("\n") and len(lines) in (4, 5) else None)
        if (not status or status.get("mode") != "host" or status.get("state") != "hosting"
                or status.get("ack", {}).get("id") != fields[0]):
            raise RuntimeError("The local inventory action receipt did not match the request")
        ack = status["ack"]
        if ack["result"] != "accepted":
            if len(lines) != 4:
                raise RuntimeError("A refused inventory action returned a stock change")
            raise RuntimeError(ack["message"] or f"The game declined the {fields[1]} command")
        key = native_inventory.ACTION_KEYS[fields[1]]
        if (len(fields) < 3 or len(lines) != 5
                or lines[-1].split("\t", 3)[:3] != [fields[1], status["map"], fields[2]]
                or key not in status):
            raise RuntimeError("The local inventory action receipt did not verify the exact stock change")
        status[native_inventory.ACTION_REPLY_BYTES] = len(raw.encode("utf-8"))
        return status

    @staticmethod
    def _local_stock_interaction_reply(raw: str, fields: tuple[str, ...]) -> dict:
        rows = [line.split("\t") for line in raw.splitlines()] if len(raw) <= 16384 and raw.endswith("\n") else []
        if (not rows or len(rows[0]) != 9 or rows[0][:3] != ["native-stock-interaction-reply", "1", fields[0]]
                or len(fields) < 3):
            raise RuntimeError("The stock interaction receipt did not match the request")
        _, _, nonce, phase, area, sequence, pawn, status, message = rows[0]
        projection = fields[1] in (native_stock_switch.PROJECT, native_stock_door.PROJECT, native_loot.LOCKPICK_PROJECT)
        expected_phase = "connected" if projection else "hosting"
        if fields[1] == native_stock_door.DISPATCH:
            target_in_area = native_stock_door.matches_area(fields[2], area)
        elif fields[1] == native_loot.LOCKPICK_PROJECT:
            target_in_area = (5 <= len(fields) <= 7 and fields[2] == area
                              and all(native_loot.resident_unlock_actor(actor, area) for actor in fields[4:]))
        elif fields[1] == native_loot.LOCKPICK_RESIDENT:
            target_in_area = (len(fields) == 12 and fields[6] == area
                              and native_loot.resident_lockpick_actor(fields[2], area, fields[11]))
        elif fields[1] == native_host_dig_live.GUEST_ACTION:
            target_in_area = valid_campaign_package(area) and fields[2].startswith(f"Player_FP_C {area}.")
        elif fields[1] == native_stock_door.PROJECT:
            target_in_area = valid_campaign_package(area) and fields[2] == area and 4 <= len(fields) <= 27
        else:
            # The game thread verifies the exact switch's visible level. A streamed
            # switch's level package can differ from the active visit's world.
            target_in_area = valid_campaign_package(area) and native_stock_switch.actor_package(fields[2]) is not None
            if fields[1] == native_stock_switch.PROJECT:
                target_in_area = target_in_area and len(fields) >= 4 and fields[3] == area
        if (phase != expected_phase or not target_in_area
                or not (local_sequence := _held_input_sequence(sequence)) or not 0 < len(pawn) <= 512):
            raise RuntimeError("The stock interaction receipt did not match the current world")
        if status != "accepted":
            raise RuntimeError(message or "The stock interaction was refused")
        reply = {"state": phase, "map": area, "sequence": local_sequence, native_stock_door.LOCAL_SCOPE: pawn,
                 "ack": {"id": nonce, "result": status, "message": message}}
        if fields[1] == native_loot.LOCKPICK_PROJECT:
            applied = [row[0] for row in rows[1:] if len(row) == 1 and row[0] in fields[4:]]
            if message != "unlocked" or len(set(applied)) != len(rows) - 1:
                raise RuntimeError("The stock lockpick projection contained an invalid actor")
            reply[native_loot.CRATE_UNLOCKS] = applied
            return reply
        if fields[1] == native_loot.LOCKPICK_RESIDENT:
            if len(rows) == 1:
                return reply
            if len(rows) != 2 or fields[11] != "door" or rows[1][:3] != [native_stock_door.TAG, area, fields[2]]:
                raise RuntimeError("The stock lockpick receipt did not verify the requested actor")
            try:
                reply[native_stock_door.KEY] = {fields[2]: native_stock_door.parse(rows[1], phase, area)}
            except ValueError as error:
                raise RuntimeError("The stock lockpick receipt contained an invalid door state") from error
            return reply
        if fields[1] == native_stock_door.DISPATCH:
            if len(rows) == 1 and message not in native_stock_door.SETTLED_ACKS:
                return reply
            if (len(rows) != 2 or message not in native_stock_door.SETTLED_ACKS
                    or rows[1][:3] != [native_stock_door.TAG, area, fields[2]]):
                raise RuntimeError("The stock door receipt did not verify the requested actor")
            try:
                reply[native_stock_door.KEY] = {fields[2]: native_stock_door.parse(rows[1], phase, area)}
            except ValueError as error:
                raise RuntimeError("The stock door receipt contained an invalid state") from error
            return reply
        if fields[1] == native_stock_door.PROJECT:
            try:
                observed = {row[2]: native_stock_door.parse(row, phase, area) for row in rows[1:]}
                if len(observed) != len(rows) - 1:
                    raise ValueError("Repeated projected stock door")
            except (IndexError, ValueError) as error:
                raise RuntimeError("The stock door projection receipt contained an invalid state") from error
            reply[native_stock_door.KEY] = observed
            return reply
        if fields[1] == native_host_dig_live.GUEST_ACTION and len(rows) == 1:
            reply[native_host_dig_live.COMPACT_SCOPE] = fields[2]
            return reply
        if len(rows) != 2 or rows[1][:3] != [native_stock_switch.TAG, area, fields[2]]:
            raise RuntimeError("The stock switch receipt did not verify the requested actor")
        try:
            proof = native_stock_switch.parse(rows[1], phase, area)
        except ValueError as error:
            raise RuntimeError("The stock switch receipt contained an invalid state") from error
        reply[native_stock_switch.KEY] = {fields[2]: proof}
        return reply

    @staticmethod
    def _local_travel_reply(raw: str, fields: tuple[str, ...]) -> dict:
        line = raw[:-1] if len(raw) <= 2048 and raw.endswith("\n") else ""
        row = line.split("\t")
        if (len(row) != 8 or row[:5] != ["native-travel-reply", "1", *fields[:3]]
                or "\n" in line or "\r" in line
                or not (sequence := _held_input_sequence(row[5]))
                or row[6] not in {"accepted", "error"}):
            raise RuntimeError("The local travel receipt did not match the departure request")
        if row[6] == "error":
            raise RuntimeError(row[7] or "The game declined the departure request")
        return {"sequence": sequence, "ack": {"id": row[2], "result": row[6], "message": row[7]}}

    @staticmethod
    def _local_resident_lifecycle_reply(raw: str, fields: tuple[str, ...]) -> dict:
        action = fields[1]
        owner = ("host" if action in _NATIVE_HOST_GUEST_SAVE_ACTIONS
                 or action.startswith(("native-resident-host-", "native-host-save-capture")) else "guest")
        base = f"native-resident-{owner}"
        line = raw[:-1] if len(raw) <= 2048 and raw.endswith("\n") else ""
        row = line.split("\t")
        receipt_error = (LocalCommandReplyUnavailable if action in _NATIVE_RESIDENT_HOST_DEPARTURES
                         or action in ("native-resident-guest-join", "native-resident-guest-return",
                                       "native-guest-bind-exact", "native-guest-save-retain") else RuntimeError)
        if (len(row) != 8 or row[:4] != [f"{base}-reply", "1", *fields[:2]]
                or "\n" in line or "\r" in line or row[5] not in {"accepted", "error"}):
            raise receipt_error(f"The resident {owner} receipt did not match the request")
        if row[5] == "error":
            if (action in {"native-guest-bind-exact", "native-guest-save-retain"}
                    and row[7] == "The native host save receipt was unavailable"):
                raise receipt_error(row[7])
            raise RuntimeError(row[7] or f"The game declined the resident {owner} command")
        scope = None if row[6] == "-" else row[6]
        expected_scope = None if action == f"{base}-release" else fields[2]
        guest_released = owner == "guest" and action == f"{base}-return" and scope is None
        if not (sequence := _held_input_sequence(row[4])) or (scope != expected_scope and not guest_released):
            raise receipt_error(f"The resident {owner} receipt did not match the current scope")
        status = {"sequence": sequence, "save_scope": scope,
                  "ack": {"id": row[2], "result": row[5], "message": row[7]}}
        if action == "native-resident-guest-join":
            status.update(mode="client", state="joining", map=MENU, server_connection=False, remote_clients=0)
        return status

    async def _resident_departure_refusal(self, fields: tuple[str, ...]) -> str | None:
        source_index = 4 if fields[1] == "native-resident-host-dream-travel" else 3
        if len(fields) <= source_index:
            return None
        nonce, scope, source = fields[0], fields[2], fields[source_index]

        def refused_in_source(game):
            ack = game.get("ack", {})
            return (game.get(NATIVE_RESIDENT_HOST_STATUS) is True
                    and (game.get("mode"), game.get("state"), game.get("map"), game.get("save_scope"))
                    == ("host", "hosting", source, scope)
                    and (ack.get("id"), ack.get("result")) == (nonce, "error")
                    and bool(ack.get("message")))

        try:
            status = await self.wait_for(refused_in_source, timeout=.35, interval=.025)
        except (TimeoutError, RuntimeError):
            return None
        return status["ack"]["message"]

    @staticmethod
    def _local_spatial_cue_reply(raw: str, fields: tuple[str, ...]) -> dict:
        lightning = fields[1] == native_weather_view.LIGHTNING_PLAY
        rows = [line.split("\t") for line in raw[:-1].split("\n")] if len(raw) <= 4096 and raw.endswith("\n") else []
        if (len(fields) < 4 or not rows or len(rows[0]) != 10
                or rows[0][:4] != ["native-spatial-cue-reply", "1", *fields[:2]]):
            raise RuntimeError("The spatial cue receipt did not match the request")
        _, _, nonce, _, phase, area, pawn, epoch, status, message = rows[0]
        expected_phase = ({"hosting", "connected"}
                          if fields[1] in {native_voice.COMMAND, native_voice.RESIDENT_PLAY,
                                           native_weapon_fire_view.RESIDENT_PLAY, resident_avatar.PROJECT}
                          else {"connected"})
        if (phase not in expected_phase or not valid_campaign_package(area) or not 0 < len(pawn) <= 512
                or not pawn.startswith("Player_FP_C ") or not native_guest_drop_record.valid_id(epoch)
                or (epoch != fields[2] if lightning else (area, epoch) != fields[2:4])):
            raise RuntimeError("The spatial cue receipt did not match the current world")
        if status != "accepted":
            raise RuntimeError(message or "The game declined the spatial cue")
        reply = {"state": phase, "map": area, "pawn": pawn, "ack": {"id": nonce, "result": status, "message": message},
                 SPATIAL_CUE_RECEIPT_BYTES: len(raw.encode("utf-8"))}
        if lightning and message == "played":
            if len(rows) != 2 or rows[1][:3] != [native_weather_view.LIGHTNING_PLAYED_TAG, epoch, fields[3]]:
                raise RuntimeError("The lightning receipt did not match the requested strike")
            try:
                reply[native_weather_view.LIGHTNING_PLAYBACK] = native_weather_view.parse_lightning_playback(rows[1])
            except ValueError as error:
                raise RuntimeError("The lightning receipt contained an invalid effect record") from error
        elif len(rows) != 1:
            raise RuntimeError("The spatial cue returned an unexpected effect record")
        return reply

    async def command(self, action: str, *arguments: str, timeout: float = 8, update_status: bool = True,
                      catalog_body: bytes | None = None, timing=None, skip_if_busy: bool = False,
                      command_id: str | None = None) -> dict:
        if command_id is not None and (not isinstance(command_id, str)
                                       or not re.fullmatch(r"[0-9a-f]{32}", command_id)
                                       or command_id == "0" * 32):
            raise LocalCommandInvalidPayload("Invalid game bridge command ID")
        fields = (command_id or uuid.uuid4().hex, action, *arguments)
        if timing is not None:
            timing["bridge_ticket"] = fields[0]
        first_adopt_payload = 7
        if action == native_crate_outcome.ADOPT and self.resident_host_native_status:
            first_metadata = 7 if len(fields) > 6 and fields[6].startswith("lid=") else 6
            first_adopt_payload = first_metadata + 2
            if len(fields) > first_metadata and fields[first_metadata].startswith(native_crate_outcome.JUNK_FIELD):
                first_adopt_payload += 1
        long_fields = (range(first_adopt_payload, len(fields), 3)
                       if action == native_crate_outcome.ADOPT and self.local_bridge is not None else
                       (5, 6) if action == native_board_contract.MENU_OPEN else
                       (5,) if action == native_inventory_grant.APPLY and self.local_bridge is not None else
                       (16, 20) if action == native_guest_weapon.RELOAD_PROJECT and self.local_bridge is not None else
                       (11,) if action in (native_resident_placed_pickup.VIEW, native_resident_inventory_drop.COMMAND)
                       and self.local_bridge is not None else
                       (10 if self.resident_guest_native_status and action == native_world_loot.PRESENT_CLAIM else 9,)
                       if action in (native_world_loot.PRESENT_CLAIM, native_loose_pickup.PRESENT_CLAIM)
                       and self.local_bridge is not None else
                       (12,) if action == native_shop_view.PROJECT_ITEM and self.local_bridge is not None else
                       (9, 10) if action in (native_board_contract.COMMAND, native_board_contract.BROKER_COMMAND,
                                             native_board_contract.BROKER_OFFER_COMMAND, native_board_contract.DIALOGUE_COMMAND)
                       and self.local_bridge is not None else
                       (10,) if action == native_board_contract.COMMAND else ())
        def field_limit(index):
            if self.local_bridge is not None:
                if index == 4 and action in native_inventory_layout.LOCAL_COMMANDS:
                    return native_inventory_layout.MAX_STASH_BYTES
                if index == 4 and action == native_stock_quest_journal.DIALOGUE:
                    return native_stock_quest_journal.MAX_NOTE_REPORT
                if index == 6:
                    combat_action = action.removesuffix(native_resident_combat.RECOVER_SUFFIX)
                    if combat_action == native_resident_combat.RELOAD:
                        return native_resident_combat.MAX_RELOAD_BODY
                    if combat_action == native_resident_combat.MELEE:
                        return native_resident_combat.MAX_MELEE_BODY
            if index == 4 and action in native_resident_consumable.LOCAL_COMMANDS and self.local_bridge is not None:
                return native_resident_consumable.MAX_CONTAINER_BODY
            if index == 7 and action == native_destructibles.RESIDENT_COMMAND:
                return native_destructibles.MAX_ROSTER_BYTES
            if index == 7 and action == native_exit_walls.PROJECT:
                return native_exit_walls.MAX_PAYLOAD
            if index == 7 and action == native_anomaly_effects.RESIDENT_ACID:
                return native_anomaly_effects.MAX_ACID_ROSTER_BYTES
            if index == 7 and action == native_anomaly_effects.RESIDENT_FIXED:
                return native_anomaly_effects.MAX_FIXED_ROSTER_BYTES
            if index == 7 and action == native_drum_fire.RESIDENT:
                return native_drum_fire.MAX_RESIDENT_BYTES
            if index == 7 and action == native_anomaly_effects.RESIDENT_ANGLER:
                return native_anomaly_effects.MAX_ANGLER_BODY
            if index == 7 and action == native_anomaly_effects.RESIDENT_ELECTRODES:
                return native_anomaly_effects.MAX_ELECTRODE_ROSTER_BYTES
            if index == 7 and action == native_anomaly_effects.RESIDENT_MOBILE_CANISTERS:
                return native_anomaly_effects.MAX_MOBILE_CANISTER_BYTES
            return 8192 if index in long_fields else 1024

        if any(len(value) > field_limit(index) or "\t" in value or "\r" in value or "\n" in value
               for index, value in enumerate(fields)):
            raise LocalCommandInvalidPayload("Invalid game bridge command value")
        request = "\t".join(fields) + "\n"
        header = request.encode("utf-8")
        barter_view = action in (native_resident_barter_guest.PAINT, native_resident_barter_guest.SETTLE,
                                native_resident_sewer.SETTLE)
        if barter_view:
            body_limit = native_resident_sewer.MAX_BODY if action == native_resident_sewer.SETTLE else native_resident_barter_guest.MAX_BODY
            if (self.local_bridge is None or not isinstance(catalog_body, bytes)
                    or not 0 < len(catalog_body) <= body_limit
                    or len(header) > min(1536, native_resident_barter_guest.MAX_HEADER)
                    or not catalog_body.endswith(b"\n") or b"\x00" in catalog_body or b"\r" in catalog_body):
                raise ValueError("Invalid resident NPC barter view payload")
            limits = None
        elif action in native_resident_bags.BODY_COMMANDS:
            if (self.local_bridge is None or not isinstance(catalog_body, bytes) or len(header) > 1536
                    or not 0 < len(catalog_body) <= (20 * 1024 if action == native_resident_bags.FRAME
                                                     else native_resident_bags.BAG_BODY_LIMIT)
                    or not catalog_body.endswith(b"\n") or b"\x00" in catalog_body or b"\r" in catalog_body):
                raise ValueError("Invalid resident bone bag payload")
            limits = None
        elif action == MATRIX_STOCK:
            has_snapshot = len(arguments) == 6 and arguments[3] in MATRIX_BODY_OPERATIONS
            if (self.local_bridge is None or len(arguments) != 6 or len(header) > 1536
                    or has_snapshot != (catalog_body is not None)
                    or has_snapshot and (not isinstance(catalog_body, bytes) or not 0 < len(catalog_body) <= MATRIX_BODY_LIMIT
                                         or not catalog_body.endswith(b"\n") or b"\x00" in catalog_body or b"\r" in catalog_body)):
                raise ValueError("Invalid resident Matrix stock command")
            limits = None
        elif action == native_stock_reputation.PROJECT:
            if self.local_bridge is None:
                raise RuntimeError("Native reputation requires the resident in-memory bridge")
            limits = 1536, native_stock_reputation.MAX_BODY
        elif action == resident_avatar.PROJECT:
            if self.local_bridge is None:
                raise RuntimeError("Native avatar projection requires the resident in-memory bridge")
            limits = 1536, resident_avatar.BODY_LIMIT
        elif action == native_stash.RENDER_MEMORY:
            if self.local_bridge is None:
                raise ValueError("Invalid resident stash view payload")
            limits = native_stash.MEMORY_VIEW_HEADER_MAX_BYTES, native_stash.resident_ticket_body_limit(self.local_bridge)
        elif action == native_shop_view.RENDER_STOCK:
            limits = native_shop_view.CATALOG_HEADER_MAX_BYTES, native_shop_view.CATALOG_BODY_MAX_BYTES
        else:
            limits = None
        if limits:
            max_header, max_body = limits
            if (not isinstance(catalog_body, bytes) or len(header) > max_header or len(catalog_body) > max_body
                    or catalog_body and (not catalog_body.endswith(b"\n") or not _GUEST_UI_BYTES.fullmatch(catalog_body))):
                raise ValueError("Invalid resident stash view payload" if action == native_stash.RENDER_MEMORY
                                 else "Invalid stock merchant catalog")
        elif action == native_stock_quest_journal.PROJECT:
            if (self.local_bridge is None or len(arguments) != 7
                    or len(header) > native_stock_quest_journal.PROJECT_HEADER_LIMIT
                    or (arguments[2] == "body") != (catalog_body is not None)
                    or catalog_body is not None and not native_stock_quest_journal.valid_body(catalog_body)):
                raise LocalCommandInvalidPayload("Invalid native quest journal command")
        elif action == native_destructibles.RESIDENT_COMMAND and catalog_body is not None:
            if (self.local_bridge is None or len(arguments) != 6 or arguments[-1] != "@"
                    or not isinstance(catalog_body, bytes) or not 0 < len(catalog_body) <= native_destructibles.MAX_BODY_BYTES
                    or catalog_body.count(b"\n") not in (2, 3) or not catalog_body.endswith(b"\n")
                    or not _GUEST_UI_BYTES.fullmatch(catalog_body)):
                raise ValueError("Invalid resident breakable roster body")
        elif action == native_board_contract.MENU_OPEN and catalog_body is not None:
            if (self.local_bridge is None or len(arguments) != 5 or arguments[3:] != ("@", "@")
                    or not native_board_contract.valid_catalog_body(catalog_body)):
                raise ValueError("Invalid native bounty board catalog body")
        elif catalog_body is not None and not barter_view and action not in native_resident_bags.BODY_COMMANDS and action != MATRIX_STOCK:
            raise ValueError("This command does not accept a catalog body")
        if self.local_bridge is None:
            if action == native_weapon_fire_view.RESIDENT_PLAY:
                raise RuntimeError("Native weapon cues require the in-memory bridge")
            if action == native_destructibles.RESIDENT_COMMAND:
                raise RuntimeError("Resident destructibles require the in-memory bridge")
            if action in (native_exit_walls.PROJECT, native_anomaly_effects.RESIDENT_ACID, native_anomaly_effects.RESIDENT_FIXED,
                          native_anomaly_effects.RESIDENT_MOBILE_CANISTERS, native_anomaly_effects.RESIDENT_STOCK_EXPLOSION,
                          native_anomaly_effects.RESIDENT_ELECTRODES, native_anomaly_effects.RESIDENT_ANGLER,
                          native_flood_jammer.RESIDENT):
                raise RuntimeError("Resident world rosters require the in-memory bridge")
            if action == native_drum_fire.RESIDENT:
                raise RuntimeError("Resident ground fire requires the in-memory bridge")
            if action == native_guest_weapon.RELOAD_PROJECT:
                raise RuntimeError("Native reload projection requires the resident in-memory bridge")
            if action == native_damage_feedback.RESIDENT:
                raise RuntimeError("Native hurt feedback requires the resident in-memory bridge")
            if action in native_resident_bags.COMMANDS:
                raise RuntimeError("Native bone bags require the resident in-memory bridge")
            if action in (native_resident_wipe.HOST, native_resident_wipe.GUEST, native_resident_wipe.TRAVEL):
                raise RuntimeError("Native party wipe requires the resident in-memory bridge")
            if action in (*native_inventory_layout.LOCAL_COMMANDS, *native_resident_consumable.LOCAL_COMMANDS,
                          native_resident_passives.ACTION,
                          native_stock_quest_journal.PHOTO, native_stock_quest_journal.DIALOGUE,
                          native_board_contract.DIALOGUE_COMMAND,
                          native_voice.RESIDENT_PLAY, native_pickup_audio.RESIDENT_CASH,
                          *native_flare.LOCAL_COMMANDS,
                          native_mindcore_carry.RESIDENT, native_mindcore_carry.RESIDENT_LEASE,
                          native_resident_tape.AUTHORITY, native_resident_tape.PROJECT, native_resident_tape.NOTICE,
                          native_resident_scientist.ACTION,
                          native_package_handoff_journal.RESIDENT,
                          native_sealed_package.ACTION, native_sealed_package.RECOVER,
                          native_resident_placed_pickup.ACTION, native_resident_placed_pickup.VIEW,
                          native_resident_placed_pickup.RESPAWNS,
                          native_resident_inventory_drop.COMMAND, native_resident_inventory_drop.RELEASE,
                          native_crate_outcome.RECOVER,
                          native_loot.CLAIM_RECOVER,
                          "native-resident-transport-stock", "native-resident-host-scripted-travel",
                          "native-resident-host-dream-travel",
                          MATRIX_TRAVEL,
                          "native-resident-host-rest-travel", "native-resident-green-options", "native-resident-dream-stock",
                          native_shop_view.PROJECT_ITEM, native_rewards.RESIDENT, native_rewards.PROJECT,
                          *native_resident_combat.LOCAL_COMMANDS,
                          *native_resident_barter.ACTIONS, *native_resident_barter_guest.ACTIONS, *native_rest.RESIDENT_ACTIONS,
                          native_resident_party.MARKERS,
                          native_resident_sewer.AUTHORITY, native_resident_sewer.VIEW, native_resident_sewer.SETTLE):
                raise RuntimeError("Native personal inventory updates require the resident in-memory bridge")
            async with self._file_command_lock:
                if refusal := unstarted_refusal():
                    raise LocalCommandNotSubmitted(refusal)
                write_text(self.directory / "command.tsv", request + (catalog_body or b"").decode("ascii"))
                status = await self.wait_for(lambda state: state.get("ack", {}).get("id") == fields[0], timeout,
                                             interval=.025, file_reply=True)
        else:
            payload = header + (catalog_body or b"")
            try:
                if skip_if_busy:
                    raw = await self.local_bridge.command(payload, timeout, skip_if_busy=True, timing=timing)
                elif timing is None:
                    raw = await self.local_bridge.command(payload, timeout)
                else:
                    raw = await self.local_bridge.command(payload, timeout, timing=timing)
                if action in _NATIVE_RESIDENT_HOST_DEPARTURES:
                    return self._local_resident_lifecycle_reply(raw, fields)
            except (LocalCommandReplyUnavailable, TimeoutError):
                # The host also publishes the command result on its status feed. A
                # verified refusal keeps the source visit. Successful departures
                # with a missing reply still require proof of destination arrival.
                if action in _NATIVE_RESIDENT_HOST_DEPARTURES:
                    if refusal := await self._resident_departure_refusal(fields):
                        raise RuntimeError(refusal) from None
                raise
            if action in native_flare.LOCAL_COMMANDS:
                return native_flare.parse_resident_reply(raw, fields)
            if action in native_inventory_layout.LOCAL_COMMANDS:
                return native_inventory_layout.parse_reply(raw, fields)
            if action == "native-resident-transport-stock":
                from .native_resident_transport import parse_reply

                return parse_reply(raw, fields)
            if action == "native-resident-host-rest-travel":
                from .native_resident_transport import parse_rest_reply

                return parse_rest_reply(raw, fields)
            if action == "native-resident-green-options":
                from .native_resident_transport import parse_green_options

                return parse_green_options(raw, fields)
            if action == "native-resident-dream-stock":
                from .native_resident_dream import parse_reply

                return parse_reply(raw, fields)
            if action in native_resident_bags.COMMANDS:
                return native_resident_bags.parse_reply(raw, fields)
            if action == MATRIX_STOCK:
                return parse_matrix_stock_reply(raw, fields)
            if action == "native-map-package" and raw.startswith(NATIVE_MAP_STOCK_REPLY + "\t"):
                return parse_map_stock_reply(raw, fields)
            if action == native_resident_inventory_drop.COMMAND:
                return native_resident_inventory_drop.parse_reply(raw, fields)
            if action in (native_resident_placed_pickup.ACTION, native_resident_placed_pickup.VIEW):
                return native_resident_placed_pickup.parse_reply(raw, fields)
            if action == native_resident_placed_pickup.RESPAWNS:
                return native_resident_placed_pickup.parse_respawns(raw, fields)
            if action in native_resident_consumable.LOCAL_COMMANDS:
                return native_resident_consumable.parse_reply(raw, fields)
            if action == native_resident_passives.ACTION:
                return native_resident_passives.parse_reply(raw, fields)
            if action in native_resident_combat.LOCAL_COMMANDS:
                return native_resident_combat.parse_reply(raw, fields)
            if action == native_ladder.COMMAND:
                return native_ladder.parse_reply(raw, fields)
            if action in native_stock_switch.RESIDENT_COMMANDS and raw.startswith("native-resident-stock-switch-reply\t"):
                return native_stock_switch.parse_resident_reply(raw, fields)
            if (action in _NATIVE_RESIDENT_ACTIONS
                    or ((action in _NATIVE_HOST_GUEST_SAVE_ACTIONS
                         or action in {"native-host-save-capture", "native-host-save-capture-typed"})
                        and raw.startswith("native-resident-host-reply\t"))):
                return self._local_resident_lifecycle_reply(raw, fields)
            if action == "native-guest-reload-input-fixture" and raw.startswith("native-resident-guest-reply\t"):
                return self._local_resident_lifecycle_reply(raw, fields)
            if action in (native_crate_outcome.ADOPT, native_crate_outcome.RECOVER) and self.resident_host_native_status:
                try:
                    return _parse_crate_outcome(raw, fields)
                except (native_crate_outcome.Refused, LocalCommandReplyUnavailable):
                    raise
                except RuntimeError as error:
                    raise LocalCommandReplyUnavailable("Invalid stock crate outcome receipt") from error
            if action in (native_crate_outcome.LOCAL_ROLL, native_crate_outcome.ADOPT):
                return _parse_crate_outcome(raw, fields)
            if action in {"travel", "travel-party"} and raw.startswith("native-travel-reply\t"):
                return self._local_travel_reply(raw, fields)
            if action == native_mindcore_carry.RESIDENT:
                return native_mindcore_carry.parse_resident_reply(raw, fields)
            if action in (native_resident_tape.AUTHORITY, native_resident_tape.PROJECT, native_resident_tape.NOTICE):
                return native_resident_tape.parse_reply(raw, fields)
            if action == native_resident_scientist.ACTION:
                return native_resident_scientist.parse_reply(raw, fields)
            if action == native_package_handoff_journal.RESIDENT:
                return native_package_handoff_journal.parse_reply(raw, fields)
            if action in (native_sealed_package.ACTION, native_sealed_package.RECOVER):
                return native_sealed_package.parse_reply(raw, fields)
            if action in {native_voice.COMMAND, native_voice.RESIDENT_PLAY, native_anomaly_effects.PLAY_CUES,
                          native_pickup_audio.RESIDENT_CASH,
                          native_mindcore_carry.RESIDENT_LEASE,
                          native_weather_view.LIGHTNING_PLAY,
                          native_weapon_fire_view.RESIDENT_PLAY, resident_avatar.PROJECT}:
                if raw.startswith("native-spatial-cue-reply\t"):
                    return self._local_spatial_cue_reply(raw, fields)
            if action == native_stash.RENDER_MEMORY and _GUEST_UI_REPLY in raw:
                raise RuntimeError("The resident stash renderer returned an unexpected body")
            receipt_tag = None
            if action == "native-weapon-play-shots":
                receipt_tag = "weapon-cue-ack"
            elif action in (native_pickup_audio.COMMAND, native_world_loot.RETIRE, native_world_loot.PRESENT_CLAIM,
                            native_world_loot.CANCEL_PREVIEW, native_loose_pickup.PRESENT_CLAIM,
                            native_resident_inventory_drop.RELEASE):
                receipt_tag = "pickup-presentation-ack"
            if receipt_tag and raw.startswith(receipt_tag + "\t"):
                receipt = raw[:-1].split("\t", 3) if raw.endswith("\n") and "\n" not in raw[:-1] else []
                if len(receipt) != 4 or receipt[1] != fields[0]:
                    raise RuntimeError("The local presentation receipt did not match the request")
                if receipt[2] != "accepted":
                    raise RuntimeError(receipt[3] or f"The game declined the {action} command")
                return {"ack": {"id": receipt[1], "result": receipt[2], "message": receipt[3]}}
            if action == "native-guest-save-retain" and raw.startswith("native-guest-save-retention-reply\t"):
                row = raw[:-1].split("\t") if raw.endswith("\n") and "\n" not in raw[:-1] else []
                if (len(row) != 8 or row[:3] != ["native-guest-save-retention-reply", "1", fields[0]]
                        or row[4:6] != list(fields[2:]) or not valid_campaign_package(row[3])):
                    raise LocalCommandReplyUnavailable("The retention receipt did not match the requested guest")
                if row[6] == "error":
                    raise RuntimeError(row[7] or "The game did not retain the guest inventory")
                if row[6] != "accepted" or row[7] != "retained exact co-op guest inventory":
                    raise LocalCommandReplyUnavailable("The local game did not return a verified guest retention receipt")
                return {"state": "hosting", "map": row[3], "native_guest_save_retained": fields[3]}
            if action == "native-loot-inspect" and raw.startswith("native-loot-inspection-reply\t"):
                return _parse_local_stock_loot(raw, fields, opening=False)
            resident_open = action == "native-loot-open" and len(fields) == 8 and fields[5] == "memory-escrow"
            if action == "native-loot-open" and (resident_open or raw.startswith("native-loot-open-reply\t")):
                try:
                    return _parse_local_stock_loot(raw, fields, opening=True)
                except RuntimeError as error:
                    if resident_open:
                        raise LocalCommandReplyUnavailable(str(error)) from error
                    raise
            if action == native_loot.REPLENISHMENT_CHECK:
                return native_loot.parse_replenishment_reply(raw, fields)
            if action in (native_guest_stack_drop.BIRTH, native_guest_stack_drop.SETTLE) and raw.startswith(
                    native_guest_stack_drop.REPLY + "\t"):
                return native_guest_stack_drop.parse_memory_reply(raw, fields)
            if action in native_inventory.ACTION_KEYS and raw.startswith(native_inventory.ACTION_REPLY_HEADER):
                return self._local_inventory_action_reply(raw, fields)
            pickup_header, pickup_bytes = (
                (native_stock_enemy_drops.BANK_REPLY_HEADER, native_stock_enemy_drops.BANK_REPLY_BYTES)
                if action == native_stock_enemy_drops.BANK else (native_loot.CLAIM_REPLY_HEADER, native_loot.CLAIM_REPLY_BYTES)
            )
            resident_claim = (action == native_loot.CLAIM_RECOVER or action == native_loot.CLAIM
                              and self.resident_host_native_status and len(fields) == 11)
            if resident_claim and not raw.startswith(pickup_header):
                raise LocalCommandReplyUnavailable("The stock crate pickup receipt is unavailable")
            if action in (native_loot.CLAIM, native_loot.CLAIM_RECOVER, native_authored_pickup.ACTION,
                          native_loose_pickup.CLAIM, native_stock_enemy_drops.CLAIM,
                          native_stock_enemy_drops.BANK) and raw.startswith(pickup_header):
                body = raw.removeprefix(pickup_header)
                receipt = self._parse_status(body, cache=False)
                if (not receipt or receipt.get("mode") != "host" or receipt.get("state") != "hosting"
                        or receipt.get("ack", {}).get("id") != fields[0]):
                    if resident_claim:
                        raise LocalCommandReplyUnavailable("The stock crate pickup receipt did not match the request")
                    raise RuntimeError("The local pickup receipt did not match the request")
                ack = receipt["ack"]
                if ack["result"] != "accepted":
                    raise RuntimeError(ack["message"] or f"The game declined the {action} command")
                if resident_claim:
                    wanted = "claim", crate_area(fields[3]), fields[2], fields[3], fields[5]
                    claim = receipt.get("native_loot", {})
                    if tuple(claim.get(key) for key in ("action", "map", "pawn", "crate", "escrow_slot")) != wanted:
                        raise LocalCommandReplyUnavailable("The stock crate pickup receipt did not match the request")
                receipt[pickup_bytes] = len(raw.encode("utf-8"))
                return receipt
            combat = (native_guest_weapon if action in native_guest_weapon.COMPACT_ACTIONS else
                      native_guest_melee if action in native_guest_melee.COMPACT_ACTIONS else None)
            if combat is not None and raw.startswith(combat.REPLY_HEADER):
                receipt = self._parse_status(raw.removeprefix(combat.REPLY_HEADER), cache=False)
                if (not receipt or receipt.get("mode") != "host" or receipt.get("state") != "hosting"
                        or type(receipt.get("sequence")) is not int or receipt.get("ack", {}).get("id") != fields[0]):
                    raise LocalCommandReplyUnavailable(f"The local {action} receipt did not match the request")
                ack = receipt["ack"]
                if ack["result"] != "accepted":
                    raise RuntimeError(ack["message"] or f"The game declined the {action} command")
                if combat is native_guest_weapon and "native_guest_weapon" not in receipt:
                    raise LocalCommandReplyUnavailable(f"The local {action} receipt is missing its weapon result")
                receipt[combat.REPLY_BYTES] = len(raw.encode("utf-8"))
                return receipt
            if action == native_world_loot.FRAME and raw.startswith(native_world_loot.FRAME_REPLY + "\t"):
                return native_world_loot.parse_frame_reply(raw, fields)
            if action == native_weather_view.LOCAL_APPLY and raw.startswith("native-world-view-reply\t"):
                return self._local_world_view_reply(raw, fields)
            if action == GUEST_HEALTH_PROJECT and raw.startswith(GUEST_HEALTH_REPLY + "\t"):
                return self._local_guest_health_reply(raw, fields)
            if action == native_damage_feedback.RESIDENT:
                return native_damage_feedback.parse_reply(raw, fields)
            if action == native_guest_weapon.RELOAD_PROJECT:
                return native_guest_weapon.parse_reload_projection(raw, fields)
            if action == native_destructibles.RESIDENT_COMMAND:
                return native_destructibles.resident_reply(raw, fields)
            if action == native_exit_walls.PROJECT:
                return native_exit_walls.parse_reply(raw, fields)
            if action == native_anomaly_effects.RESIDENT_ACID:
                return native_anomaly_effects.acid_resident_reply(raw, fields)
            if action == native_anomaly_effects.RESIDENT_FIXED:
                return native_anomaly_effects.fixed_resident_reply(raw, fields)
            if action == native_drum_fire.RESIDENT:
                return native_drum_fire.resident_reply(raw, fields)
            if action == native_anomaly_effects.RESIDENT_ANGLER:
                return native_anomaly_effects.angler_resident_reply(raw, fields)
            if action == native_anomaly_effects.RESIDENT_ELECTRODES:
                return native_anomaly_effects.electrode_resident_reply(raw, fields)
            if action == native_flood_jammer.RESIDENT:
                return native_flood_jammer.resident_reply(raw, fields)
            if action == native_anomaly_effects.RESIDENT_MOBILE_CANISTERS:
                return native_anomaly_effects.mobile_canister_resident_reply(raw, fields)
            if action == native_anomaly_effects.RESIDENT_STOCK_EXPLOSION:
                return native_anomaly_effects.stock_explosion_resident_reply(raw, fields)
            if action == native_player_avatar.PROJECT and raw.startswith(native_player_avatar.REPLY + "\t"):
                return self._local_avatar_outfit_reply(raw, fields)
            if (action in (native_player_avatar.HOST_AIM, native_player_avatar.GUEST_SPRINTS)
                    and raw.startswith(native_player_avatar.HOST_CONTROL_REPLY + "\t")):
                return self._local_host_control_reply(raw, fields)
            if action == native_storm_ambience.COMMAND and raw.startswith(native_storm_ambience.REPLY + "\t"):
                return self._local_storm_ambience_reply(raw, fields)
            if action == native_weather_view.SIREN_PLAY and raw.startswith(native_weather_view.SIREN_REPLY + "\t"):
                return self._local_siren_reply(raw, fields)
            if (action in (native_stock_door.DISPATCH, native_stock_door.PROJECT,
                           native_stock_switch.PROJECT, native_host_dig_live.GUEST_ACTION, native_loot.LOCKPICK_RESIDENT,
                           native_loot.LOCKPICK_PROJECT,
                           *native_stock_switch.ACTIONS)
                    and raw.startswith("native-stock-interaction-reply\t")):
                return self._local_stock_interaction_reply(raw, fields)
            if (action in (native_board_contract.COMMAND, native_board_contract.BROKER_COMMAND,
                           native_board_contract.BROKER_OFFER_COMMAND, native_board_contract.DIALOGUE_COMMAND,
                           native_board_contract.CATALOG, native_board_contract.MENU_OPEN,
                           native_board_contract.MENU_RESULT)
                    and raw.startswith(native_board_contract.MENU_REPLY + "\t")):
                return self._local_board_menu_reply(raw, fields)
            if action == native_inventory.TAKE_AMMO_LOCAL:
                return native_inventory.parse_local_take_ammo(raw, fields)
            if action == native_shop_view.PROJECT_ITEM:
                return native_shop_view.parse_item_reply(raw, fields)
            if action in native_shop_view.COMPACT_ACTIONS and raw.startswith(native_shop_view.REPLY + "\t"):
                return native_shop_view.parse_resident_reply(raw, fields)
            if action in native_finite_shop.COMPACT_ACTIONS and raw.startswith(native_finite_shop.REPLY + "\t"):
                return native_finite_shop.parse_resident_reply(raw, fields)
            if action in native_resident_barter.ACTIONS:
                return native_resident_barter.parse_reply(raw, fields)
            if action in native_resident_barter_guest.ACTIONS:
                return native_resident_barter_guest.parse_reply(raw, fields)
            if action in (native_resident_sewer.AUTHORITY, native_resident_sewer.VIEW, native_resident_sewer.SETTLE):
                return native_resident_sewer.parse_reply(raw, fields)
            if action == native_rewards.RESIDENT:
                return native_rewards.parse_resident_reply(raw, fields)
            if action == native_rewards.PROJECT:
                return native_rewards.parse_projection_reply(raw, fields)
            if action == native_stock_reputation.PROJECT:
                return native_stock_reputation.parse_reply(raw, fields)
            if action in native_rest.RESIDENT_ACTIONS:
                return native_rest.parse_resident_reply(raw, fields)
            if action in (native_resident_party.HOST_PROJECT, native_resident_party.GUEST_PROJECT, native_resident_party.MARKERS):
                return native_resident_party.parse_reply(raw, fields)
            if action in (native_resident_wipe.HOST, native_resident_wipe.GUEST):
                return native_resident_wipe.parse_reply(raw, fields)
            if action == native_wallet.SHOW_ESCAPE:
                expected = ("native-resident-escape-reply", "1", fields[0], *fields[2:])
                row = raw[:-1].split("\t") if raw.endswith("\n") and len(raw) <= 2048 else []
                if tuple(row[:-1]) != expected or row[-1] != "shown":
                    raise RuntimeError("Campaign escape screen did not open in the current visit")
                return None
            if action in (native_wallet.RESIDENT_SYNC, native_wallet.RESIDENT_REPORT):
                return native_wallet.parse_resident_reply(raw, fields)
            if action == native_guest_consumable.RESIDENT_COOKED_MEAL:
                return native_guest_consumable.parse_cooked_meal_reply(raw, fields)
            if action in (native_stock_quest_journal.CAPTURE, native_stock_quest_journal.PROJECT):
                return native_stock_quest_journal.parse_reply(raw, fields, catalog_body)
            if action == native_stock_quest_journal.PHOTO:
                return native_stock_quest_journal.parse_photo_reply(raw, fields)
            if action == native_stock_quest_journal.DIALOGUE:
                return native_stock_quest_journal.parse_dialogue_reply(raw, fields)
            if (action in (native_dead_drop.PROJECT, native_dead_drop.CLEAR)
                    and raw.startswith(native_dead_drop.REPLY + "\t")):
                return native_dead_drop.parse_projection_reply(raw, fields)
            if (action in native_loose_pickup.QUEST_ACTIONS
                    and raw.startswith(native_loose_pickup.QUEST_REPLY + "\t")):
                return native_loose_pickup.parse_quest_reply(raw, fields)
            if action in native_prop_carry.COMPACT_ACTIONS and raw.startswith(native_prop_carry.REPLY + "\t"):
                return native_prop_carry.parse_local_reply(raw, fields)
            if action in (native_guest_clock.APPLY, native_guest_clock.FIXTURE) and raw.startswith(native_guest_clock.REPLY + "\t"):
                return self._local_guest_clock_reply(raw, fields)
            status = self._parse_status(raw)
            if not status or status.get("ack", {}).get("id") != fields[0]:
                if action not in {"leave", "native-save-scope-release"}:
                    if command_id is not None or combat is not None or action == "native-guest-save-retain":
                        raise LocalCommandReplyUnavailable("The local co-op command receipt did not match the request")
                    raise RuntimeError("The local co-op command receipt did not match the request")
                # A later title frame can confirm the same acknowledgement after an unusable reply.
                # Do not resubmit a command that may already have changed the active save scope.
                failure = self.status_error or "missing acknowledgement"
                try:
                    status = await self.wait_for(lambda frame: frame.get("ack", {}).get("id") == fields[0],
                                                 min(timeout, 1), interval=.025)
                except TimeoutError as error:
                    raise RuntimeError(f"The local {action} receipt did not match the request ({failure})") from error
            if (combat is native_guest_weapon and status["ack"]["result"] == "accepted"
                    and "native_guest_weapon" not in status):
                raise LocalCommandReplyUnavailable(f"The local {action} receipt is missing its weapon result")
            if update_status:
                self._local_status = status
        ack = status["ack"]
        if ack["result"] != "accepted":
            raise RuntimeError(ack["message"] or f"The game declined the {action} command")
        return status

    async def _guest_inventory_bootstrap(self, action, session, epoch, area, scope, pawn, revision="-", body=b""):
        if (self.local_bridge is None or not all(isinstance(token, str) and re.fullmatch(r"[0-9a-f]{32}", token)
                                                 for token in (session, epoch, scope))
                or not valid_campaign_package(area) or not isinstance(pawn, str)
                or not pawn.startswith(f"Player_FP_C {area}.") or len(pawn.encode("utf-8")) > 512
                or any(separator in pawn for separator in ("\t", "\r", "\n", "\0"))):
            raise RuntimeError("The native guest inventory requires the exact in-memory visit and stock pawn")
        nonce = uuid.uuid4().hex
        identity = (nonce, action, session, epoch, area, scope, pawn)
        capture = action == _GUEST_INVENTORY_CAPTURE
        request = identity if capture else (*identity, revision)
        reply = await self.local_bridge.command(("\t".join(request) + "\n").encode("utf-8") + body, 4)
        header, separator, contents = reply.partition("\n")
        fields = header.split("\t")
        if (not separator or len(fields) != 12 or tuple(fields[:10]) != (_GUEST_INVENTORY_REPLY, "1", *identity, revision)):
            raise RuntimeError("The native guest inventory receipt did not match the request")
        state, reason = fields[10:]
        if state == "error" and not contents:
            raise RuntimeError(reason)
        if capture and state == "captured" and reason == "-":
            data = contents.encode("utf-8")
            if (data.startswith(b"inventory-layout\t") and data.endswith(b"\n")
                    and len(data) <= GUEST_INVENTORY_BOOTSTRAP_MAX_BYTES):
                return data
        if not capture and not contents and (state, reason) in (
            ("applied", "-"), ("already_applied", "guest_inventory_bootstrap_already_applied")
        ):
            return {"scope": scope, "session": session, "epoch": epoch, "map": area,
                    "pawn": pawn, "revision": int(revision), "state": state}
        raise RuntimeError("The native guest inventory receipt was incomplete")

    async def capture_guest_inventory(self, session: str, epoch: str, area: str,
                                      character: str, host_pawn: str) -> bytes:
        return await self._guest_inventory_bootstrap(
            _GUEST_INVENTORY_CAPTURE, session, epoch, area, uuid.UUID(character).hex, host_pawn)

    async def project_guest_inventory(self, session: str, epoch: str, area: str, scope: str, pawn: str,
                                      revision: int, body: bytes) -> dict:
        if (type(revision) is not int or not 0 < revision < 2**53 or not isinstance(body, bytes)
                or not 0 < len(body) <= GUEST_INVENTORY_BOOTSTRAP_MAX_BYTES
                or not body.startswith(b"inventory-layout\t") or not body.endswith(b"\n")):
            raise ValueError("The native guest inventory has invalid bounds")
        return await self._guest_inventory_bootstrap(_GUEST_INVENTORY_APPLY, session, epoch, area,
                                                     scope, pawn, str(revision), body)

    async def guest_ui_command(self, target: str, *, payload: bytes | None = None,
                               layout_sequence: str | None = None, refresh_epoch: str | None = None,
                               pickup_guids: tuple[str, ...] = (),
                               timeout: float = 4) -> tuple[dict, bytes | None]:
        """Exchange one scoped stock view on the resident command ticket."""
        if self.local_bridge is None:
            raise RuntimeError("The guest UI memory command requires the resident game bridge")
        if not isinstance(target, str) or not 0 < len(target) <= 1024 or not re.fullmatch(r"[ -~]+", target):
            raise ValueError("Invalid resident guest view target")

        def checked_body(body: bytes) -> bytes:
            if (not isinstance(body, bytes) or not 0 < len(body) <= GUEST_UI_MAX_BYTES or not body.endswith(b"\n")
                    or body.count(b"\n") > _GUEST_UI_MAX_ROWS or not _GUEST_UI_BYTES.fullmatch(body)):
                raise ValueError("The resident guest view payload exceeds its format or bounds")
            return body

        action = "native-guest-ui-read-memory" if payload is None else "native-guest-ui-project-memory"
        nonce = uuid.uuid4().hex
        fields = (nonce, action, target)
        if pickup_guids:
            if payload is not None or len(pickup_guids) > 4 or not all(valid_guid(guid) for guid in pickup_guids):
                raise ValueError("Invalid resident pickup recovery")
            fields += ("pickups=" + ",".join(pickup_guids),)
        if layout_sequence is not None:
            if payload is None or not re.fullmatch(r"[1-9][0-9]{0,15}", layout_sequence) or int(layout_sequence) >= 2**53:
                raise ValueError("Invalid resident inventory layout sequence")
            fields += (layout_sequence,)
        if refresh_epoch is not None:
            if payload is None or not isinstance(refresh_epoch, str) or not re.fullmatch(r"[a-f0-9]{32}", refresh_epoch):
                raise ValueError("Invalid resident stock inventory visit")
            fields += ("refresh=" + refresh_epoch,)
        request = ("\t".join(fields) + "\n").encode("ascii")
        if payload is not None:
            request += checked_body(payload)

        raw = await self.local_bridge.command(request, timeout)
        frame, marker, remainder = raw.partition(_GUEST_UI_REPLY)
        captured = payload is None and frame.startswith(_GUEST_UI_READ_REPLY + "\t")
        projected = payload is not None and frame.startswith(_GUEST_UI_PROJECT_REPLY + "\t")
        if captured:
            header = (frame if marker else frame.removesuffix("\n")).split("\t", 6)
            if (len(frame) > 1024 or len(header) != 7 or header[:4] != [_GUEST_UI_READ_REPLY, "1", nonce, "hosting"]
                    or not valid_campaign_package(header[4])
                    or not re.fullmatch(r"[ -~]+", header[6])):
                raise RuntimeError("The resident guest view reply did not match the request")
            _, _, _, phase, area, result, message = header
            state = {"state": phase, "map": area, "ack": {"id": nonce, "result": result, "message": message}}
        elif projected:
            header = frame[:-1].split("\t") if frame.endswith("\n") and "\n" not in frame[:-1] else []
            if (len(frame) > 1024 or len(header) != 9 or header[:4] != [_GUEST_UI_PROJECT_REPLY, "1", nonce, "connected"]
                    or not valid_campaign_package(header[4])
                    or not re.fullmatch(r"-|[a-f0-9]{32}", header[5])
                    or not re.fullmatch(r"[ -~]{1,512}", header[6])
                    or header[7] not in {"accepted", "error"} or not re.fullmatch(r"[ -~]+", header[8])):
                raise RuntimeError("The resident guest projection reply did not match the request")
            _, _, _, phase, area, save_scope, pawn, result, message = header
            state = {"state": phase, "map": area, "save_scope": save_scope, "pawn": pawn,
                     "ack": {"id": nonce, "result": result, "message": message},
                     GUEST_UI_PROJECTION_BYTES: len(raw.encode("utf-8"))}
        else:
            state = self._parse_status(frame + "\n" if marker else frame)
        ack = state.get("ack", {}) if state else {}
        if ack.get("id") != nonce:
            raise RuntimeError("The resident guest view reply did not match the request")
        if ack.get("result") != "accepted":
            raise RuntimeError(ack.get("message") or "The resident guest view command was refused")
        body = None
        if payload is None:
            length, separator, text = remainder.partition("\n")
            if (not marker or not separator or len(length) > len(str(GUEST_UI_MAX_BYTES))
                    or not length.isascii() or not length.isdecimal() or int(length) != len(text)):
                raise RuntimeError("The resident guest view reply has no valid matched body")
            body = checked_body(text.encode("ascii"))
        elif marker:
            raise RuntimeError("The resident guest view projection returned an unexpected body")
        if not captured and not projected:
            self._local_status = state
        return state, body

    @staticmethod
    def _held_fire_reply(raw: str, nonce: str) -> dict | None:
        if not 0 < len(raw) <= 8192 or not raw.endswith("\n"):
            return None
        head, *rows = [line.split("\t") for line in raw.splitlines()]
        if len(head) != 5 or head[:2] != ["held-fire-ack", nonce]:
            return None
        _, _, result, area, message = head
        if result != "accepted":
            raise RuntimeError(message or "Stock held fire was refused")
        proof = [native_smg_hold.parse(row) for row in rows if row[0] == "native-guest-smg-hold"]
        return {"state": "hosting", "map": area, native_smg_hold.ALL: {row["pawn"]: row for row in proof}}

    async def held_fire_command(self, operation: str, *arguments: str) -> dict:
        """Use the game-thread input lane without replacing campaign commands."""
        if operation not in {"start", "observe", "stop", "renew", "aim"} or any(
            len(value) > 512 or any(character in value for character in "\t\r\n") for value in arguments
        ):
            raise ValueError("Invalid stock held-fire command")
        nonce = uuid.uuid4().hex
        fields = (nonce, f"native-guest-smg-hold-{operation}", *arguments)
        request = "\t".join(fields) + "\n"
        if self.local_bridge is not None:
            payload = request.encode("utf-8")
            raw = (await self.local_bridge.command(payload, .2, skip_if_busy=True) if operation == "aim"
                   else await self.local_bridge.command(payload, 1.2))
            frame = self._held_fire_reply(raw, nonce)
            if frame is None:
                raise RuntimeError("The local stock held fire receipt did not match the request")
            return frame
        if operation == "aim":
            raise RuntimeError("The stock held aim requires the resident bridge")
        command = self.directory / "held-fire-command.tsv"
        write_text(command, request)
        reply = self.directory / "held-fire-reply.tsv"
        loop = asyncio.get_running_loop()
        deadline = loop.time() + 1.2
        try:
            while loop.time() < deadline:
                if self.process.poll() is not None:
                    raise RuntimeError("The native host exited during a stock held-fire command")
                try:
                    with reply.open("r", encoding="utf-8") as stream:
                        raw = stream.read(8193)
                except (FileNotFoundError, PermissionError):
                    raw = ""
                frame = self._held_fire_reply(raw, nonce)
                if frame is not None:
                    return frame
                await asyncio.sleep(.025)
            raise TimeoutError("The native game did not acknowledge stock held fire")
        finally:
            with contextlib.suppress(OSError):
                with command.open("rb") as stream:
                    pending = stream.read(33) == nonce.encode("ascii") + b"\t"
                if pending:
                    command.unlink()

    async def walk(self, x: float, y: float, milliseconds: int, *, continuous: bool = False) -> None:
        if type(x) not in {int, float} or type(y) not in {int, float}:
            raise ValueError("Movement requires numeric x and y")
        if type(continuous) is not bool:
            raise ValueError("The continuous movement option must be Boolean")
        limit = 3000 if continuous else 1000
        if (not math.isfinite(x) or not math.isfinite(y) or math.hypot(x, y) > 1.001
                or math.hypot(x, y) < 0.01 or type(milliseconds) is not int
                or not 50 <= milliseconds <= limit):
            raise ValueError(f"Use a normalized planar direction and a duration of 50 to {limit} ms")
        await self.command("walk-continuous" if continuous else "walk", str(x), str(y), str(milliseconds))

    async def restore(self, role: str, pawn: dict, *, binding: Assignment | None = None,
                      respawning: bool = False) -> dict | None:
        coordinates = pawn.get("location")
        if not isinstance(coordinates, list) or len(coordinates) != 3:
            return
        if any(not isinstance(axis, (int, float)) or not math.isfinite(axis) for axis in coordinates):
            return
        health = pawn.get("health")
        raw_health = str(health) if isinstance(health, (int, float)) and math.isfinite(health) else "-"
        arguments = (raw_health, *(str(axis) for axis in coordinates), *(("native-wipe",) if respawning else ()))
        if binding is not None:
            return await self.command("restore-exact", binding.pawn, binding.controller, binding.connection, *arguments)
        return await self.command("restore", role, *arguments)

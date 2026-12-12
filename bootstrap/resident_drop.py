"""Assemble a drag-and-drop Silverfish co-op trial ZIP."""

import argparse
from hashlib import file_digest, sha256
import json
import os
from pathlib import Path
from subprocess import CalledProcessError
from tempfile import TemporaryDirectory

from tools.silverfish import runtime, service
from tools.silverfish.steam_session import STEAM_DLL, STEAM_DLL_SHA256

from . import install_stage, install_stock, release_bundle, release_setup as layout, resident_boot_config, resident_install
from .resident_install import _GAME_BUILD


_SHIPPING_SHA256 = "1d7a6642748f8682798828d649d0fd8b855b92608f30e7428d12bdc6a290a454"
# UE4SS v4.0.0 with the object-index and travel dispatch patches in native/patches.
_OBJECT_INDEX_LOADER_SHA256 = "5229451286cd47591b199038faef3f0ba538fee02edbc820f9606acd85c50b8a"
_BINARIES = runtime.SHIPPING.parent
_MODS = _BINARIES / "ue4ss" / "Mods"
_EMBEDDED = _MODS / install_stage.MOD
_SCRIPTS = _BINARIES / runtime.MOD_SCRIPTS
_STAGE = runtime.PORTABLE_STAGE_MANIFEST
_README = Path("SilverFish/Silverfish-Coop-README.txt")
_PORTABLE = runtime.PORTABLE_NATIVE_DESCRIPTOR
_SCRIPT_SOURCE = "mod/SilverfishCoop/Scripts/"
_SOURCE_ONLY_SCRIPTS = {"authored_loot_registry.lua", "native_host_save_source.lua", "native_roster_source.lua"}
_RUNTIME_SOURCE = layout.RUNTIME + "/"
_RUNTIME_MANIFEST = _RUNTIME_SOURCE + install_stage.MANIFEST
_RELEASE_NATIVE_CONFIG = "Game__Shipping__Win64"
_PROVENANCE_PREFIX = b"SilverfishReleaseProvenanceV1|"
_REQUIRED_GAMEPLAY_BINDINGS = (
    "SilverfishStageNativeGuestWorldStart", "SilverfishSetNativePropCarryMovement",
    "SilverfishBeginNativeResidentGuest", "SilverfishReturnNativeResidentGuest", "SilverfishFinishNativeResidentGuest",
    "SilverfishTakeNativeResidentLifecycle",
    "SilverfishAuthoredLootProfile", "SilverfishAuthoredLootIndices", "SilverfishAuthoredLootLayout",
    "SilverfishCaptureNativeHostGeneration",
    "SilverfishPrepareNativeHostGeneration", "SilverfishOpenNativeSessionLevel",
    "SilverfishObserveNativeHostRoster",
    "SilverfishPlayNativeGuestLightning", "SilverfishClearNativeGuestLightning",
)
_FOREGROUND_BINDINGS = (
    "SilverfishBridgeOpenResidentV2", "SilverfishBridgeEnableResidentStatusV1",
    "SilverfishTitleFormLeaseV1", "SilverfishTitleFormOfferV1",
    "SilverfishTitleFormActionV1", "SilverfishTitleFormReplyV1",
    "SilverfishPauseSteamOfferV1", "SilverfishPauseSteamTakeV1",
)

_PRIVATE_PROOF_BINDINGS = {
    "SELECTABLE_ROLE": ("SilverfishHostPauseFixtureSubmitV1", "SilverfishHostPauseFixtureResultV1"),
    "STOCK_ZONE_TRAVEL": ("SilverfishZoneTravelFixtureSubmitV1", "SilverfishZoneTravelFixtureCopyV1"),
}

_START = r"""Project Silverfish Co-op | Windows co-op trial {version}

{variant}

1. Close Project Silverfish. In the Steam library, right-click the game and
   select Manage > Browse local files. This opens the folder with SilverFish.exe.
2. Copy the SilverFish folder from this ZIP into the open game folder.
   Merge it with the existing SilverFish folder and replace the mod
   files when Windows asks. Use the same steps for future updates.{upgrade}
3. Launch the game through Steam and choose Multiplayer. Choose Host to
   start or load a campaign, or Join by Direct IP to enter the host's IP,
   UDP port, and password if the host uses one.

Both players need the same co-op release and matching Steam game build.
Co-op saves live under %LOCALAPPDATA%\SilverfishCoop\Resident by default.
{steam}
On the same network, use the host's LAN IP. Across networks the guest
using Direct IP must be able to reach the host's chosen UDP port
(7777 by default).

Each campaign has its own guest characters. The host's identity belongs to
the co-op installation and stays the same when the host changes campaigns.
The game asks guests to confirm that they trust a new host or a host whose
identity has changed. The connection remains encrypted after confirmation.
"""
_STEAM_TRIAL = (
    "\nSteam relay trial: launch through Steam on both PCs. Host a campaign,\n"
    "then use Invite Steam Friend in the in-game Pause menu. Your friend can\n"
    "accept the invite in Steam or use Join Game from the Steam friends list\n"
    "while the lobby is open. They choose or create a character in the game.\n"
    "Hosts using the default IPv4 bind do not need to forward a port for Steam\n"
    "relay. An optional host password still applies.\n"
)
_FULL_INSTALL = ("Use this ZIP for a first install or an update. It includes the pinned\n"
                 "UE4SS v4.0.0 loader. Updating with this\n"
                 "ZIP replaces bundled UE4SS files, including UE4SS-settings.ini.")
_OBJECT_INDEX_INSTALL = (
    "Use this ZIP for a first install or an update. It includes UE4SS v4.0.0\n"
    "with the Silverfish Co-op object-index and travel dispatch patches. Its\n"
    "MIT license is included. Updating replaces the bundled loader and UE4SS-settings.ini."
)
_PRIVATE_NATIVE = """Project Silverfish Co-op | Private native-only test {version}

Extract the SilverFish folder into a clean private stock replica.
From the matching source checkout, activate the isolated profile with

python -m bootstrap.resident_boot_config --native-only --isolated --bind 127.0.0.1 --game <replica> --work <separate-workspace>

Use -SilverfishCoopIsolated -RenderOffScreen -NoSteam and the configured
private -userdir to start the replica. Both local seats need this package.
"""
_FOREGROUND_NATIVE = """Development trial with native gameplay and no co-op Lua module.
"""
_FOREGROUND_UPGRADE = """
   If updating a previous co-op build, open SilverFish/Binaries/Win64/ue4ss/Mods.
   Set SilverfishCoop and SilverfishCoopBootstrap to 0 in mods.txt if listed.
   Remove either old module's enabled.txt marker if present. Move any previous
   resident-install.json or resident-native-only.json out of
   SilverfishCoopEmbeddedRuntime. Keep your co-op save workspace. The current
   build uses the default path and leaves any custom workspace on disk.
""".rstrip()
_LUA_UPGRADE = """
   If you previously enabled the F7 prototype, disable its
   SilverfishCoopBootstrap module in UE4SS before launching.
""".rstrip()
_UPDATE = ("This archive is for a game with the supported UE4SS v4.0.0 loader\n"
           "already in place. For a first install, use the matching archive\n"
           "that includes UE4SS.")


def _json(value: dict) -> bytes:
    return (json.dumps(value, sort_keys=True, separators=(",", ":")) + "\n").encode("ascii")


def _shipping_hash(shipping: Path) -> str:
    layout._ordinary(shipping, directory=False)
    with shipping.open("rb") as stream:
        digest = file_digest(stream, "sha256").hexdigest()
    if digest != _SHIPPING_SHA256:
        raise ValueError("Shipping.exe does not match the qualified Project Silverfish build")
    return digest


def _verify_native_revision(image: bytes, component: str, revision: str) -> None:
    expected = _PROVENANCE_PREFIX + f"{component}|{_RELEASE_NATIVE_CONFIG}|{revision}".encode("ascii") + b"\0"
    if image.count(_PROVENANCE_PREFIX) != 1 or expected not in image:
        raise ValueError(f"The {component} DLL was not built from this release commit and configuration")


def _features(work: Path, stage: dict, payload: dict[Path, bytes], loader: bytes,
              private_proofs: tuple[str, ...] = ()) -> tuple[dict[str, str], dict[str, str]]:
    root = work / "stage"
    inputs = {
        _STAGE: _json(stage),
        _BINARIES / runtime.CPP_RUNTIME_DLL: loader,
        _BINARIES / runtime.CPP_ADDON_DLL: payload[_BINARIES / runtime.CPP_ADDON_DLL],
    }
    inputs.update((name, data) for name, data in payload.items() if name.is_relative_to(_SCRIPTS))
    for name, data in inputs.items():
        path = root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
    if not runtime.qualified_authored_routes(work):
        raise ValueError("The packaged native gameplay files do not qualify for resident co-op")
    if runtime.private_native_stage(work, stage):
        return resident_boot_config.private_features(work, private_proofs), {}
    options = service.unified_title_options(work)

    def environment(headless: bool) -> dict[str, str]:
        configured = runtime.game_environment(
            work, headless=headless, embedded_engine=True, embedded_startup="1" * 32,
            resident_title=True, resident_direct_join=True, unified_title=True, base_env={},
            title_fixture=headless, pause_fixture=headless, **options,
        )
        return {key: value for key, value in configured.items()
                if key.startswith("SILVERFISH_COOP_") and key not in
                {"SILVERFISH_COOP_EMBEDDED_STARTUP", "SILVERFISH_COOP_BRIDGE"}}

    normal = environment(False)
    if runtime.foreground_native_stage(work, stage):
        return normal | runtime.PRIVATE_NATIVE_TITLE_FLAGS, {}
    headless = environment(True)
    if any(headless.get(key) != value for key, value in normal.items()):
        raise ValueError("Isolated testing must keep the release gameplay features")
    return normal, {key: value for key, value in headless.items() if key not in normal}


def assemble(output: Path, *, version: str, revision: str, shipping: Path, cpp_addon: Path,
             embedded_addon: Path, embedded_runtime: Path, ue4ss: Path, signatures: Path | None = None,
             include_loader: bool = False, cpp_addon_sha256: str | None = None, steam_api: Path | None = None,
             native_only: bool = False, native_proof: tuple[str, ...] = (),
             native_foreground: bool = False, object_index_loader: Path | None = None) -> dict:
    """Package a committed gameplay and embedded runtime pair for a qualified stock executable.

    Accept the retired signatures argument for existing build commands. The pinned loader uses
    stock Kismet text conversion, so the old FText constructor signature is omitted.
    """
    if type(native_only) is not bool or type(native_foreground) is not bool or (native_only and native_foreground):
        raise ValueError("Choose either private native proof or foreground native startup")
    if (native_only and steam_api is not None) or (native_proof and not native_only):
        raise ValueError("Native-only proof options require the private package without the Steam redistributable")
    if native_foreground and steam_api is None:
        raise ValueError("The foreground native package requires the pinned Steamworks redistributable")
    if object_index_loader is not None and not (native_foreground and include_loader):
        raise ValueError("The object-index loader requires a complete native foreground ZIP")
    lua_free = native_only or native_foreground
    proofs = tuple(f"SILVERFISH_COOP_NATIVE_{name}_PROOF" for name in native_proof)
    if not set(proofs) <= runtime.PRIVATE_NATIVE_PROOFS:
        raise ValueError("Unknown private native runtime proof flag")
    if not layout.VERSION.fullmatch(version) or version.endswith("."):
        raise ValueError("Supply a version made from letters, numbers, dots, underscores, or hyphens")
    output = Path(os.path.abspath(output))
    if output.suffix.lower() != ".zip" or os.path.lexists(output):
        raise ValueError("Output must name a new ZIP")
    layout._ordinary(output.parent, directory=True)

    def absolute(path: Path) -> Path:
        return Path(os.path.abspath(path))

    shipping = absolute(shipping)
    shipping_sha = _shipping_hash(shipping)
    game_build = _GAME_BUILD
    if native_foreground:
        depth = len(runtime.SHIPPING.parts)
        if Path(*shipping.parts[-depth:]) != runtime.SHIPPING:
            raise ValueError("Select the stock Shipping.exe in its qualified Steam game layout")
        game_build = resident_install._game_build(shipping.parents[depth - 1])
    fixed_sources = layout.GAMEPLAY_SOURCES
    if lua_free:
        fixed_sources = frozenset(name for name in fixed_sources if not name.startswith(_SCRIPT_SOURCE))
    sources = release_bundle._sources(release_bundle.REPO, revision, fixed_sources=fixed_sources, include_lua=not lua_free)
    package, embedded = release_bundle._runtime(absolute(embedded_runtime), absolute(embedded_addon), sources,
                                               revision=revision)
    startup = resident_boot_config.DESCRIPTOR if native_only else _PORTABLE
    if startup.encode("utf-16-le") not in embedded:
        mode = "the explicit installed startup" if native_only else "portable startup"
        raise ValueError(f"The embedded add-on does not support {mode}")
    manifest_sha = sha256(package[_RUNTIME_MANIFEST]).hexdigest()
    runtime_folder = _EMBEDDED / ("runtime" if native_only else f"runtime-{manifest_sha[:16]}")
    gameplay = release_bundle._read(absolute(cpp_addon), layout.FILE_LIMIT)
    release_bundle._pe(gameplay, dll=True, name="gameplay add-on")
    if native_foreground:
        _verify_native_revision(gameplay, "gameplay", revision)
        _verify_native_revision(embedded, "embedded", revision)
    bindings = _REQUIRED_GAMEPLAY_BINDINGS + (_FOREGROUND_BINDINGS if native_foreground else ())
    missing = [name for name in bindings if name.encode("ascii") + b"\0" not in gameplay]
    if missing:
        raise ValueError("Gameplay add-on is missing resident bindings: " + ", ".join(missing))
    for proof in native_proof:
        missing = [name for name in _PRIVATE_PROOF_BINDINGS.get(proof, ())
                   if name.encode("ascii") + b"\0" not in gameplay]
        if missing:
            raise ValueError(f"Gameplay add-on cannot run private proof {proof}: missing " + ", ".join(missing))
    gameplay_sha = sha256(gameplay).hexdigest()
    if cpp_addon_sha256 is not None and cpp_addon_sha256 != gameplay_sha:
        raise ValueError("Gameplay add-on differs from the supplied build checksum")
    ue4ss = absolute(ue4ss)
    if object_index_loader is None:
        loader = install_stock._pinned(ue4ss / runtime.CPP_RUNTIME_DLL, install_stock.UE4SS_OFFICIAL[runtime.CPP_RUNTIME_DLL])
    else:
        loader = install_stock._pinned(absolute(object_index_loader), _OBJECT_INDEX_LOADER_SHA256)
        release_bundle._pe(loader, dll=True, name="UE4SS object-index loader")

    scripts = {} if lua_free else {
        Path(name.removeprefix(_SCRIPT_SOURCE)): data for name, data in sources.items()
        if name.startswith(_SCRIPT_SOURCE) and name.removeprefix(_SCRIPT_SOURCE) not in _SOURCE_ONLY_SCRIPTS
    }
    stage = {
        "schema": 1, "game_build": game_build, "stock_files": 1 + len(runtime.STOCK_PACKAGES),
        "mod_version": version,
        "cpp_death_lab": {"runtime": sha256(loader).hexdigest(), "addon": gameplay_sha},
        "lua_files": {name.as_posix(): sha256(release_bundle._normalized(data)).hexdigest()
                      for name, data in scripts.items()},
    }
    if native_only:
        stage["private_native"] = True
    if native_foreground:
        stage["native_foreground"] = True
    if object_index_loader is not None:
        variant = _OBJECT_INDEX_INSTALL
    else:
        variant = _FULL_INSTALL if include_loader else _UPDATE
    if native_foreground:
        variant = variant + "\n\n" + _FOREGROUND_NATIVE
    instructions = (_PRIVATE_NATIVE.format(version=version) if native_only else
                    _START.format(version=version, variant=variant,
                                  upgrade=_FOREGROUND_UPGRADE if native_foreground else _LUA_UPGRADE,
                                  steam=_STEAM_TRIAL if steam_api is not None else ""))
    payload = {_SCRIPTS / name: data for name, data in scripts.items()}
    payload.update((runtime_folder / name.removeprefix(_RUNTIME_SOURCE), data) for name, data in package.items())
    payload.update({
        _BINARIES / runtime.CPP_ADDON_DLL: gameplay,
        _EMBEDDED / "dlls" / "main.dll": embedded,
        _STAGE: _json(stage),
        _README: instructions.encode("ascii"),
    })
    if steam_api is not None:
        redistributable = install_stock._pinned(absolute(steam_api), STEAM_DLL_SHA256)
        release_bundle._pe(redistributable, dll=True, name="Steamworks redistributable")
        payload[STEAM_DLL] = redistributable
    modules = (runtime.CPP_MOD_NAME, install_stage.MOD)
    if not lua_free:
        modules = ("SilverfishCoop", *modules)
    for module in modules:
        payload[_MODS / module / "enabled.txt"] = b""
    if include_loader:
        proxy, license_name = install_stock.PROXY, Path("ue4ss/LICENSE")
        settings = install_stock.SETTINGS
        payload.update({
            _BINARIES / runtime.CPP_RUNTIME_DLL: loader,
            _BINARIES / proxy: install_stock._pinned(ue4ss / proxy, install_stock.UE4SS_OFFICIAL[proxy]),
            _BINARIES / settings: install_stock._pinned(ue4ss / settings, install_stock.UE4SS_OFFICIAL[settings]),
            _BINARIES / license_name: release_bundle._read(ue4ss / license_name, 32 * 1024),
        })

    with TemporaryDirectory(prefix=".resident-drop-", dir=output.parent) as temporary:
        scratch = Path(temporary)
        features, isolated = _features(scratch, stage, payload, loader, proofs)
        if native_only:
            payload[_EMBEDDED / runtime.PRIVATE_NATIVE_DESCRIPTOR] = _json({
                "schema": 1, "shipping_sha256": shipping_sha, "runtime_manifest_sha256": manifest_sha,
                "embedded_addon_sha256": sha256(embedded).hexdigest(), "stage_sha256": sha256(payload[_STAGE]).hexdigest(),
                "features": features,
            })
        else:
            portable = _json({"schema": 1, "shipping_sha256": shipping_sha,
                              "features": features, "isolated_features": isolated})
            payload[_EMBEDDED / _PORTABLE] = portable
            if native_foreground:
                payload[_EMBEDDED / runtime.FOREGROUND_NATIVE_DESCRIPTOR] = _json({
                    "schema": 1, "shipping_sha256": shipping_sha, "runtime_manifest_sha256": manifest_sha,
                    "embedded_addon_sha256": sha256(embedded).hexdigest(), "stage_sha256": sha256(payload[_STAGE]).hexdigest(),
                    "portable_sha256": sha256(portable).hexdigest(), "steam_api_sha256": STEAM_DLL_SHA256,
                })
        archive = scratch / "release.zip"
        layout.write_zip(archive, {path.as_posix(): data for path, data in payload.items()})
        with archive.open("rb") as stream:
            digest = file_digest(stream, "sha256").hexdigest()
        if os.name == "nt":
            archive.rename(output)
        else:
            os.link(archive, output)
    return {"release": version, "revision": revision, "file": str(output), "sha256": digest, "entries": len(payload),
            "include_loader": include_loader, "shipping_sha256": shipping_sha, "game_build": game_build,
            "gameplay_addon_sha256": gameplay_sha, "embedded_addon_sha256": sha256(embedded).hexdigest(),
            "runtime_manifest_sha256": manifest_sha}


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--version", required=True)
    parser.add_argument("--revision", required=True)
    for artifact in ("shipping", "ue4ss", "cpp-addon", "embedded-addon", "embedded-runtime"):
        parser.add_argument("--" + artifact, type=Path, required=True)
    parser.add_argument("--signatures", type=Path, help=argparse.SUPPRESS)
    parser.add_argument("--include-loader", action="store_true", help="include the pinned UE4SS loader")
    parser.add_argument("--cpp-addon-sha256")
    parser.add_argument("--object-index-loader", type=Path, help="bundle the verified UE4SS object-index build")
    parser.add_argument("--steam-api", type=Path, help="include the pinned Windows x64 Valve Steamworks redistributable")
    native_mode = parser.add_mutually_exclusive_group()
    native_mode.add_argument("--native-only", action="store_true", help="build an inert native-only ZIP for private replicas")
    native_mode.add_argument("--native-foreground", action="store_true", help="build a foreground Steam trial without co-op Lua")
    proof_names = sorted(flag.removeprefix("SILVERFISH_COOP_NATIVE_").removesuffix("_PROOF")
                         for flag in runtime.PRIVATE_NATIVE_PROOFS)
    parser.add_argument("--native-proof", choices=proof_names, action="append", default=[])
    try:
        result = assemble(**vars(parser.parse_args()))
    except (CalledProcessError, OSError, ValueError) as error:
        parser.exit(1, f"Drag-and-drop co-op package assembly failed: {error}\n")
    print(json.dumps(result))


if __name__ == "__main__":
    main()

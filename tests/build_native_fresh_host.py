"""Build the private Lua-free fresh-host fixture against the checked rc-99aabfe cache."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from hashlib import file_digest, sha256
import json
import os
from pathlib import Path
import re
from shutil import copyfile
import subprocess
import sys
from zipfile import ZipFile

from bootstrap import embedded_runtime_build


REPO = Path(__file__).resolve().parents[1]
TOOLS = REPO.parent
STOCK = TOOLS.parent / "Runtime/GuestDoorResponsiveness/A"
SHIPPING = STOCK / "SilverFish/Binaries/Win64/SilverFish-Win64-Shipping.exe"
CACHE_REVISION = "99aabfe84eac10d221bb62d19a0479062358abb4"
RELEASE = "add5742fc42ff70e438ed0ce0b5c643c8fbedc4b"
CONFIG = "Game__Shipping__Win64"
LOADER_PIN = "5229451286cd47591b199038faef3f0ba538fee02edbc820f9606acd85c50b8a"
BASE_DLLS = {
    "SilverfishCoopNative": "83f624d613bb68eccdfc25087a80df6178ff466004fbc6b32beadd32542968b3",
    "SilverfishCoopEmbeddedRuntime": "74c7f516691e3459348048493a40f6abfdfb58c54efd1796e298398559d0f543",
}
ACTORS = {
    "native_title_live_pair_actor.py": "_native_title_live_pair_actor_fixture.py",
    "native_fresh_host_actor.py": "_native_fresh_host_actor_fixture.py",
}
BINARIES = "SilverFish/Binaries/Win64/"
EMBEDDED = BINARIES + "ue4ss/Mods/SilverfishCoopEmbeddedRuntime/"
BUILD_NAME = "native-fresh-host-patched.zip"


def digest(path: Path) -> str:
    with path.open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def replace(text: str, old: str, new: str) -> str:
    if text.count(old) != 1:
        raise ValueError(f"Expected one build anchor: {old!r}")
    return text.replace(old, new, 1)


def git(cwd: Path, *args: str, env=None) -> str:
    return subprocess.check_output(["git", "--no-replace-objects", *args], cwd=cwd, env=env, text=True).strip()


def crossroads_creator(observatory=False, scav_bar=False) -> bytes:
    # After the stock creator has written the disposable save and the guest
    # branch has returned, select the requested side of the Observatory exit.
    src = subprocess.check_output(["git", "show", f"{RELEASE}:native/stock_creator.cpp"], cwd=REPO).decode()
    anchor = "        const auto destination = attempt.resolve(target);"
    arrival = "Shop_ScavBar_P" if scav_bar else "Observitory_P" if observatory else "CrossRoads_P"
    src = replace(src, anchor, """
        const auto prepared = save::observe_creator_save(world, attempt.scope);
        auto* level = prepared ? field<U::FStrProperty>(prepared->save, STR("Level")) : nullptr;
        auto* entrance = prepared ? field<U::FStrProperty>(prepared->save, STR("Entrance")) : nullptr;
        if (!level || !entrance || target_leaf != "Tut_Dock_P")
        {
            return_to_title(attempt, world, Stage::failed, "Private map start unavailable");
            return;
        }
        level->SetPropertyValueInContainer(prepared->save, U::FString{STR("CrossRoads_P")});
        entrance->SetPropertyValueInContainer(prepared->save, U::FString{STR("Obsv_Etr")});
        const auto destination = attempt.resolve("/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P");""".replace("CrossRoads_P", arrival))
    if scav_bar:
        src = replace(src, "Maps_OverWorld/Shop_ScavBar_P", "Maps_SafeZones/Shop_ScavBar_P")
        src = replace(src, 'STR("Obsv_Etr")', 'STR("Bar_Slums")')
    return replace(src, "leaf(std::string_view{*destination}) != target_leaf",
                   'leaf(std::string_view{*destination}) != "' + arrival + '"').encode()


def fixture_inputs(crossroads=False, observatory=False, robot=False, scav_bar=False) -> dict[str, bytes]:
    files = {f"tools/silverfish/{target}": (REPO / "tests" / source).read_bytes()
             for source, target in ACTORS.items()}
    files["native/native_fresh_host_avatar.cpp.inc"] = (
        REPO / "tests/fixtures/native_fresh_host_avatar.cpp.inc").read_bytes()
    files["native/native_review_capture.cpp.inc"] = (
        REPO / "tests/fixtures/native_review_capture.cpp.inc").read_bytes()
    if not (crossroads or observatory or scav_bar):
        # Reuse the private stock board's actual row selection and delegates.
        # Stop before its synthetic photo-objective completion helper.
        board = (REPO / "tests/fixtures/native_stock_board.cpp.inc").read_text(encoding="utf-8-sig")
        actions = board[board.index("    namespace board_calls"):board.index("    constexpr auto stock_simmi_path")]
        actions += board[board.index("    std::optional<std::array<std::string_view, 8>> stock_board_state"):
                         board.index("    std::string stock_board_mark_photo")]
        actions += board[board.index("    constexpr auto stock_dialogue_menu"):board.index("    bool stock_board_fixture_enabled")]
        files["native/native_campaign_board.cpp.inc"] = actions.encode()
        files["native/native_campaign_route.cpp.inc"] = (
            REPO / "tests/fixtures/native_campaign_route.cpp.inc").read_bytes()
    if observatory:
        avatar = "native/native_fresh_host_avatar.cpp.inc"
        files[avatar] = files[avatar].replace(b"CrossRoads_P", b"Observitory_P")
    if scav_bar:
        avatar = "native/native_fresh_host_avatar.cpp.inc"
        files[avatar] = files[avatar].replace(b"Maps_OverWorld/CrossRoads_P", b"Maps_SafeZones/Shop_ScavBar_P")
        unit = "native/shop_view.cpp"
        files[unit] = b"\n".join((subprocess.check_output(["git", "show", f"{RELEASE}:{unit}"], cwd=REPO),
                                  (REPO / "tests/fixtures/native_merchant_split.cpp.inc").read_bytes(),
                                  (REPO / "tests/fixtures/native_merchant_pair.cpp.inc").read_bytes()))
    if crossroads or observatory or scav_bar:
        files["native/stock_creator.cpp"] = crossroads_creator(observatory, scav_bar)
        wipe = subprocess.check_output(["git", "show", f"{RELEASE}:native/inventory_wipe.cpp"], cwd=REPO)
        files["native/inventory_wipe.cpp"] = wipe + b"\n" + (REPO / "tests/fixtures/native_pair_wipe.cpp.inc").read_bytes()
        items = subprocess.check_output(["git", "show", f"{RELEASE}:native/guest_item.cpp"], cwd=REPO)
        contact = (REPO / "tests/fixtures/native_crossroads_host_hit.cpp.inc").read_text(encoding="utf-8-sig")
        files["native/guest_item.cpp"] = items + b"\n" + contact.encode()
        # Set the guest editor's choice at capture. The normal encoder,
        # catalogue, admission, save and movement paths still have to agree.
        profile = subprocess.check_output(["git", "show", f"{RELEASE}:native/stock_guest_profile.cpp"], cwd=REPO).decode()
        anchor = "    const auto recipe = route == Route::preset ? starting_preset(editor) : starting_kit(editor);"
        files["native/stock_guest_profile.cpp"] = replace(profile, anchor, """
    const auto selected = character(save);
    if (route != Route::custom || !selected) return {};
    auto* array = field<U::FArrayProperty>(selected->type, traits_field);
    auto* element = name_element(array);
    const U::FName jump{STR("DoubleJump"), U::FNAME_Find};
    if (!element || jump.IsNone()) return {};
    U::FScriptArrayHelper effects(array, array->ContainerPtrToValuePtr<void>(selected->data));
    effects.EmptyValues();
    for (int i = 0; i < 3; ++i)
        element->SetPropertyValue(effects.GetRawPtr(effects.AddValue()), jump);
""" + anchor).encode()
        npc = subprocess.check_output(["git", "show", f"{RELEASE}:native/campaign_npc.cpp"], cwd=REPO)
        population = (REPO / "tests/fixtures/native_crossroads_population.cpp.inc").read_text(encoding="utf-8-sig")
        files["native/campaign_npc.cpp"] = npc + b"\n" + population.encode()
        # Use the same one-projectile fixture with enough rounds for the entire visit.
        primary = subprocess.check_output(["git", "show", f"{RELEASE}:native/guest_primary_input.cpp"], cwd=REPO).decode()
        # Only place the private camera and muzzle. Let the stock projectile
        # collision (not a scripted hit report) identify the remote player.
        primary = replace(primary, "const auto actor = native_guest_item::shared_contact_identity(target);",
                          """const auto player = native_guest_melee::player_contact_identity(target);
            const auto actor = player.empty() ? native_guest_item::shared_contact_identity(target) : player;""")
        primary = replace(primary, "(!environment && !active_npc)", "(player.empty() && !environment && !active_npc)")
        primary = replace(primary, "if (aimed.muzzle && aimed.contact && aimed.contact_actor == actor)",
                          """if (!player.empty() && aimed.muzzle)
                    {
                        lane = FixtureLane{*aimed.muzzle, {center.X(), center.Y(), center.Z() + height}};
                        return true;
                    }
                    if (aimed.muzzle && aimed.contact && aimed.contact_actor == actor)""")
        files["native/guest_primary_input.cpp"] = replace(primary, "Wep_RustyPistol.Wep_RustyPistol_C",
                                                         "Wep_BattleRifle_01.Wep_BattleRifle_01_C").encode()
        files["native/native_crossroads.cpp.inc"] = b"\n".join(
            (REPO / "tests/fixtures" / source).read_bytes()
            for source in ("native_crossroads_ammo.cpp.inc", "native_crossroads.cpp.inc"))
        # Enable the existing Enhanced Input hold driver only in this disposable actor build.
        unit = "native/interaction_input.cpp"
        files[unit] = b"#define SILVERFISH_PRIVATE_CRATE_INPUT_TIMING 1\n" + subprocess.check_output(
            ["git", "show", f"{RELEASE}:{unit}"], cwd=REPO)
        # Exercise the real observer mesh as well as the stock clip. Override
        # the presentation descriptor only in this isolated fixture.
        equipment = "native/resident_avatar_equipment.cpp"
        model = subprocess.check_output(["git", "show", f"{RELEASE}:{equipment}"], cwd=REPO).decode()
        model = replace(model, "void equipment::sync(U::UWorld* world, const appearance::Descriptor& descriptor,",
                        (REPO / "tests/fixtures/native_equipment_review.cpp.inc").read_text(encoding="utf-8-sig") +
                        """void equipment::sync(U::UWorld* world, const appearance::Descriptor& original,""")
        model = replace(model, "    const resident_avatar_view::Components& avatar, bool between_samples)\n{",
                        """    const resident_avatar_view::Components& avatar, bool between_samples)
{
    auto descriptor = original;
    const auto step = pair_review_step();
    if (!step.empty() && step != "end")
    {
        descriptor.look.held_class = "/Game/Classes/Weapons/Wep_BattleRifle_01.Wep_BattleRifle_01_C";
        descriptor.look.held_kind = appearance::Held::long_gun;
    }
    if (step == "pistol" || step == "offhand")
    {
        descriptor.look.held_class = "/Game/Classes/Weapons/Wep_RustyPistol.Wep_RustyPistol_C";
        descriptor.look.held_kind = appearance::Held::handgun;
    }
    if (step.starts_with("melee"))
    {
        descriptor.look.held_class = "/Game/Classes/Weapons/MeleeWeapons/MeleeWep_OldPipe.MeleeWep_OldPipe_C";
        descriptor.look.held_kind = appearance::Held::utility;
    }
    if (pair_binoculars())
    {
        descriptor.look.held_class = silverfish::resident_avatar_motion::binoculars;
        descriptor.look.held_kind = appearance::Held::optic;
    }""")
        files[equipment] = model.encode()
        motion = "native/resident_avatar_motion.cpp"
        code = subprocess.check_output(["git", "show", f"{RELEASE}:{motion}"], cwd=REPO).decode()
        fixture = (REPO / "tests/fixtures/native_animation_review.cpp.inc").read_text(encoding="utf-8-sig")
        code = replace(code, "animate(*pose, *rig, peer, now);", "review_pose(*pose, *rig, peer, now);")
        files[motion] = replace(code, "bool motion::valid(", fixture + "\nbool motion::valid(").encode()
    if robot:
        # Reuse the moving NPC probe and existing command names. Only change
        # the private target recipe and equipment. Start the host one round
        # behind so a stale count cannot silently drop every subsequent hit.
        avatar = "native/native_fresh_host_avatar.cpp.inc"
        files[avatar] = files[avatar].replace(b"MeleeWep_OldPipe", b"MeleeWep_CombatKnife").replace(
            b"melee_slot ? 0 : encounter_rounds", b"melee_slot ? 0 : encounter_rounds - int(host)")
        scene = "native/native_crossroads.cpp.inc"
        files[scene] = files[scene].replace(b"WildBoar", b"Survivor_Worker")
        recipe = 'STR("/Game/Classes/Libraries/DataAssets/Squads/Monsters/Surv_Workers.Surv_Workers")'
        files["native/campaign_npc.cpp"] = npc + b"\n" + replace(population, "boar_squads[0]", recipe).encode()
    return files


def source_overlay(output: Path, inputs: dict[str, bytes]) -> tuple[Path, str]:
    source = Path.home() / ".codex/worktrees" / output.name / "silverfish-coop"
    git(REPO, "worktree", "add", "--detach", str(source), RELEASE)
    for relative, contents in inputs.items():
        (source / relative).write_bytes(contents)

    startup = source / "tools/silverfish/embedded_startup.py"
    text = startup.read_text(encoding="utf-8")
    text = replace(text, "    await TitleSession(title.bridge, plans, resident=True, title_saved_directory=saved,",
                   "    supervisor = TitleSession(title.bridge, plans, resident=True, title_saved_directory=saved,")
    tail = "                       profile_avatars=profile_avatars, native_forms=forms, selectable_roles=title.selectable_roles).run()"
    text = replace(text, tail, tail.removesuffix(".run()") + "\n"
                   "    from ._native_fresh_host_actor_fixture import install\n\n"
                   "    async with install(supervisor, title, forms):\n"
                   "        await supervisor.run()")
    startup.write_text(text, encoding="utf-8", newline="\n")

    bridge = source / "native/local_bridge.cpp"
    text = bridge.read_text(encoding="utf-8")
    weak_object = "#include <Unreal/FWeakObjectPtr.hpp>"
    text = replace(text, weak_object, "#include <Unreal/CoreUObject/UObject/FStrProperty.hpp>\n"
                   "#include <Unreal/FSoftObjectPath.hpp>\n" + weak_object)
    # Insert the probe at the captured-input boundary. The original local preview,
    # pending cache, wire encoder, host dispatch and echo remain in the path.
    presses = "    void publish_resident_stock_presses("
    begin = text.index(presses)
    end = text.index("    std::string resident_melee_body", begin)
    body = text[begin:end]
    body = replace(body, "std::string& shop_event)",
                   "std::string& shop_event, const door_input::ResidentPress* scripted = nullptr)")
    body = replace(body, "const auto press = door_input::peek_resident_interaction();",
                   "const auto press = scripted ? std::optional{*scripted} : door_input::peek_resident_interaction();")
    body = replace(body, "if (!door_input::consume_resident_interaction(press->sequence)) return;\n        }",
                   "if (scripted || !door_input::consume_resident_interaction(press->sequence)) return;\n        }")
    text = text[:begin] + body + text[end:]
    signature = "    silverfish::native_save_scope::TitleResult run_resident_host(NativeCommand action,"
    if "native/native_campaign_route.cpp.inc" in inputs:
        text = "#define SILVERFISH_TEST_CAMPAIGN 1\n#include <Unreal/UObjectGlobals.hpp>\n" + text
    if "native/stock_creator.cpp" in inputs:
        text = "#define SILVERFISH_TEST_CROSSROADS 1\n#include \"enemy_loot.hpp\"\n#include <Unreal/UObjectGlobals.hpp>\n" + text
        text = replace(text, "auto intent = door_input::captured_resident_door(press->sequence)",
                       "auto intent = scripted ? door::from_press(seat, press->component) : door_input::captured_resident_door(press->sequence)")
    if "native/shop_view.cpp" in inputs:
        text = ("#define SILVERFISH_TEST_MERCHANT 1\n"
                "std::string pair_merchant(RC::Unreal::UWorld*, RC::Unreal::UObject*, RC::Unreal::UObject*, "
                "bool, std::string_view, std::string_view);\n") + text
    if "native/native_crossroads.cpp.inc" in inputs:
        text = ("namespace silverfish::native_interaction_input {\n"
                "std::string_view probe_resident_revive_fixture(RC::Unreal::UObject*,RC::Unreal::UObject*);\n"
                "bool inject_resident_revive_fixture(RC::Unreal::UObject*,bool);\n"
                "std::string_view resident_revive_fixture_status(RC::Unreal::UObject*); }\n") + text
        text = "#include <Unreal/UObjectGlobals.hpp>\n#include <Unreal/AActor.hpp>\nstd::string pair_animation(std::string_view);\nstd::string pair_wipe_chooser(RC::Unreal::UWorld*, bool);\nbool crossroads_spawn(RC::Unreal::UWorld*, bool);\nbool crossroads_host_contact(RC::Unreal::AActor*, RC::Unreal::AActor*);\n" + text
    text = replace(text, signature, '    #include "native_review_capture.cpp.inc"\n'
                   '    #include "native_fresh_host_avatar.cpp.inc"\n\n' + signature)
    dispatch = "                dispatch_native_command(engine);"
    text = replace(text, dispatch, dispatch + "\n                review_video::tick(engine);")
    if "native/native_campaign_route.cpp.inc" in inputs:
        text = replace(text, "                review_video::tick(engine);",
                       "                fresh_host_avatar::campaign_route::step(engine);\n                review_video::tick(engine);")
    run_creator = "            return silverfish::native_stock_creator_fixture::run(startup::command_world(engine), scope, value[3]);"
    text = replace(text, run_creator,
                   "            auto* world = startup::command_world(engine);\n"
                   '            if (value[3].starts_with("fresh-avatar-"))\n'
                   "                return stock_fresh_host_avatar_fixture(world, scope, value[3]);\n"
                   "            return silverfish::native_stock_creator_fixture::run(world, scope, value[3]);")
    guest_gate = "        ((resident_guest && !resident_guest_command(native_action) && !resident_clock && !resident_health"
    text = replace(text, guest_gate,
                   guest_gate.replace("&& !resident_clock", "&& !fresh_avatar_probe && !resident_clock"))
    owner_gate = "    if (native_action != NativeCommand::campaign_map_package &&\n"
    text = replace(text, owner_gate,
                   "    const bool fresh_avatar_probe = native_action == NativeCommand::resident_host_creator_fixture &&\n"
                   '        timing_fixture_enabled() && header.find("\\tfresh-avatar-") != header.npos;\n'
                   + owner_gate)
    bridge.write_text(text, encoding="utf-8", newline="\n")

    # The runtime builder verifies files against a Git object. This commit stays detached.
    build_time = git(REPO, "show", "-s", "--format=%cI", RELEASE)
    provenance = {**os.environ, "GIT_AUTHOR_NAME": "Silverfish Co-op fixtures", "GIT_AUTHOR_EMAIL": "fixture@localhost",
                  "GIT_COMMITTER_NAME": "Silverfish Co-op fixtures", "GIT_COMMITTER_EMAIL": "fixture@localhost",
                  "GIT_AUTHOR_DATE": build_time, "GIT_COMMITTER_DATE": build_time}
    git(source, "add", "--", *inputs, "tools/silverfish/embedded_startup.py", "native/local_bridge.cpp")
    git(source, "-c", "commit.gpgsign=false", "commit", "-m", "Build the private fresh-host test fixture", env=provenance)
    return source, git(source, "rev-parse", "HEAD")


def cache_setting(cache: Path, name: str) -> str:
    matches = re.findall(rf"^{re.escape(name)}:[^=]+=(.*)$", cache.read_text(encoding="utf-8"), re.MULTILINE)
    if len(matches) != 1:
        raise ValueError(f"Missing unique {name} in {cache}")
    return matches[0]


def tool_response(output: Path, stage: str, tool: str, args: str, *, cwd: Path, dev_shell: Path) -> None:
    rsp = output / f"{stage}.rsp"
    rsp.write_text(args + "\n", encoding="utf-8", newline="\n")
    cmd = output / f"{stage}.cmd"
    cmd.write_text(f'@echo off\ncall "{dev_shell}" -arch=x64 -host_arch=x64\n'
                   f'if errorlevel 1 exit /b %errorlevel%\n{tool}.exe @"%~dp0{rsp.name}"\n'
                   'exit /b %errorlevel%\n', encoding="utf-8")
    env = {key: value for key, value in os.environ.items() if key.upper() not in {"CL", "_CL_", "LINK", "_LINK_"}}
    log = output / f"{stage}.log"
    with log.open("wb") as stream:
        status = subprocess.run(["cmd.exe", "/d", "/c", str(cmd)], cwd=cwd, env=env, stdout=stream,
                                stderr=subprocess.STDOUT)
    if status.returncode:
        raise RuntimeError(f"{tool} failed. See {log}\n" + log.read_text(encoding="utf-8", errors="replace")[-6000:])


def compile_unit(entry: dict, source: Path, output: Path, cache: Path, dev_shell: Path, *, manifest=None) -> Path:
    original = Path(entry["file"])
    name = original.stem
    args = entry["command"].split(".exe", 1)[1].lstrip()
    args = replace(args, f'"{original}"', f'"{source}"')
    compiler_output = output / f"{name}.obj"
    for option, destination in (("Fo", compiler_output), ("Fd", output / f"{name}.pdb")):
        args, count = re.subn(rf"/{option}\S+", lambda _: f'/{option}"{destination}"', args)
        if count != 1:
            raise ValueError(f"Expected exactly one {option} option for {original}")
    if manifest is not None:
        old = cache_setting(cache / "CMakeCache.txt", "SILVERFISH_RUNTIME_MANIFEST_SHA256")
        args = replace(args, old, manifest)
    tool_response(output, name, "cl", args, cwd=cache, dev_shell=dev_shell)
    return compiler_output


def native_build(cache: Path, source: Path, output: Path, manifest: str, revision: str) -> dict[str, Path]:
    # Relink every changed translation unit and both revision stamps.
    changed = set(git(source, "diff", "--name-only", CACHE_REVISION, revision, "--", "native").splitlines())
    if "native/anomaly_stock_explosion.inc" in changed:
        changed.add("native/anomaly_fields.cpp")
    if changed & {"native/resident_wipe_inventory.inc", "native/resident_wipe_inventory.hpp"}:
        changed.add("native/inventory_wipe.cpp")
    if "native/party_hud_surface.inc" in changed:
        changed.add("native/title_surface.cpp")
    if "native/stock_power.hpp" in changed:
        changed |= {"native/stock_power.cpp", "native/anomaly_fields.cpp", "native/interaction_input.cpp",
                    "native/loot_crate_input.cpp", "native/local_bridge.cpp"}
    extra_units = (
        "native/transport_items.cpp", "native/loot_crate_input.cpp", "native/shop_view.cpp",
        "native/title_surface.cpp", "native/session_exit_input.cpp", "native/stock_creator.cpp", "native/stock_rest.cpp",
        "native/resident_avatar_motion.cpp", "native/resident_avatar_equipment.cpp", "native/anomaly_fields.cpp", "native/inventory_wipe.cpp",
        "native/stock_guest_profile.cpp", "native/campaign_npc.cpp", "native/host_guest_save.cpp",
        "native/guest_melee.cpp", "native/stock_power.cpp", "native/shared_loot.cpp", "native/interaction_input.cpp",
        "native/guest_join.cpp", "native/stock_prop_motion.cpp", "native/resident_party_view.cpp",
        "native/guest_item.cpp", "native/guest_primary_input.cpp", "native/guest_clock.cpp",
    )
    if "native/resident_avatar_motion.hpp" in changed:
        changed |= {"native/resident_avatar_motion.cpp", "native/resident_avatar_equipment.cpp"}
    if "native/resident_avatar_weapon_cycle.inc" in changed:
        changed.add("native/resident_avatar_equipment.cpp")
    if changed & {"native/resident_party_markers.inc", "native/title_surface.hpp"}:
        changed |= {"native/resident_party_view.cpp", "native/title_surface.cpp"}
    if changed - {*extra_units, "native/stock_power.hpp", "native/resident_wipe_inventory.inc", "native/resident_wipe_inventory.hpp",
                  "native/party_hud_surface.inc", "native/resident_party_markers.inc", "native/title_surface.hpp", "native/resident_avatar_motion.hpp", "native/resident_avatar_motion_wire.cpp.inc",
                  "native/resident_avatar_weapon_cycle.inc", "native/resident_avatar_wire.cpp.inc", "native/anomaly_stock_explosion.inc", "native/local_bridge.cpp",
                  "native/native_crossroads.cpp.inc", "native/native_fresh_host_avatar.cpp.inc",
                  "native/native_campaign_route.cpp.inc", "native/native_campaign_board.cpp.inc", "native/campaign_escape.hpp",
                  "native/resident_wipe_bridge.cpp.inc", "native/guest_join.hpp", "native/resident_avatar_equipment.hpp", "native/resident_avatar_consumable.inc",
                  "native/guest_item.hpp", "native/native_review_capture.cpp.inc",
                  "native/embedded_runtime/embedded_runtime.cpp"}:
        raise ValueError("Native sources diverged from the pinned object cache")
    cmake = cache / "CMakeCache.txt"
    if cache_setting(cmake, "SILVERFISH_RELEASE_REVISION") != CACHE_REVISION:
        raise ValueError("CMake build does not use the pinned public source revision")
    for target, expected in BASE_DLLS.items():
        if digest(cache / CONFIG / target / "main.dll") != expected:
            raise ValueError(f"The cached baseline {target} does not match rc-99aabfe")
    ninja = cache_setting(cmake, "CMAKE_MAKE_PROGRAM")
    cl = Path(cache_setting(cmake, "CMAKE_CXX_COMPILER"))
    dev_shell = next((parent / "Common7/Tools/VsDevCmd.bat" for parent in cl.parents
                      if (parent / "Common7/Tools/VsDevCmd.bat").is_file()), None)
    if dev_shell is None:
        raise FileNotFoundError(f"No Visual Studio x64 environment was found for {cl}")
    entries = json.loads((cache / "compile_commands.json").read_bytes())

    def relink(target: str, relative: str, component: str) -> tuple[str, Path]:
        directory = output / component
        directory.mkdir()
        unit = source / relative
        match, = (entry for entry in entries if Path(entry["file"]).name == unit.name)
        compiled = compile_unit(match, unit, directory, cache, dev_shell,
                                manifest=manifest if component == "embedded" else None)

        rebuilt = [(match, compiled)]
        if component == "gameplay":
            # Every unit has its own response file, log, object and PDB.
            # Keep the link order deterministic while building a grouped run.
            def rebuild(relative_extra):
                extra = source / relative_extra
                entry, = (row for row in entries if Path(row["file"]).name == extra.name)
                return entry, compile_unit(entry, extra, directory, cache, dev_shell)

            with ThreadPoolExecutor(max_workers=4) as units:
                rebuilt.extend(units.map(rebuild, (name for name in extra_units if name in changed)))

        # Stamp the private source revision into the two private DLLs.
        provenance_name = f"{target}_provenance.cpp"
        stamp, = (entry for entry in entries if Path(entry["file"]).name == provenance_name)
        template = Path(stamp["file"]).read_text(encoding="utf-8")
        provenance = directory / provenance_name
        provenance.write_text(replace(template, CACHE_REVISION, revision), encoding="utf-8", newline="\n")
        stamp_obj = compile_unit(stamp, provenance, directory, cache, dev_shell)

        rule = f"CXX_SHARED_LIBRARY_LINKER__{target}_{CONFIG}"
        command, = json.loads(subprocess.check_output([ninja, "-C", str(cache), "-t", "compdb", "-x", rule]))
        args = command["command"].split("link.exe /nologo ", 1)[1].removesuffix(' && cd ."')
        for entry, obj in [*rebuilt, (stamp, stamp_obj)]:
            args = replace(args, entry["output"], f'"{obj}"')
        for option, filename in (("out", "main.dll"), ("implib", "main.lib"), ("pdb", "main.pdb")):
            args, count = re.subn(rf"/{option}:\S+", lambda _: f'/{option}:"{directory / filename}"', args)
            if count != 1:
                raise ValueError(f"Expected exactly one {option} option for {target}")
        tool_response(directory, "link", "link", args, cwd=cache, dev_shell=dev_shell)
        return component, directory / "main.dll"

    with ThreadPoolExecutor(max_workers=2) as pool:
        jobs = [pool.submit(relink, "SilverfishCoopNative", "native/local_bridge.cpp", "gameplay"),
                pool.submit(relink, "SilverfishCoopEmbeddedRuntime", "native/embedded_runtime/embedded_runtime.cpp", "embedded")]
        return dict(job.result() for job in jobs)


def package(output: Path, source: Path, revision: str, runtime: Path, libraries: dict[str, Path]) -> dict:
    official = TOOLS / "UE4SS-v4.0.0/UE4SS_v4.0.0"
    patched = TOOLS / "InteractionLatencyBuild/loader-map-hook-isolation/UE4SS.dll"
    if digest(patched) != LOADER_PIN:
        raise ValueError("The loader does not match the public patched UE4SS pin")
    loader = output / "loader"
    (loader / "ue4ss").mkdir(parents=True)
    for relative in ("dwmapi.dll", "ue4ss/UE4SS-settings.ini", "ue4ss/LICENSE"):
        copyfile(official / relative, loader / relative)
    copyfile(patched, loader / "ue4ss/UE4SS.dll")

    # Use the private packager with the exact public loader pin in this subprocess only.
    packer = ("from bootstrap import resident_drop as pack; "
              "pack.install_stock.UE4SS_OFFICIAL = pack.install_stock.UE4SS_OFFICIAL.copy(); "
              f"pack.install_stock.UE4SS_OFFICIAL[pack.runtime.CPP_RUNTIME_DLL] = {LOADER_PIN!r}; pack.main()")
    archive = output / BUILD_NAME
    command = [sys.executable, "-B", "-c", packer, "--output", str(archive),
               "--version", f"private-fresh-host-{RELEASE[:7]}", "--revision", revision,
               "--shipping", str(SHIPPING), "--ue4ss", str(loader), "--include-loader", "--native-only",
               "--cpp-addon", str(libraries["gameplay"]), "--embedded-addon", str(libraries["embedded"]),
               "--embedded-runtime", str(runtime)]
    env = {**os.environ, "PYTHONPATH": str(runtime / "site-packages")}
    record = json.loads(subprocess.check_output(command, cwd=source, env=env))
    with ZipFile(archive) as bundle:
        boot = json.loads(bundle.read(EMBEDDED + "resident-native-only.json"))
        stage_bytes = bundle.read("SilverFish/silverfish-coop-stage.json")
        stage = json.loads(stage_bytes)
        native_loader = sha256(bundle.read(BINARIES + "ue4ss/UE4SS.dll")).hexdigest()
        if native_loader != LOADER_PIN or stage["cpp_death_lab"]["runtime"] != LOADER_PIN:
            raise ValueError("Private package contains a mismatched loader")
        if boot["stage_sha256"] != sha256(stage_bytes).hexdigest():
            raise ValueError("Private package contains a mismatched stage digest")
        if not stage["private_native"] or stage["lua_files"] or any(n.endswith(".lua") for n in bundle.namelist()):
            raise ValueError("Private package is not Lua-free")
        if boot["runtime_manifest_sha256"] != record["runtime_manifest_sha256"] or record["sha256"] != digest(archive):
            raise ValueError("Private package metadata differs from the generated archive")
    return {**record, "base_revision": RELEASE, "loader_sha256": LOADER_PIN}


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    maps = parser.add_mutually_exclusive_group()
    maps.add_argument("--scav-bar", action="store_true", help="Exercise the stock shop split popup and receipt")
    maps.add_argument("--observatory", action="store_true", help="Check an authored Observatory NPC")
    maps.add_argument("--crossroads", action="store_true", help="Use the private Crossroads arrival")
    parser.add_argument("--robot", action="store_true", help="Use worker robots, a knife and stale guest ammo on Crossroads")
    parser.add_argument("--output", required=True, type=Path, help="new private build directory in project Tools")
    parser.add_argument("--cache", default=TOOLS / "NativeRC-e577883", type=Path, help="existing exact rc-99aabfe CMake cache")
    args = parser.parse_args()
    if args.robot and not args.crossroads:
        parser.error("--robot requires --crossroads")
    output = args.output.resolve()
    if output.parent != TOOLS or not re.fullmatch(r"[A-Za-z0-9_-]+", output.name):
        parser.error("use a new child directory of the project Tools folder")
    output.mkdir()
    source, revision = source_overlay(output, fixture_inputs(args.crossroads, args.observatory, args.robot, args.scav_bar))
    runtime = output / "runtime"
    manifest = embedded_runtime_build.build(TOOLS / "EmbeddedRuntimePackageProbe/upstream", source, revision, runtime)
    print(f"Built private Python worker {revision}", flush=True)
    libraries = native_build(args.cache.resolve(strict=True), source, output, manifest, revision)
    print("Linked private native gameplay and embedded DLLs", flush=True)
    record = package(output, source, revision, runtime, libraries)
    record["crossroads"] = args.crossroads
    record["robot"] = args.robot
    record["observatory"] = args.observatory
    record["scav_bar"] = args.scav_bar
    record["source_checkout"] = str(source)
    report = json.dumps(record, sort_keys=True, indent=2) + "\n"
    (output / "package.json").write_text(report, encoding="utf-8")
    print(report, end="", flush=True)


if __name__ == "__main__":
    main()

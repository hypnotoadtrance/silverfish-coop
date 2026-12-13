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
RELEASE = "a844d04a8f29ae63e985cda6b84708cb6e98707f"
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


def fixture_inputs() -> dict[str, bytes]:
    files = {f"tools/silverfish/{target}": (REPO / "tests" / source).read_bytes()
             for source, target in ACTORS.items()}
    files["native/native_fresh_host_avatar.cpp.inc"] = (
        REPO / "tests/fixtures/native_fresh_host_avatar.cpp.inc").read_bytes()
    files["native/native_review_capture.cpp.inc"] = (
        REPO / "tests/fixtures/native_review_capture.cpp.inc").read_bytes()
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
    text = replace(text, signature, '    #include "native_review_capture.cpp.inc"\n'
                   '    #include "native_fresh_host_avatar.cpp.inc"\n\n' + signature)
    dispatch = "                dispatch_native_command(engine);"
    text = replace(text, dispatch, dispatch + "\n                review_video::tick(engine);")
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
    if changed - {"native/local_bridge.cpp", "native/title_surface.cpp", "native/native_fresh_host_avatar.cpp.inc",
                  "native/native_review_capture.cpp.inc", "native/embedded_runtime/embedded_runtime.cpp"}:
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
        if component == "gameplay" and "native/title_surface.cpp" in changed:
            title = source / "native/title_surface.cpp"
            title_entry, = (entry for entry in entries if Path(entry["file"]).name == title.name)
            rebuilt.append((title_entry, compile_unit(title_entry, title, directory, cache, dev_shell)))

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
    parser.add_argument("--output", required=True, type=Path, help="new private build directory in project Tools")
    parser.add_argument("--cache", default=TOOLS / "NativeRC-e577883", type=Path, help="existing exact rc-99aabfe CMake cache")
    args = parser.parse_args()
    output = args.output.resolve()
    if output.parent != TOOLS or not re.fullmatch(r"[A-Za-z0-9_-]+", output.name):
        parser.error("use a new child directory of the project Tools folder")
    output.mkdir()
    source, revision = source_overlay(output, fixture_inputs())
    runtime = output / "runtime"
    manifest = embedded_runtime_build.build(TOOLS / "EmbeddedRuntimePackageProbe/upstream", source, revision, runtime)
    print(f"Built private Python worker {revision}", flush=True)
    libraries = native_build(args.cache.resolve(strict=True), source, output, manifest, revision)
    print("Linked private native gameplay and embedded DLLs", flush=True)
    record = package(output, source, revision, runtime, libraries)
    record["source_checkout"] = str(source)
    report = json.dumps(record, sort_keys=True, indent=2) + "\n"
    (output / "package.json").write_text(report, encoding="utf-8")
    print(report, end="", flush=True)


if __name__ == "__main__":
    main()

"""Verify stock solo and co-op save routing in one isolated Windows title process."""

import argparse
import asyncio
from hashlib import file_digest
import json
import os
from pathlib import Path
import subprocess
import sys
import uuid

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from live_multi_smoke import saved_hashes
from tools.silverfish import native_host_save, native_title_entry, runtime, udp_ownership
from tools.silverfish.campaign import CampaignStore
from tools.silverfish.travel import CROSSROADS, OBSERVATORY
from tools.silverfish.win_job import GameProcess


MOD = "SameProcessSaveProof"
SLOT = "SameProcessCanary.sav"
SCOPE = "a" * 32
OTHER_SCOPE = "b" * 32


def _install_fixture(game: Path) -> None:
    mods = game.parent / "ue4ss/Mods"
    mods.mkdir(exist_ok=True)
    if mods.resolve(strict=True) != mods or any(path.name not in {MOD, "mods.txt"} for path in mods.iterdir()):
        raise ValueError("Use only the dedicated stock replica for this fixture")
    script = mods / MOD / "Scripts/main.lua"
    activation = mods / "mods.txt"
    tests = Path(__file__).resolve().parent
    expected = (tests / "fixtures/same_process_save.lua").read_bytes()
    modules = tests.parent / "mod/SilverfishCoop/Scripts"
    dependencies = ("native_save_scope.lua", "world_seed.lua", "zone_maps.lua", "authored_zone_maps.lua")
    for path in (script, activation, *(script.with_name(name) for name in dependencies)):
        if path.resolve() != path or (path.exists() and path.stat().st_nlink != 1):
            raise ValueError("The fixture activation and script must be ordinary files")
    if activation.exists() and activation.read_bytes() != b"SameProcessSaveProof : 1\n":
        raise ValueError("The stock replica already has a different mods list")
    script.parent.mkdir(parents=True, exist_ok=True)
    script.write_bytes(expected)
    for name in dependencies:
        script.with_name(name).write_bytes((modules / name).read_bytes())
    activation.write_bytes(b"SameProcessSaveProof : 1\n")


def _read_proof(path: Path) -> dict:
    header, *lines = path.read_text(encoding="utf-8").splitlines()
    state, _, message = header.partition("\t")
    result = {"fixture_state": state, "fixture_message": message, "calls": {}}
    for line in lines:
        mode, call, quantity = line.split("\t")
        result["calls"].setdefault(mode, {})[call] = int(quantity)
    return result


def same_process_save_overlay(source: str) -> str:
    """Arm the scoped save fixture from the private installed Lua state."""
    anchor = '    if command == "native-save-scope-select" or command == "native-save-scope-release" then\n'
    if source.count(anchor) != 1:
        raise ValueError("The private save scope command anchor changed")
    action = '''    if type(SilverfishRecordSameProcessLuaGuestCommand) == "function" then
        SilverfishRecordSameProcessLuaGuestCommand(fields, native_save_scope.selected())
    end

    if command == "native-save-lifecycle-proof" then
        local context = role == "idle" and native_title_entry.probe(state, current_phase)
        if #fields ~= 3 or not context or type(SilverfishReadSameProcessSaveLifecycle) ~= "function" then
            error("Read the private native save lifecycle at an unscoped stock title", 0)
        end
        return SilverfishReadSameProcessSaveLifecycle(context.world, fields[3])
    end

    if command == "native-host-capture-route-proof" then
        if #fields ~= 4 or role ~= "idle" or not native_title_entry.probe(state, current_phase)
            or type(SilverfishReadSameProcessHostCapture) ~= "function" then
            error("Read the private host capture at an unscoped stock title", 0)
        end
        return SilverfishReadSameProcessHostCapture(fields[3], fields[4])
    end

    if command == "native-host-restore-route-proof" then
        if #fields ~= 4 or role ~= "host" or current_phase ~= "hosting"
            or type(SilverfishReadSameProcessHostRestore) ~= "function" then
            error("Read the private host restore on its authoritative listen world", 0)
        end
        return SilverfishReadSameProcessHostRestore(state.world, state.controller, fields[3], fields[4])
    end

    if command == "native-session-level-route-proof" then
        local title = role == "idle" and native_title_entry.probe(state, current_phase)
        local resumed = role == "host" and current_phase == "hosting" and fields[4] == "listen" and fields[6] == state.map
        if #fields ~= 6 or not (title or resumed) or type(SilverfishReadSameProcessSessionLevel) ~= "function" then
            error("Read private session travel at its qualified stock destination", 0)
        end
        return SilverfishReadSameProcessSessionLevel(fields[3], fields[4], fields[5], fields[6])
    end

    if command == "native-resident-guest-owner-proof" then
        local title = role == "idle" and native_title_entry.probe(state, current_phase)
        local connected = role == "client" and current_phase == "connected" and native_save_scope.selected() == fields[3]
        if #fields ~= 5 or not (title or connected) or type(SilverfishReadSameProcessResidentGuest) ~= "function" then
            error("Read the private resident guest owner at stock title or in its scoped world", 0)
        end
        if fields[4] == "lua-dispatch" then return SilverfishReadSameProcessLuaGuestCommands(fields[3]) end
        return SilverfishReadSameProcessResidentGuest(fields[3], fields[4], fields[5])
    end

    if command == "native-resident-guest-fixture-eject" then
        if #fields ~= 3 or role ~= "client" or current_phase ~= "connected"
            or type(SilverfishForceSameProcessGuestTitle) ~= "function" then
            error("Force private stock title travel only from the connected guest", 0)
        end
        return SilverfishForceSameProcessGuestTitle(state.world, state.controller, fields[3])
    end

    if command == "native-same-process-save-proof" then
        if #fields ~= 6 or role ~= "idle" or not native_title_entry.probe(state, current_phase)
            or type(SilverfishStartSameProcessSaveProof) ~= "function" then
            error("Arm the private save proof at an unscoped stock title", 0)
        end
        return SilverfishStartSameProcessSaveProof(fields[3], fields[4], fields[5], fields[6])
    end

'''
    dispatch = """            accepted, message = pcall(run_command, fields, state, current_phase)
        end
        acknowledged_id = fields[1]
"""
    diagnostic = """            accepted, message = pcall(run_command, fields, state, current_phase)
            if not accepted and type(SilverfishRecordSameProcessSaveCommandFailure) == "function" then
                SilverfishRecordSameProcessSaveCommandFailure(fields[2], fields[1], state.map, current_phase, message)
            end
        end
        acknowledged_id = fields[1]
"""
    if source.count(dispatch) != 1:
        raise ValueError("The private save lifecycle command dispatch anchor changed")
    fixture = Path(__file__).with_name("fixtures").joinpath("same_process_save.lua").read_text(encoding="utf-8")
    source = source.replace(anchor, action + anchor).replace(dispatch, diagnostic)
    return source + "\n;(function()\n" + fixture + "\nend)()\n"


async def _wait_proof(proc, case):
    proof = case / "proof.tsv"
    async with asyncio.timeout(45):
        while proc.poll() is None and not proof.is_file():
            await asyncio.sleep(.1)
    if proc.poll() is not None:
        raise RuntimeError(f"The stock title exited during the save proof ({proc.returncode})")
    evidence = _read_proof(proof)
    if evidence["fixture_state"] != "verified":
        raise RuntimeError(evidence["fixture_message"])
    return evidence


def _verify_stock_calls(calls):
    assert calls["solo"]["save"] == calls["coop"]["save"] == calls["coop"]["delete"] == 1, calls
    assert calls["solo"]["delete"] == 0 and calls["coop"]["find"] >= 4, calls
    assert calls["solo"]["load"] >= 2 and calls["coop"]["load"] >= 1, calls
    assert calls["solo"]["exists"] >= 2 and calls["coop"]["exists"] >= 1, calls
    assert calls["solo"]["async_load"] == 0 and calls["coop"]["async_load"] == 1, calls
    assert calls["other"]["async_save"] == 1 and calls["coop"]["async_save"] == 0, calls


def _proof_hashes(case):
    hashes = {}
    for name in ("solo-before", "coop-before-delete", "other-after-async-save", "config-before", "config-after"):
        with (case / f"{name}.sav").open("rb") as item:
            hashes[name] = file_digest(item, "sha256").hexdigest()
    return hashes


async def verify_typed_host_restore(seat, scope: str, expected: dict) -> dict:
    """Bind the resident restore call to the exact saved GVAS and adopted host pawn."""
    response = await seat.bridge.command("native-host-restore-route-proof", scope, expected["slot"])
    count, slot, seed, backpack, equipment, pawn = response["ack"]["message"].split(":", 5)
    assert count == "1" and slot == expected["slot"], response["ack"]
    observed = {"state": "restored", "slot": slot, "map": expected["map"], "pawn": pawn, "seed": int(seed),
                "backpack_count": int(backpack), "equipment_count": int(equipment)}
    game = await seat.bridge.wait_for(lambda frame: frame.get("native_host_save", {}).get("state") == "restored")
    assert game["save_scope"] == scope and game["map"] == expected["map"], game
    assert all(game["native_host_save"].get(key) == value for key, value in observed.items()), game["native_host_save"]
    assert pawn == game["pawns"]["local"]["name"], game["pawns"]
    travel = await verify_typed_session_level(seat, scope, "listen", native_title_entry.MAP, expected["map"])
    assert travel["port"] not in (None, seat.port, 7777), travel
    await asyncio.to_thread(udp_ownership.verify_loopback_socket, seat.bridge.process.pid, travel["port"])
    return {**observed, "sha256": expected["sha256"], "matching_native_preparations": int(count), "listen": travel}


async def verify_typed_session_level(seat, scope: str, kind: str, source: str, destination: str) -> dict:
    response = await seat.bridge.command("native-session-level-route-proof", scope, kind, source, destination)
    count, port = response["ack"]["message"].split(":")
    result = {"kind": kind, "source": source, "destination": destination, "count": int(count),
              "port": None if port == "-" else int(port)}
    assert result["count"] >= 1 and (result["port"] is None or 1 <= result["port"] <= 65535), result
    return result


async def verify_resident_guest_operation(seat, scope: str, operation: str, map_name: str):
    response = await seat.bridge.command("native-resident-guest-owner-proof", scope, operation, map_name)
    message = response["ack"]["message"]
    if operation == "lua-dispatch":
        return dict(zip(("select", "join", "return", "release"), map(int, message.split(":")), strict=True))
    if operation == "stock-view":
        keys = ("one_guest_save", "bound_in_observatory", "bound_in_crossroads", "stock_solo_cache_restored",
                "stock_autosave_restored", "stock_travel_step_restored", "private_reference_released")
        bits = message.split(":")
        assert all(bit in {"0", "1"} for bit in bits), response["ack"]
        return dict(zip(keys, (bit == "1" for bit in bits), strict=True))
    if operation != "begin":
        return int(message)
    count, session, visit, port, staged, same_save, world_start, exact_ack = message.split(":")
    assert 1 <= int(port) <= 65535 and int(count) >= 1 and staged == "1" and exact_ack == "1", response["ack"]
    assert world_start in {"0", "1"}, response["ack"]
    return {"count": int(count), "map": map_name, "session": session, "visit": visit, "relay_port": int(port),
            "same_save": same_save == "1", "staged_world_start": world_start == "1", "ack": "client travel requested"}


async def verify_installed_save_lifecycle(host, guest, session) -> dict:
    """Check the C++ host checkpoint, guest save view, travel and stock Continue."""
    keys = ("guest_view_installed", "guest_restored_while_scoped", "save", "slot", "autosave",
            "travel_step", "travel_step_remembered", "previous_save_rebound", "previous_slot_rebound",
            "previous_travel_rebound", "scope_released", "native_continue", "continue_cache", "stale_scope_refused")

    allocation_keys = ("allocated_at_stock_title", "distinct_from_solo_save", "same_guest_save",
                       "same_save_in_observatory_and_crossroads", "retained_through_travel",
                       "reference_removed_before_scope_release")

    async def stock_cache(seat, pid):
        assert seat.bridge.process.pid == pid
        cache = await seat.bridge.command("native-title-stock-profile-fixture", "cache")
        assert cache["ack"]["message"], cache["ack"]
        return cache["ack"]["message"]

    host_scope = uuid.UUID(session["campaign_id"]).hex
    response = await host.bridge.command("native-save-lifecycle-proof", host_scope)
    observed_role, *flags, allocations, preparations, rebindings = response["ack"]["message"].split(":")
    assert observed_role == "host" and all(flag in {"0", "1"} for flag in flags), response["ack"]
    host_view = dict(zip((*keys, *allocation_keys), (flag == "1" for flag in flags), strict=True))
    assert all(host_view[key] for key in keys[-4:]) and not any(host_view[key] for key in (*keys[:-4], *allocation_keys)), host_view
    assert int(allocations) == int(preparations) == int(rebindings) == 0, response["ack"]
    host_cache, guest_cache = await asyncio.gather(stock_cache(host, session["host_pid"]),
                                                  stock_cache(guest, session["guest_pid"]))
    first = {"pid": session["host_pid"], "scope_id": host_scope, "stock_profile_cache": host_cache, **host_view}
    guest_scope = uuid.UUID(session["character_id"]).hex
    guest_view = await verify_resident_guest_operation(guest, guest_scope, "stock-view", native_title_entry.MAP)
    assert all(guest_view.values()), guest_view
    second = {"pid": session["guest_pid"], "scope_id": guest_scope, "stock_profile_cache": guest_cache, **guest_view}
    checkpoint = CampaignStore.read_existing(
        host.campaign / "save", verify_checkpoint=lambda data: native_host_save.verify_checkpoint(host.profile, data)
    )
    assert checkpoint["campaign_id"] == session["campaign_id"] and checkpoint["revision"] == session["revision"]
    host_save = checkpoint["world"]["native_host_save"]
    character = session["character_id"]
    guest_save = checkpoint["characters"][character]["state"]["native_guest_save"]
    storage = native_host_save.checkpoint_profile(host.profile, checkpoint)
    assert isinstance(storage, native_host_save.SaveScope) and storage.id == first["scope_id"]
    assert guest_save["character_id"] == character and guest_save["slot"] != host_save["slot"]

    response = await host.bridge.command("native-host-capture-route-proof", first["scope_id"], host_save["slot"])
    count, slot, map_name, seed, pawn = response["ack"]["message"].split(":", 4)
    assert count == "1" and slot == host_save["slot"] and map_name == host_save["map"], response["ack"]
    assert pawn and map_name == CROSSROADS, response["ack"]

    menu = native_title_entry.MAP
    host_levels = [
        await verify_typed_session_level(host, first["scope_id"], kind, source, destination)
        for kind, source, destination in (
            ("listen", menu, OBSERVATORY), ("listen", OBSERVATORY, CROSSROADS), ("leave", CROSSROADS, menu))
    ]
    opened, traveled, left = host_levels
    assert all(row["count"] == 1 for row in host_levels), host_levels
    assert opened["port"] == traveled["port"] and opened["port"] not in (None, host.port, 7777), host_levels
    assert left["port"] is None and not udp_ownership.owns_udp_port(first["pid"], opened["port"]), host_levels
    observatory_guest = await verify_resident_guest_operation(guest, guest_scope, "begin", OBSERVATORY)
    crossroads_guest = await verify_resident_guest_operation(guest, guest_scope, "begin", CROSSROADS)
    scoped = await verify_resident_guest_operation(guest, guest_scope, "select", menu)
    guest_returns = await verify_resident_guest_operation(guest, guest_scope, "return", menu)
    covered_returns = await verify_resident_guest_operation(guest, guest_scope, "covered-return", menu)
    guest_finished = await verify_resident_guest_operation(guest, guest_scope, "finish", menu)
    lua_dispatch = await verify_resident_guest_operation(guest, guest_scope, "lua-dispatch", menu)
    assert observatory_guest["session"] == crossroads_guest["session"] and observatory_guest["visit"] != crossroads_guest["visit"]
    assert crossroads_guest["same_save"] and scoped == guest_finished == 1, (observatory_guest, crossroads_guest, scoped, guest_finished)
    assert guest_returns >= 1 and covered_returns >= 1 and not any(lua_dispatch.values()), (guest_returns, covered_returns, lua_dispatch)

    return {"host": first, "guest": second,
            "host_capture": {"successful_calls_for_generation": int(count), "seed": int(seed), "pawn": pawn, **host_save},
            "paired_guest_checkpoint": guest_save, "typed_host_levels": host_levels,
            "resident_guest_owner": {"observatory": observatory_guest, "crossroads": crossroads_guest, "selects": scoped,
                                     "returns": guest_returns, "covered_returns": covered_returns, "releases": guest_finished,
                                     "lua_dispatch": lua_dispatch}}


async def verify_installed_save_scope(seat) -> dict:
    """Exercise native save routing after a portable seat returns to stock title."""
    bridge = seat.bridge
    if (os.name != "nt" or "steamapps" in {p.casefold() for p in seat.profile.parts}
            or not any(p.startswith("portable-title-") for p in bridge.directory.parts)
            or bridge.directory.resolve(strict=True) != bridge.directory):
        raise ValueError("The native save proof requires an existing private portable seat")
    initial = await bridge.wait_for(lambda frame: frame.get(native_title_entry.KEY, {}).get("state") == "ready"
                                    and frame.get("mode") == "idle" and frame.get("save_scope", False) is None)
    saves = seat.profile / "Saved" / "SaveGames"
    if saves.resolve(strict=True) != saves:
        raise ValueError("The portable SaveGames directory is redirected")
    original = saved_hashes(saves)
    token, scope, other_scope = uuid.uuid4().hex, uuid.uuid4().hex, uuid.uuid4().hex
    slot = f"SFSaveCanary_{token}.sav"
    if os.path.lexists(saves / slot):
        raise ValueError("The private canary save slot already exists")
    case = bridge.directory / f"same-save-{token}"
    private = saves / "SilverfishCoop"
    if private.resolve() != private:
        raise ValueError("The private co-op save directory is redirected")
    case.mkdir()
    coop, other = private / scope, private / other_scope
    owned = []
    submitted = False
    try:
        for path in (coop, other):
            path.mkdir(parents=True)
            owned.append(path)
        submitted = True
        armed = await bridge.command("native-same-process-save-proof", token, scope, other_scope, str(saves))
        assert armed["ack"]["message"] == "armed native stock save proof", armed
        evidence = await _wait_proof(bridge.process, case)
        _verify_stock_calls(evidence["calls"])
        assert evidence["calls"]["native"] == {"select": 3, "release": 3, "wrong_release": 1}, evidence["calls"]
        assert not (saves / slot).exists() and not list(coop.iterdir()), "The stock cleanup kept a canary save"
        other_bytes = (other / slot).read_bytes()
        assert other_bytes == (case / "other-after-async-save.sav").read_bytes()
        assert not list(seat.profile.rglob(f"SFSaveCanary_{token}_Escape.sav")), "A rejected save path escaped the scope"
        hashes = _proof_hashes(case)
        assert len({hashes["solo-before"], hashes["coop-before-delete"], hashes["other-after-async-save"]}) == 3, hashes
        assert hashes["config-before"] == hashes["config-after"], "Native save routing changed Config"
        title = await bridge.wait_for(lambda frame: frame["sequence"] > initial["sequence"]
                                      and frame.get(native_title_entry.KEY, {}).get("state") == "ready"
                                      and frame.get("mode") == "idle" and frame.get("save_scope", False) is None)
    finally:
        if not submitted or (case / "proof.tsv").is_file() or bridge.process.poll() is not None:
            for directory in owned:
                snapshot = directory / slot
                if snapshot.is_file() and snapshot.resolve(strict=True) == snapshot:
                    snapshot.unlink()
                directory.rmdir()
    assert saved_hashes(saves) == original, "The native proof changed a pre-existing save"
    evidence.update(verified=True, pid=bridge.process.pid, title_sequence=title["sequence"],
                    existing_saves_verified=True, save_hashes=hashes,
                    native_routing=True, scope_released=True)
    return evidence


async def verify(work: Path, original: Path) -> None:
    if (os.name != "nt" or "steamapps" in {part.casefold() for part in work.parts}
            or work.is_relative_to(original) or original.is_relative_to(work)):
        raise ValueError("Use a dedicated Windows replica and a disjoint original save tree")
    game = (work / "stage" / runtime.SHIPPING).resolve(strict=True)
    if game != work / "stage" / runtime.SHIPPING:
        raise ValueError("The stock replica executable must be an ordinary path")
    _install_fixture(game)
    originals = saved_hashes(original)
    if not originals:
        raise ValueError("Supply the original single-player Saved directory for hash comparison")

    case = work / "title-probes" / f"same-save-{uuid.uuid4().hex[:12]}"
    profile = case / "game-user"
    solo = profile / "Saved/SaveGames"
    coop = solo / "SilverfishCoop" / SCOPE
    other = solo / "SilverfishCoop" / OTHER_SCOPE
    coop.mkdir(parents=True)
    other.mkdir()
    print(case, flush=True)
    environment = {name: value for name, value in os.environ.items()
                   if not name.startswith(("SILVERFISH_COOP_", "SILVERFISH_SAME_PROCESS_", "UE4SS_"))}
    environment.update(SILVERFISH_COOP_HEADLESS="1", SILVERFISH_SAME_PROCESS_SAVE_PROOF=str(case))
    arguments = subprocess.list2cmdline([str(game)])
    arguments += (f' -userdir="{profile}" -unattended -NoSplash -windowed'
                  ' -nullrhi -RenderOffScreen -nosound -ResX=640 -ResY=480'
                  ' -ini:Input:[/Script/Engine.InputSettings]:DefaultViewportMouseCaptureMode=NoCapture,'
                  '[/Script/Engine.InputSettings]:DefaultViewportMouseLockMode=DoNotLock')
    startup = subprocess.STARTUPINFO()
    startup.dwFlags |= subprocess.STARTF_USESHOWWINDOW
    startup.wShowWindow = subprocess.SW_HIDE
    evidence = {"verified": False}
    process = None
    try:
        process = GameProcess(arguments, executable=game, cwd=game.parent, env=environment, startupinfo=startup)
        evidence["pid"] = process.pid
        evidence.update(await _wait_proof(process, case))
        _verify_stock_calls(evidence["calls"])
        assert (solo / SLOT).read_bytes() == (case / "solo-before.sav").read_bytes()
        assert (solo / "Config.sav").read_bytes() == (case / "config-after.sav").read_bytes()
        assert not list(coop.iterdir()), "Stock delete did not remove the co-op file"
        assert (other / SLOT).read_bytes() == (case / "other-after-async-save.sav").read_bytes()
        assert (other / SLOT).read_bytes() != (solo / SLOT).read_bytes()
        assert not list(profile.rglob("ScopeEscape.sav")), "An invalid save slot escaped its campaign directory"
        evidence["save_hashes"] = _proof_hashes(case)
        evidence["verified"] = evidence["save_hashes"]["solo-before"] != evidence["save_hashes"]["coop-before-delete"]
    except (OSError, RuntimeError, ValueError, TimeoutError, AssertionError) as error:
        evidence["failure"] = repr(error)
        raise
    finally:
        if process is not None:
            await runtime.stop_game(process)
        evidence["original_saves_verified"] = saved_hashes(original) == originals
        evidence["verified"] = evidence["verified"] and evidence["original_saves_verified"]
        runtime.write_json(case / "live-same-process-save-verification.json", evidence)
        assert evidence["original_saves_verified"], "The original single-player save hashes changed"


async def verify_bridge(work: Path, original: Path) -> None:
    if (os.name != "nt" or "steamapps" in {part.casefold() for part in work.parts}
            or work.is_relative_to(original) or original.is_relative_to(work)
            or not runtime.qualified_authored_routes(work)):
        raise ValueError("Use a separate Windows replica with the native gameplay add-on")
    originals = saved_hashes(original)
    if not originals:
        raise ValueError("Supply the original single-player Saved directory for hash comparison")
    case = work / "title-probes" / f"save-scope-bridge-{uuid.uuid4().hex[:8]}"
    profile, mailbox = case / "game-user", case / "game-bridge"
    scope = uuid.uuid4().hex
    saves = profile / "Saved" / "SaveGames"
    private = saves / "SilverfishCoop" / scope
    private.mkdir(parents=True)
    port = runtime.spare_udp_port()
    process = runtime.launch(work, profile, mailbox, True, port, runtime_listener=True, native_zones=True)
    bridge = runtime.Bridge(mailbox, process)
    evidence = {"verified": False, "pid": process.pid}
    print(case, flush=True)

    async def ready_title():
        return await bridge.wait_for(lambda frame: frame.get(native_title_entry.KEY, {}).get("state") == "ready")

    async def refused(message, action, argument):
        try:
            await bridge.command(action, argument)
        except RuntimeError as error:
            assert str(error) == message, str(error)
        else:
            raise AssertionError(f"Accepted {action} when it should be unavailable")

    try:
        initial = await ready_title()
        assert initial["save_scope"] is None
        await refused("The private co-op save directory is unavailable", "native-save-scope-select", uuid.uuid4().hex)
        selected = await bridge.command("native-save-scope-select", scope)
        assert selected["save_scope"] == scope
        await bridge.command("host", OBSERVATORY, f"listener={port}")
        await bridge.wait_for(lambda frame: frame["state"] == "hosting" and frame["map"] == OBSERVATORY)
        runtime.verify_loopback_socket(process.pid, port)
        await refused("Switch co-op save scope at the stock title", "native-save-scope-release", scope)
        slot = native_host_save.new_slot()
        await bridge.command("native-host-save-capture", slot)
        capture = await bridge.wait_for(lambda frame: frame.get("native_host_save", {}).get("state") == "captured")
        captured = capture["native_host_save"]
        assert captured["slot"] == slot and capture["save_scope"] == scope
        path = private / f"{slot}.sav"
        assert path.read_bytes()[:4] == b"GVAS" and not (saves / path.name).exists()
        with path.open("rb") as stream:
            digest = file_digest(stream, "sha256").hexdigest()

        await bridge.command("leave")
        assert (await ready_title())["save_scope"] == scope
        assert not udp_ownership.owns_udp_port(process.pid, port)
        await refused("The co-op save scope did not match", "native-save-scope-release", uuid.uuid4().hex)
        assert (await bridge.command("native-save-scope-release", scope))["save_scope"] is None
        assert (await bridge.command("native-save-scope-select", scope))["save_scope"] == scope

        await bridge.command("host", OBSERVATORY, "native-save", slot, f"listener={port}")
        resume = await bridge.wait_for(lambda frame: frame.get("native_host_save", {}).get("state") == "restored")
        restored = resume["native_host_save"]
        for key in ("slot", "map", "seed", "backpack_count", "equipment_count"):
            assert captured[key] == restored[key], restored
        runtime.verify_loopback_socket(process.pid, port)
        await bridge.command("leave")
        await ready_title()
        assert (await bridge.command("native-save-scope-release", scope))["save_scope"] is None
        assert not udp_ownership.owns_udp_port(process.pid, port)
        with path.open("rb") as stream:
            assert file_digest(stream, "sha256").hexdigest() == digest
        evidence.update(verified=True, captures=1, resumes=1, checkpoint_sha256=digest, scope_released=True)
    finally:
        await runtime.stop_game(process)
        evidence["original_saves_verified"] = saved_hashes(original) == originals
        evidence["verified"] = evidence["verified"] and evidence["original_saves_verified"]
        runtime.write_json(case / "live-save-scope-bridge-verification.json", evidence)
        assert evidence["original_saves_verified"], "The original single-player save hashes changed"


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--vanilla-saved", type=Path, required=True)
    parser.add_argument("--bridge", action="store_true", help="use the staged gameplay bridge to capture and resume a campaign")
    options = parser.parse_args()
    smoke = verify_bridge if options.bridge else verify
    asyncio.run(smoke(options.work.resolve(strict=True), options.vanilla_saved.resolve(strict=True)))

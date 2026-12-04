"""Proof for a detached stock guest save on an ordinary native listen host."""

import asyncio
import ctypes
from hashlib import sha256
import json
import os
from pathlib import Path
import re
import traceback
import uuid

from tools.silverfish import direct_ip, link, native_host_save, native_inventory, runtime, service, steam_cloud
from tools.silverfish.campaign import CampaignStore
from tools.silverfish.control import Control, status as control_status
from tools.silverfish.embedded_engine import EmbeddedEngine, _current_startup, assert_private_saved_tree
from tools.silverfish.local_bridge import _loaded_bridge_library
from tools.silverfish.title_form_model import Selection
from tools.silverfish.title_handoff import _isolated_stock_title
from tools.silverfish.title_host_campaigns import campaign_entries
from tools.silverfish.travel import OBSERVATORY
from tools.silverfish.udp_ownership import owns_udp_port, verify_loopback_socket


CAMPAIGN = "native-detached-save-proof"
HOST_RESULT = "native-host-detached-save-proof.json"
GUEST_RESULT = "native-guest-detached-save-proof.json"
HOST_TITLE_RESULT = "native-host-detached-save-title.json"
HOST_STARTUP_ERROR = "native-host-detached-save-startup-error.json"
SETTINGS = "native-host-detached-save-settings.json"
STOCK_PAUSE_FLAG = "SILVERFISH_COOP_NATIVE_HOST_PAUSE_PROOF"
STOCK_HOST_CREATOR_FLAG = "SILVERFISH_COOP_NATIVE_HOST_CREATOR_PROOF"
NEW_CAMPAIGN = "native-host-creator-proof"
HOST_CREATOR_START = "native-host-creator-start.json"
HOST_CREATOR_PRELINK = "native-host-creator-prelink.json"
HOST_CREATOR_END = "native-host-creator-end.json"
HOST_CREATOR_RESULT = "native-host-creator-proof.json"
HOST_CREATOR_ERROR = "native-host-creator-error.json"
CREATOR_WATCHDOG = "creator_watchdog"
CREATOR_WATCHDOG_INPUT = "a-host-creator-watchdog-input.json"
CREATOR_WATCHDOG_PROOF = "a-host-creator-watchdog-proof.json"
SELECTABLE_SETTINGS = "native-selectable-role-settings.json"
HOST_EDITOR = "/Game/Classes/Maps/CharacterSelect_Map_P"
TUTORIAL_DOCK = "/Game/Classes/Maps/Maps_Dungeons/Tut_Dock_P"
STARTING_HEALTH = 83
REJOIN_CHALLENGE = 173
CREATOR_NAME = "Juniper Étoile"
# Appearance captured from the stock editor. Use the stock random starter bag
# and a stock trait, while this proof drives the authenticated catalogue.
CREATOR_APPEARANCE = (
    "/Game/Classes/Player/PlayerAssets/HelmetMeshes/SM_Head_UV_01.SM_Head_UV_01|"
    "/Game/Classes/Player/PlayerAssets/HelmetMeshes/PlayerHair_01.PlayerHair_01|"
    "/Game/Classes/NPCs/NPC_Assets/CharacterModels/Player_NoArmor.Player_NoArmor|-|"
    "/Game/Classes/NPCs/NPC_Assets/NPC_Tails/SK_Tail_01.SK_Tail_01|"
    "/Game/Classes/NPCs/NPC_Assets/NPC_Materials/NPC_Textures/Skin_00.Skin_00|"
    "0.49804,0.44706,0.30980,1.00000|0.16667,0.01183,0.00686,1.00000|0.82353,0.00000,0.00000,1.00000|0"
)
CREATOR_PROFILE = "kit2|Fem_02|1.0000|Looking_Around_Slow|-|Patch_RedStar|WeirdLuck|M_NPC_Freelancer"
STARTER_BAG = b"Random_GearBag_Starter.Random_GearBag_Starter_C"
ARMORED_CREATOR_PROFILE = (
    "kit3|Fem_02|1.0000|Looking_Around_Slow|Armor_ExpiditionLight|Patch_RedStar|WeirdLuck|M_NPC_Freelancer"
)
CREATOR_WEIRD_BAG = b"/Game/Classes/Items/HyperRandom_GearBag_Starter.HyperRandom_GearBag_Starter_C"
CREATOR_ARMOR = b"/Game/Classes/Armor_Items/Armor_ExpiditionLight.Armor_ExpiditionLight_C"


def fingerprint(profile, campaign=None):
    saves = profile / "Saved" / "SaveGames"
    paths = list(saves.rglob("*.sav"))
    if campaign is not None:
        paths.extend((campaign / "save").glob("campaign*.json"))
    return {str(path): (path.stat().st_mtime_ns, runtime._file_sha256(path))
            for path in paths if path.name != "Config.sav"}


async def wait_for(read, label, *, timeout=15):
    try:
        async with asyncio.timeout(timeout):
            while True:
                if value := read():
                    return value
                await asyncio.sleep(.025)
    except TimeoutError as error:
        raise AssertionError(f"The ordinary detached save proof timed out waiting for {label}") from error


async def message(path, matches=lambda value: True, *, timeout=30, limit=16_384):
    def read():
        try:
            row = runtime.read_json(path, limit=limit)
        except (FileNotFoundError, PermissionError):
            return None
        return row if matches(row) else None

    return await wait_for(read, path.name, timeout=timeout)


def workspace(work, role):
    case = work.parents[1]
    shared = case / "pair"
    assert (work.name, work.parent.name, case.parent.name) == ("ordinary-guest-cold", role, "proof")
    assert re.fullmatch(r"ordinary-guest-[0-9a-f]{8}", case.name) and shared.is_dir()
    assert work.resolve(strict=True) == work and shared.resolve(strict=True) == shared
    assert os.environ.get("SILVERFISH_COOP_HEADLESS") == "1"
    assert os.environ.get("SILVERFISH_COOP_TITLE_FIXTURES") == "1"
    return shared


def expected_health(value):
    return type(value) in (int, float) and STARTING_HEALTH - 0.1 <= value < STARTING_HEALTH + 30


def character_state(checkpoint, character):
    characters = checkpoint["characters"]
    if isinstance(characters, dict):
        return characters[character]["state"]
    return next(entry["state"] for entry in characters if entry["character_id"] == character)


def verify_created_campaign_outputs(scope, new_saves, prelink, final):
    new_directory = native_host_save.directory(scope)
    backup = scope.profile / "Saved" / "SaveGames" / steam_cloud.FOLDER / f"SFCoopBackup-{scope.id}.sav"
    slots = {Path(path) for path in new_saves} - {backup}
    assert slots and all(path.parent == new_directory for path in slots), new_saves
    native_host_save.verify_record(scope, prelink["first_generation"])
    native_host_save.verify_record(scope, final["final_generation"])
    if str(backup) in new_saves:
        with steam_cloud._open_backup(backup) as archive:
            checkpoint, references, _ = steam_cloud._read_archive(archive, backup, scope.profile)
            assert checkpoint["revision"] == final["final_revision"], checkpoint["revision"]
            assert checkpoint["world"]["native_host_save"] == final["final_generation"], final
            assert all(steam_cloud._verified(archive.read(name), record) for name, record in references.items())
        return True
    return False


async def verify_creator_bootstrap(client):
    bootstrap = client.guest_inventory_bootstrap
    bridge = client.bridge
    apply = bridge.project_guest_inventory
    projected = []

    async def observe(*fields):
        result = await apply(*fields)
        projected.append((fields[-1], result))
        return result

    bridge.project_guest_inventory = observe
    try:
        async with asyncio.timeout(12):
            while not bootstrap.ready(client):
                await bootstrap.sync(client)
                await asyncio.sleep(.025)
    except TimeoutError as error:
        raise AssertionError(f"The stock profile did not hydrate: {bootstrap.last_error}") from error
    finally:
        await bootstrap.close()
        bridge.project_guest_inventory = apply
    assert len(projected) == 1, len(projected)
    body, result = projected[0]
    assert result["state"] == "applied", result
    _, row, *items = body.splitlines()
    tag, version, encoded = row.split(b"\t")
    assert (tag, version) == (b"character-profile", b"1"), (tag, version)
    profile = bytes.fromhex(encoded.decode("ascii"))
    assert all(expected in profile for expected in (
        CREATOR_NAME.encode(), b"WeirdLuck", b"Fem_02", b"SM_Head_UV_01",
    )), profile[:1024]
    bags = [item for item in items if CREATOR_WEIRD_BAG in item]
    assert len(bags) == 1 and bags[0].startswith(b"item\tbackpack\t"), bags
    armor = [item.split(b"\t", 5) for item in items if item.startswith(b"item\tarmor\t")]
    assert len(armor) == 1 and armor[0][2] == b"0" and armor[0][4] == CREATOR_ARMOR, armor
    return {"profile_sha256": sha256(profile).hexdigest(), "starter_row_sha256": sha256(bags[0]).hexdigest(),
            "armor_row_sha256": sha256(b"\t".join(armor[0])).hexdigest(), "verified": True}


def worker_events(control, *, since=None):
    if control._recent_events is not None:
        tail = control._event_tail(64)
    else:
        try:
            with (control.run / "events.jsonl").open("rb") as stream:
                size = stream.seek(0, os.SEEK_END)
                stream.seek(max(0, size - 65_536))
                if size > 65_536:
                    stream.readline()
                lines = stream.read(65_536).splitlines(keepends=True)
        except FileNotFoundError:
            return []
        tail = [json.loads(line) for line in lines if line.endswith(b"\n")]
    return [row for row in tail if row.get("generation") == control.generation
            and (since is None or row.get("time_unix", 0) >= since)]


async def stock_pause_exit(host, pause_exit, action, before, current, *, role="host", retire_offer=False):
    """Drive exact stock widgets, then await the ordinary checkpoint worker's receipt."""
    assert pause_exit is not None and (role, action) in {
        ("host", "save_and_quit"), ("host", "quit_to_menu"), ("guest", "quit_to_menu"),
    }
    library = _loaded_bridge_library(_current_startup(()).image)
    assert library is not None, "The private stock Pause add-on is not loaded"
    submit = library.SilverfishHostPauseFixtureSubmitV1
    submit.argtypes, submit.restype = [ctypes.c_char_p, ctypes.c_uint], ctypes.c_uint64
    result = library.SilverfishHostPauseFixtureResultV1
    result.argtypes, result.restype = [ctypes.c_uint64], ctypes.c_char_p

    retired = None
    steps = []

    async def perform(step, receipt):
        def ready():
            armed = host.last_game.get("stock_pause_exit", {})
            token = pause_exit.active_token()
            if (armed.get("role"), armed.get("state"), armed.get("press")) == (role, "armed", 0):
                return token if token != retired else None
            return None

        token = await wait_for(ready, "the stock Pause lease", timeout=8)
        serial = submit(token.encode("ascii"), step)
        assert serial, f"The private Pause fixture refused {receipt}"
        actual = await wait_for(lambda: result(serial), f"the exact stock Pause {receipt}", timeout=6)
        assert actual == receipt.encode("ascii"), (receipt, actual)
        steps.append(receipt)
        return token

    def stock_event():
        events = [row for row in worker_events(host.control) if row.get("event") == "stock_pause_exit"]
        assert len(events) <= 1, events
        return events[0] if events else None

    if retire_offer:
        retired = await perform(7, "offer_retired")
        assert current() == before and stock_event() is None
    await perform(1, "opened")
    if role == "host":
        await perform(2, "running")
    if role == "guest":
        assert current() == before and stock_event() is None
        await perform(3, "prompted")
        await perform(5, "quit_confirmed")
    elif action == "save_and_quit":
        assert current() == before and stock_event() is None
        await perform(6, "save_pressed")
    else:
        await perform(3, "prompted")
        await perform(4, "cancelled")
        await perform(2, "running")
        assert not host.stopping and current() == before and stock_event() is None
        await perform(3, "prompted")
        await perform(5, "quit_confirmed")
    event = await wait_for(stock_event, "the stock Pause end-session event", timeout=18)
    assert (event["generation"], event["reason"], event["result"]) == (host.control.generation, action, "ok"), event
    assert re.fullmatch(r"[0-9a-f]{32}", event["operation_id"]), event
    return event["receipt"], {"reason": action, "steps": steps, "operation_id": event["operation_id"]}


async def launch_stock_host_creator(work, engine, scope, *, on_progress):
    """Supply stock editor clicks over the bridge already owned by host_game."""
    shared = workspace(work, "host")
    campaign = work / "campaigns" / NEW_CAMPAIGN
    bridge = engine.bridge
    assert engine.session_directory == campaign and engine.profile == scope.profile
    assert bridge.resident_host_native_status and bridge.local_bridge is not None
    options = (await message(shared / SELECTABLE_SETTINGS)
               if os.environ.get("SILVERFISH_COOP_NATIVE_SELECTABLE_ROLE_PROOF") == "1" else {})
    watchdog = options.get(CREATOR_WATCHDOG) is True
    before = fingerprint(engine.profile)
    mounted = asyncio.get_running_loop().create_future()
    actions = []

    def progress(frame):
        on_progress(frame)
        if not mounted.done() and frame["native_stock_creator"]["state"] == "creating":
            assert (frame["map"], frame["save_scope"]) == (HOST_EDITOR, scope.id), frame
            mounted.set_result(frame)

    async def drive():
        frame = await asyncio.wait_for(mounted, 25)
        assert not await asyncio.to_thread(owns_udp_port, engine.pid, engine.internal_port)
        assert fingerprint(engine.profile) == before
        port = options["ports"]["a"] if watchdog else (await message(shared / SETTINGS))["port"]
        assert not await asyncio.to_thread(owns_udp_port, engine.pid, port)

        async def press(action, expected):
            reply = await bridge.command("native-resident-host-creator-fixture", scope.id, action, timeout=7)
            assert reply["save_scope"] == scope.id and reply["sequence"] >= frame["sequence"], reply
            assert (reply["ack"]["result"], reply["ack"]["message"]) == ("accepted", expected), reply
            actions.append({"action": action, "receipt": expected, "sequence": reply["sequence"]})

        async with asyncio.timeout(8):
            while True:
                try:
                    await press("observe", "page=0")
                    break
                except RuntimeError as error:
                    if str(error) != "stock_creator_menu_unavailable":
                        raise
                    await asyncio.sleep(.05)
        if watchdog:
            proof = await observe_creator_watchdog(engine, frame, port)
            assert fingerprint(engine.profile) == before
            await press("cancel", "stock_back_invoked")
            runtime.write_json(shared / CREATOR_WATCHDOG_INPUT, {**proof, "stock_inputs": actions})
            return frame
        for action, expected in (("preset", "page=4"), ("next", "page=3")):
            await press(action, expected)
        assert fingerprint(engine.profile) == before
        await press("finish", "stock_finish_invoked")
        return frame

    async with asyncio.TaskGroup() as tasks:
        editor = tasks.create_task(drive())
        hosted = await engine.create_stock_host(scope, on_progress=progress)
        if not watchdog:
            assert hosted is not None, "The stock host editor cancelled before finishing"
    start = editor.result()
    if watchdog:
        assert hosted is None, "Stock Back did not cancel this host creator"
        return None
    creator = hosted["native_stock_creator"]
    slot, area = creator["working_slot"], creator["map"]
    assert start["native_stock_creator"]["working_slot"] == slot and area in {TUTORIAL_DOCK, OBSERVATORY}, hosted
    assert hosted["sequence"] > actions[-1]["sequence"] and engine.initial_host_world.save_scope == scope.id
    working = native_host_save.directory(scope) / f"{slot}.sav"
    after = fingerprint(engine.profile)
    assert after == {**before, str(working): after[str(working)]}, "Stock creation changed another Unreal save"
    runtime.write_json(shared / HOST_CREATOR_START, {
        "pid": engine.pid, "scope": scope.id, "map": area, "actions": actions, "working_slot": slot,
        "working_sha256": after[str(working)][1], "creating_sequence": start["sequence"],
        "hosting_sequence": hosted["sequence"], "other_game_saves_unchanged": True,
    })
    return hosted


async def observe_creator_watchdog(engine, opened, port):
    """Observe advancing native frames past the old title deadline while phase status stays stale."""
    bridge = engine.bridge
    scope, slot = opened["save_scope"], opened["native_stock_creator"]["working_slot"]
    run = engine.session_directory / "run"
    phase = control_status(run)
    assert (phase["pid"], phase["state"], phase["active"]) == (engine.pid, "character_creation", True), phase
    assert phase["game"]["save_scope"] == scope and phase["game"]["native_stock_creator"]["working_slot"] == slot
    previous = opened["sequence"]
    loop = asyncio.get_running_loop()
    started = loop.time()
    samples = []
    for _ in range(8):
        await asyncio.sleep(8)
        elapsed = loop.time() - started
        frame = bridge.snapshot()
        assert bridge.status_source == "memory" and frame and engine.poll() is None
        assert (frame.get(runtime.NATIVE_RESIDENT_HOST_STATUS), frame["mode"], frame["state"],
                frame["map"], frame["server_connection"], frame["save_scope"]) == (
                    True, "host", "opening", HOST_EDITOR, False, scope), frame
        editor = frame["native_stock_creator"]
        assert (editor["state"], editor["working_slot"]) == ("creating", slot), editor
        assert frame["sequence"] > previous, (frame["sequence"], previous)
        previous = frame["sequence"]
        samples.append({"elapsed_seconds": round(elapsed, 3), "sequence": previous})
        phase_now = control_status(run)
        assert (phase_now["pid"], phase_now["generation"], phase_now["active"], phase_now["state"],
                phase_now["updated_unix"], phase_now["game"]["sequence"]) == (
                    engine.pid, phase["generation"], True, "character_creation", phase["updated_unix"],
                    phase["game"]["sequence"]), phase_now
    assert elapsed > 60 and phase_now["stale"] is True, (elapsed, phase_now)
    assert not await asyncio.to_thread(owns_udp_port, engine.pid, engine.internal_port)
    assert not await asyncio.to_thread(owns_udp_port, engine.pid, port)
    return {"pid": engine.pid, "generation": phase["generation"], "scope": scope, "working_slot": slot,
            "map": HOST_EDITOR, "wait_seconds": round(elapsed, 3), "native_samples": samples,
            "phase_sequence": phase["game"]["sequence"], "phase_unchanged": True,
            "phase_stale": True, "listener_unopened": True}


def verify_stock_host_creator_prelink(work, engine, host, port):
    """Check the first immutable save and normal Load Game entry before public bind."""
    shared = workspace(work, "host")
    assert engine.session_directory == work / "campaigns" / NEW_CAMPAIGN
    start = runtime.read_json(shared / HOST_CREATOR_START)
    scope = host.native_profile
    assert (start["pid"], start["scope"]) == (engine.pid, scope.id)
    assert type(port) is int and 1 <= port <= 65535 and port != engine.internal_port
    assert not owns_udp_port(engine.pid, port)
    assert host.relay is None
    frame = host.last_game
    assert (frame["state"], frame["map"], frame["save_scope"]) == ("hosting", start["map"], scope.id), frame
    assert frame.get(runtime.NATIVE_RESIDENT_HOST_STATUS) is True and frame["remote_clients"] == 0, frame
    checkpoint = CampaignStore.read_existing(
        engine.session_directory / "save",
        verify_world=service.verify_travel_checkpoint,
        verify_checkpoint=lambda data: native_host_save.verify_checkpoint(engine.profile, data),
    )
    first = checkpoint["world"]["native_host_save"]
    assert checkpoint["revision"] == 1 and not checkpoint["characters"], checkpoint
    assert first["map"] == start["map"] and first["slot"] != start["working_slot"], first
    assert native_host_save.checkpoint_profile(engine.profile, checkpoint) == scope
    catalogue = campaign_entries(engine.session_directory, engine.profile / "Saved")
    selected = [entry for entry in catalogue if entry.name == NEW_CAMPAIGN]
    assert len(selected) == 1 and selected[0].campaign_id == scope.id and selected[0].revision == 1, catalogue
    runtime.write_json(shared / HOST_CREATOR_PRELINK, {
        "pid": engine.pid, "scope": scope.id, "port": port, "session": host.control.generation,
        "revision": checkpoint["revision"], "first_generation": first,
        "catalogue_entry": selected[0].name, "verified_before_public_bind": True,
    })


async def observe_created_host(work, engine, host):
    shared = workspace(work, "host")
    prelink = runtime.read_json(shared / HOST_CREATOR_PRELINK)
    assert prelink["session"] == host.control.generation and prelink["port"] == host.port
    relay = await wait_for(lambda: host.relay, "the public listener for the newly created campaign")
    await asyncio.to_thread(verify_loopback_socket, engine.pid, host.port)
    final = await host.end_session(engine.bridge, relay)
    checkpoint = CampaignStore.read_existing(engine.session_directory / "save",
        verify_world=service.verify_travel_checkpoint)
    assert checkpoint["revision"] == final["revision"] > prelink["revision"], final
    last = checkpoint["world"]["native_host_save"]
    native_host_save.verify_record(host.native_profile, last)
    assert last["map"] == prelink["first_generation"]["map"], last
    runtime.write_json(shared / HOST_CREATOR_END, {
        "pid": engine.pid, "scope": host.native_profile.id, "session": host.control.generation,
        "final_generation": last, "final_revision": final["revision"], "public_listener_verified": True,
    })


async def observe_host(work, engine, host, *, pause_exit=None):
    """Observe the real host worker without replacing admission or checkpoint handlers."""
    shared = workspace(work, "host")
    profile, campaign = engine.profile, engine.session_directory
    if os.environ.get(STOCK_HOST_CREATOR_FLAG) == "1" and campaign == work / "campaigns" / NEW_CAMPAIGN:
        await observe_created_host(work, engine, host)
        return
    assert campaign == work / "campaigns" / CAMPAIGN
    assert engine.bridge.resident_host_native_status and engine.bridge.status_source == "memory"
    assert_private_saved_tree(profile)
    host_output = shared / HOST_RESULT
    prior = runtime.read_json(host_output) if host_output.is_file() else None
    label = "reopen" if prior is not None else "first"
    proof = {"pid": engine.pid, "session": host.control.generation, "visit": host.zone_epoch}
    host_health = host.last_game["pawns"]["local"]["health"]
    assert type(host_health) in (int, float) and abs(host_health - STARTING_HEALTH) > 30
    runtime.write_json(shared / f"host-{label}-offer.json", {**proof, "port": host.port})

    async def guest_step(step):
        return await message(shared / f"guest-{label}-{step}.json", lambda row: (
            row.get("session"), row.get("visit")) == (proof["session"], proof["visit"]))

    def reply(step, **values):
        runtime.write_json(shared / f"host-{label}-{step}.json", {**proof, **values})

    def bound(character, old=None, *, rebound=False, slot=None):
        frame = host.last_game
        recipient = host.native_recipients().get(character, {})
        pawn = recipient.get("pawn")
        scope = frame.get("native_guest_save_members", {}).get(pawn, {})
        if not recipient.get("connected") or pawn == old or not pawn or (scope.get("state"), scope.get("pawn")) != (
                "bound", pawn):
            return None
        if rebound and frame.get("native_guest_save_rebound", {}).get(character) != pawn:
            return None
        if slot is not None:
            restored = frame.get("native_guest_save_member_frames", {}).get(pawn, {})
            if (restored.get("state"), restored.get("slot"), restored.get("map")) != ("restored", slot, OBSERVATORY):
                return None
        member = next(row for row in frame["pawns"].values() if row.get("name") == pawn)
        lead = frame["pawns"]["local"]
        assert member["name"] != lead["name"] and expected_health(member["health"]), (member, lead)
        assert abs(lead["health"] - host_health) < 30 and frame["save_scope"] == host.native_profile.id, frame
        return {"pawn": pawn, "health": member["health"], "host_pawn": lead["name"], "host_health": lead["health"]}

    try:
        requested = await guest_step("character")
        character = str(uuid.UUID(requested["character"]))
        assert character == requested["character"]
        proof["character"] = character
        if label == "first":
            status = host.store.status()
            state = character_state(status, character)
            assert not state.get("native_guest_save") and not status["leases"], status["leases"]
            assert (state.get("creator_appearance"), state.get("creator_profile")) == (
                CREATOR_APPEARANCE, ARMORED_CREATOR_PROFILE,
            )
            await host.store.checkpoint_async(status["world"], {},
                                             unleased_states={character: dict(state, health=STARTING_HEALTH)})
            baseline = fingerprint(profile, campaign)
            reply("character-ready")
            await guest_step("joined")
            first = await wait_for(lambda: bound(character), "the detached first stock save")
            assert host.last_game.get("native_guest_save_retention") is True
            assert host.last_game.get("native_paired_save_capture") is True
            assert await native_inventory.retain_guest_save(host, engine.bridge, character, first["pawn"])
            assert fingerprint(profile, campaign) == baseline
            reply("joined-ready", detached=first)
            await guest_step("held")
            await wait_for(lambda: host.last_game.get("remote_clients") == 0, "the outgoing native connection to retire")
            member = next(member for member in host.members.members if member.character_id == character)
            assert character in host.pending_guest_saves
            member.restore["health"] = REJOIN_CHALLENGE
            reply("held-ready")
            await guest_step("rejoined")
            after = await wait_for(lambda: bound(character, first["pawn"], rebound=True),
                                   "the retained detached save on the replacement pawn")
            assert after["host_pawn"] == first["host_pawn"] and fingerprint(profile, campaign) == baseline
            proof.update(initial=first, rebound=after, different_restore_health=REJOIN_CHALLENGE, no_active_writes=True)
            reply("rejoined-ready", detached=after)
        else:
            assert prior["pid"] == engine.pid and prior["character"] == character
            assert prior["session"] != host.control.generation
            record = character_state(host.store.status(), character)["native_guest_save"]
            assert record == prior["final_guest_generation"], record
            restored = host.last_game.get("native_host_save", {})
            assert restored["state"] == "restored"
            assert restored["slot"] == host.store.status()["world"]["native_host_save"]["slot"]
            baseline = fingerprint(profile, campaign)
            reply("character-ready")
            await guest_step("joined")
            detached = await wait_for(lambda: bound(character, prior["rebound"]["pawn"], slot=record["slot"]),
                                      "the scoped detached GVAS after reopening the same host process")
            assert detached["host_pawn"] != prior["rebound"]["host_pawn"]
            assert fingerprint(profile, campaign) == baseline
            proof.update(restored=detached, restored_generation=record, no_active_writes=True)
            reply("joined-ready", detached=detached)

        released = await guest_step("released")
        checkpoint = CampaignStore.read_existing(campaign / "save", verify_world=service.verify_travel_checkpoint)
        canonical = checkpoint["world"]["native_host_save"]
        guest_state = character_state(checkpoint, character)
        guest_generation = guest_state["native_guest_save"]
        assert checkpoint["revision"] == released["revision"] and expected_health(guest_state["health"]), guest_state
        assert (guest_generation["map"], guest_generation["character_id"]) == (OBSERVATORY, character)
        assert canonical["slot"] != guest_generation["slot"] and canonical["sha256"] != guest_generation["sha256"]
        native_host_save.verify_record(host.native_profile, canonical)
        native_host_save.guest_record(host.native_profile, guest_generation, character)
        proof.update(verified=True, host_generation=canonical, guest_generation=guest_generation,
                     checkpoint_revision=checkpoint["revision"])
        reply("released-ready")
        await wait_for(lambda: host.last_game.get("remote_clients") == 0, "the final native connection to retire")
        if os.environ.get(STOCK_PAUSE_FLAG) == "1":
            action = "save_and_quit" if label == "first" else "quit_to_menu"
            current = lambda: fingerprint(profile, campaign)
            final, proof["stock_pause"] = await stock_pause_exit(host, pause_exit, action, current(), current)
        else:
            final = await host.end_session(engine.bridge, host.relay)
        checkpoint = CampaignStore.read_existing(campaign / "save", verify_world=service.verify_travel_checkpoint)
        assert checkpoint["revision"] == final["revision"] > released["revision"], final
        final_record = character_state(checkpoint, character)["native_guest_save"]
        native_host_save.guest_record(host.native_profile, final_record, character)
        assert final_record["sha256"] == guest_generation["sha256"], (final_record, guest_generation)
        proof.update(final_guest_generation=final_record, final_revision=final["revision"])
        runtime.write_json(host_output if label == "first" else shared / "native-host-detached-save-reopen.json", proof)
    except Exception as error:
        runtime.write_json(shared / f"host-{label}-error.json", {**proof, "error": repr(error)[:1024],
                                                                 "traceback": traceback.format_exc(limit=6)[-4096:]})
        raise


async def run_host_plan(work, mailbox, saved, title_directory, host_plan):
    """Submit the typed Load Game and optional New Game selections on one host process."""
    shared = workspace(work, "host")
    pid = os.getpid()
    stage = "settings"

    async def title_ready():
        baseline = await title.observe_native_startup(command_baseline=True)
        frame = title.bridge.snapshot()
        assert _isolated_stock_title(frame, saved) and frame["save_scope"] is None, frame
        assert frame.get(runtime.NATIVE_RESIDENT_HOST_STATUS) is True
        assert type(baseline) is int and frame["sequence"] >= baseline
        assert "native_guest_save_members" not in frame and title.bridge.local_bridge is None
        return frame["sequence"]

    try:
        options = await message(shared / SETTINGS)
        port = options["port"]
        assert options == {"port": port, "campaign": CAMPAIGN} and type(port) is int and 1 <= port <= 65535
        private_port = runtime.spare_udp_port()
        if private_port == port:
            private_port = runtime.spare_udp_port()
        assert 1 <= private_port <= 65535 and private_port != port
        title = EmbeddedEngine(pid, mailbox, saved, private_port, session_directory=title_directory)
        assert_private_saved_tree(title.profile)
        selection = Selection("host", host_settings=(CAMPAIGN, "127.0.0.1", str(port)), stock_resume=True)
        returned = []

        stage = "initial_title"
        initial = await title_ready()
        for label in ("first", "reopen"):
            stage = label + "_start"
            plan = host_plan.resolve_claim(selection)
            await plan.start()
            stage = label + "_title_return"
            sequence = await title_ready()
            assert sequence > (returned[-1] if returned else initial)
            returned.append(sequence)
            runtime.write_json(shared / HOST_TITLE_RESULT, {
                "pid": pid, "phase": label, "initial": initial, "returns": returned,
                "capture_reopened_without_relaunch": len(returned) == 2, "stock_title_scope_clear": True,
            })

        if os.environ.get(STOCK_HOST_CREATOR_FLAG) == "1":
            stage = "creator_start"
            before = fingerprint(title.profile, work / "campaigns" / CAMPAIGN)
            selection = Selection("host", host_settings=(NEW_CAMPAIGN, "127.0.0.1", str(port)), stock_creator=True)
            await host_plan.resolve_claim(selection).start()
            stage = "creator_title_return"
            sequence = await title_ready()
            assert sequence > returned[-1]
            assert not await asyncio.to_thread(owns_udp_port, pid, port)
            start, prelink, final = (runtime.read_json(shared / path) for path in
                                    (HOST_CREATOR_START, HOST_CREATOR_PRELINK, HOST_CREATOR_END))
            assert start["pid"] == prelink["pid"] == final["pid"] == pid
            assert start["scope"] == prelink["scope"] == final["scope"]
            assert prelink["session"] == final["session"]
            scope = native_host_save.SaveScope(title.profile, final["scope"])
            after = fingerprint(title.profile, work / "campaigns" / CAMPAIGN)
            assert all(after.get(path) == value for path, value in before.items())
            new_saves = after.keys() - before.keys()
            backup = verify_created_campaign_outputs(scope, new_saves, prelink, final)
            runtime.write_json(shared / HOST_CREATOR_RESULT, {
                "verified": True, "pid": pid, "creator": start, "prelink": prelink, "final": final,
                "title_after_reopen": returned[-1], "title_after_creation": sequence,
                "stock_title_scope_clear": True, "listener_closed": True,
                "cloud_backup_verified": backup,
                "previous_campaign_and_stock_saves_unchanged": True,
            })
    except Exception as error:
        failure = HOST_CREATOR_ERROR if stage.startswith("creator_") else HOST_STARTUP_ERROR
        runtime.write_json(shared / failure, {
            "pid": pid, "stage": stage, "error_type": type(error).__name__,
            "message": str(error)[:1024],
            "traceback": traceback.format_exc(limit=8)[-4096:],
        })
        raise


async def verify_guest(title):
    mailbox = title.bridge.directory
    work = mailbox.parents[4]
    shared = workspace(work, "guest")
    assert_private_saved_tree(title.profile)
    saved = title.profile / "Saved"
    directory = work / "clients" / "detached-proof"
    directory.mkdir(parents=True, exist_ok=True)
    assert directory.resolve(strict=True) == directory
    build = service.staged_build(work)
    baseline = fingerprint(title.profile)
    character = None
    result = {}

    for label in ("first", "reopen"):
        offer = await message(shared / f"host-{label}-offer.json")
        connection = await direct_ip.connect(directory, "127.0.0.1", offer["port"], "", build, service.PROTOCOL)
        if label == "first":
            created = await service._character_catalog(
                connection.session(), CREATOR_NAME, uuid.uuid4().hex,
                appearance=CREATOR_APPEARANCE, profile=ARMORED_CREATOR_PROFILE,
            )
            assert created["ok"] and created["character"]["name"] == CREATOR_NAME, created
            character = created["character"]["character_id"]
        scope = native_host_save.SaveScope(title.profile, uuid.UUID(character).hex)
        identity = {"pid": title.pid, "session": offer["session"], "visit": offer["visit"]}

        async def watch(step, **fields):
            runtime.write_json(shared / f"guest-{label}-{step}.json", {**identity, **fields})
            return await message(shared / f"host-{label}-{step}-ready.json", lambda row: (
                row.get("pid"), row.get("session"), row.get("visit")) == (
                    offer["pid"], offer["session"], offer["visit"]))

        def observe_title(result, expected):
            assert _isolated_stock_title(result, saved) and result["save_scope"] == expected, result
            assert result.get(runtime.NATIVE_RESIDENT_GUEST_STATUS) is True
            assert "native_guest_equipment_selection" not in result
            return result["sequence"]

        await watch("character", character=character)
        engine = EmbeddedEngine(title.pid, mailbox, saved, None, session_directory=directory)
        await engine.observe_title()
        observe_title(engine.bridge.snapshot(), None)
        engine.attach_local_bridge()
        await engine.select_save_scope(scope)
        try:
            transport = await link.start_client(game_pid=engine.pid)
            try:
                with Control(directory / "run", resident=True) as control:
                    invite = service.validate_invite(connection.session(character), build)
                    client = service.Client(control, transport, invite, engine.bridge,
                                            allowed_maps=frozenset({OBSERVATORY}))
                    await client.connect(queue=True)
                    await client.open_game_link(timeout=20)
                    assert (client.host_session, client.zone_epoch, client.last_game.get("save_scope")) == (
                        offer["session"], offer["visit"], scope.id)
                    first = client.last_game["pawns"]["local"]["name"]
                    initial = await watch("joined", pawn=first)
                    assert "detached" in initial and expected_health(initial["detached"]["health"])
                    evidence = {"joined": first, "host": initial["detached"], "scope": scope.id, **identity}
                    evidence["creator"] = await verify_creator_bootstrap(client)
                    if label == "first":
                        await client.leave_for_rejoin(client.last_game)
                        observe_title(client.last_game, scope.id)
                        await watch("held")
                        await client.open_game_link(timeout=20, renew_endpoint=True)
                        assert (client.host_session, client.zone_epoch, client.last_game.get("save_scope")) == (
                            offer["session"], offer["visit"], scope.id)
                        replacement = client.last_game["pawns"]["local"]["name"]
                        assert replacement != first
                        rebound = await watch("rejoined", pawn=replacement)
                        assert expected_health(rebound["detached"]["health"])
                        assert client.guest_inventory_bootstrap.ready(client), "The reconnect replaced the hydrated profile"
                        evidence.update(rejoined=replacement, rebound=rebound["detached"])
                    assert fingerprint(title.profile) == baseline
                    departure = await client.leave_session()
                    assert departure["retirement_confirmed"] is True
                    ready = await engine.release()
                    assert engine.returncode == 0 and engine.bridge.local_bridge is None
                    evidence["solo_title_sequence"] = observe_title(ready, None)
                    await watch("released", revision=departure["revision"])
                    result[label] = evidence
            finally:
                await transport.close()
        finally:
            if engine.bridge.local_bridge is not None:
                engine.bridge.local_bridge.close()
    assert result["first"]["scope"] == result["reopen"]["scope"]
    assert result["first"]["session"] != result["reopen"]["session"]
    assert result["first"]["creator"] == result["reopen"]["creator"], result
    assert fingerprint(title.profile) == baseline
    return {"pid": title.pid, "verified": True, "guest_saves_unchanged": True, **result}


async def run_guest(title):
    receipt = title.bridge.directory / GUEST_RESULT
    try:
        result = await verify_guest(title)
    except Exception as error:
        runtime.write_json(receipt, {"pid": title.pid, "verified": False, "error": repr(error)[:1024],
                                     "traceback": traceback.format_exc(limit=6)[-4096:]})
        raise
    runtime.write_json(receipt, result)

"""Exercise ordinary stock host resume, checkpoint, and return with co-op Lua disabled."""

import asyncio
from hashlib import sha256
import os
import re
import socket
import time
import uuid

from tools.silverfish import link, native_guest_clock, native_host_save, native_title_entry, runtime, service, udp_ownership
from tools.silverfish.campaign import CampaignStore
from tools.silverfish.control import Control
from tools.silverfish.embedded_engine import EmbeddedEngine, _current_startup, assert_private_saved_tree
from tools.silverfish.title_handoff import _isolated_stock_title
from tools.silverfish.travel import OBSERVATORY


RESULT = "native-resident-host-no-lua.json"
GENERATION = "SFCoop_5397f2853ba94f13bc51ef46c15b50c6"
CHECKPOINT_SIZE = 145462
CHECKPOINT_SHA256 = "32f65c8e9b0e9a0536037956539626649a23d3fc533266b4906550edb84deac9"
CHECKPOINT_SEED = 162252
CHECKPOINT_SECONDS = 110911.017
CHECKPOINT_STATIC_SEED = 1389622498
CHECKPOINT_REPUTATION = {"Rep_Fae": -400, "Rep_State": -800, "Rep_Zombies": -1000, "Rep_Loner": -1000}
SCENE_KEYS = {"native_scene", "native_rules", "native_reputation", native_guest_clock.STATIC_WORLD_SEED}
RULE_KEYS = {"extraction_mode", "permadeath", "replenish_loot", "save_on_level_transition", "can_save_in_menu",
             "fail_contracts_on_death", "items_kept_on_death", "lose_slot_per_death", "randomize_loot", "randomize_npcs",
             "drop_bone_pile"}
# Eather carry lives in the campaign record, outside the stock GVAS.
TEST_EATHER_CARRY = 0.375
STOCK_PORT = 7777
PREFIX = "native-resident-host-"


def workspace_for(title):
    mailbox = title.bridge.directory
    if (os.environ.get("SILVERFISH_COOP_HEADLESS") != "1"
            or os.environ.get("SILVERFISH_COOP_TITLE_FIXTURES") != "1"
            or os.environ.get("SILVERFISH_COOP_NATIVE_HOST_STATUS") != "1"
            or len(mailbox.parents) <= 5):
        raise ValueError("The ordinary host fixture requires the isolated native title")
    work = mailbox.parents[4]
    if (work.name != "ordinary-host-cold" or not re.fullmatch(r"ordinary-host-[0-9a-f]{8}", work.parent.name)
            or work.resolve(strict=True) != work or mailbox.resolve(strict=True) != mailbox
            or mailbox.parents[2].parent != work / "titles"
            or title.profile != mailbox.parents[2] / "game-user"
            or title.bridge.local_bridge is not None or _current_startup(()).pid != title.pid):
        raise ValueError("The ordinary host fixture escaped its isolated workspace")
    return work


async def verify(title, progress):
    work = workspace_for(title)
    session_directory = work / "campaigns" / "native-host-proof"
    with (CampaignStore(session_directory / "save", verify_world=service.verify_travel_checkpoint) as store,
          Control(session_directory / "run", resident=True) as control):
        return await exercise(title, progress, work, session_directory, store, control)


async def exercise(title, progress, work, session_directory, store, control):
    mailbox = title.bridge.directory
    saved = title.profile / "Saved"
    save_root = saved / "SaveGames"
    source = work / f"{GENERATION}.sav"
    assert_private_saved_tree(title.profile)
    assert source.resolve(strict=True) == source and source.is_file()
    with source.open("rb") as stream:
        checkpoint = stream.read(CHECKPOINT_SIZE + 1)
    assert len(checkpoint) == CHECKPOINT_SIZE and checkpoint.startswith(b"GVAS")
    assert sha256(checkpoint).hexdigest() == CHECKPOINT_SHA256

    def save_hashes():
        return {path.relative_to(save_root).as_posix(): runtime._file_sha256(path)
                for path in save_root.rglob("*") if path.is_file()}

    before = save_hashes()
    assert "Config.sav" in before and len(before) >= 2, "The fixture requires private copied stock saves"
    scope = native_host_save.SaveScope(title.profile, uuid.UUID(store.status()["campaign_id"]).hex)
    directory = native_host_save.directory(scope)
    directory.mkdir(parents=True, exist_ok=False)
    slot = native_host_save.slot_path(scope, GENERATION)
    with slot.open("xb") as stream:
        stream.write(checkpoint)
    record = {"slot": GENERATION, "map": OBSERVATORY, "sha256": CHECKPOINT_SHA256, "size": CHECKPOINT_SIZE,
              "eather_remainder": TEST_EATHER_CARRY}
    native_host_save.verify_record(scope, record)
    seed_world = {**store.status()["world"], "map": OBSERVATORY, native_host_save.SCOPE_FIELD: scope.id,
                  "native_host_save": record}
    store.checkpoint(seed_world, {})
    expected_saves = {**before, slot.relative_to(save_root).as_posix(): CHECKPOINT_SHA256}

    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as reservation:
        reservation.bind(("127.0.0.1", 0))
        port = reservation.getsockname()[1]
    assert port != STOCK_PORT and not udp_ownership.owns_udp_port(title.pid, STOCK_PORT)
    assert not udp_ownership.owns_udp_port(title.pid, port)

    engine = EmbeddedEngine(title.pid, mailbox, saved, port, session_directory=session_directory)
    commands = []

    def isolated(frame, scope_id):
        result = _isolated_stock_title(frame, saved)
        assert (result and frame.get(runtime.NATIVE_RESIDENT_HOST_STATUS) is True and frame["save_scope"] == scope_id
                and engine.bridge.status_source == "memory"), frame
        assert SCENE_KEYS.isdisjoint(frame), frame
        return result[0]

    try:
        progress["step"] = "attaching"
        await engine.observe_title()
        initial = isolated(engine.bridge.snapshot(), None)
        assert engine.bridge.resident_host_native_status and not engine.bridge.resident_guest_native_status
        engine.attach_local_bridge()
        assert engine.bridge.local_bridge is not None
        submit = engine.bridge.command

        async def record_command(action, *args, **kwargs):
            reply = await submit(action, *args, **kwargs)
            if action == "native-map-package":
                assert args == (OBSERVATORY, "register") and reply["ack"]["message"] == "map-package:world", reply
                return reply
            kind = "capture" if action == "native-host-save-capture" else action.removeprefix(PREFIX)
            assert kind != action, action
            commands.append({"action": kind, "scope": reply["save_scope"],
                             "sequence": reply["sequence"], "message": reply["ack"]["message"]})
            return reply

        engine.bridge.command = record_command
        await engine.select_save_scope(scope)
        assert isolated(engine.bridge.snapshot(), scope.id) > initial

        progress["step"] = "resuming"
        hosted = await engine.resume_stock_host(scope, record)
        assert (hosted["state"], hosted["mode"], hosted["remote_clients"], hosted["server_connection"]) == (
            "hosting", "host", 0, False), hosted
        assert hosted.get(runtime.NATIVE_RESIDENT_HOST_STATUS) is True and engine.bridge.status_source == "memory"
        pawn = hosted["pawns"]["local"]
        restored = hosted["native_host_save"]
        actor_path = f"{OBSERVATORY}.Observitory_P:PersistentLevel."
        assert pawn["name"].startswith(f"Player_FP_C {actor_path}"), pawn
        assert pawn["controller"].startswith(f"PlayerControler_FP_C {actor_path}"), pawn
        assert (restored["seed"], restored["pawn"], restored["eather_remainder"]) == (
            CHECKPOINT_SEED, pawn["name"], TEST_EATHER_CARRY), restored
        assert engine.initial_host_world is not None and engine.initial_host_world.sequence == hosted["sequence"]
        udp_ownership.verify_loopback_socket(title.pid, port)
        assert not udp_ownership.owns_udp_port(title.pid, STOCK_PORT)

        progress["step"] = "reading_host_scene"

        def observed_scene(frame):
            return (frame["sequence"] >= hosted["sequence"]
                    and frame.get(runtime.NATIVE_RESIDENT_HOST_STATUS) is True
                    and (frame["mode"], frame["state"], frame["map"], frame["save_scope"]) ==
                    ("host", "hosting", OBSERVATORY, scope.id)
                    and frame["pawns"].get("local", {}).get("name") == pawn["name"] and SCENE_KEYS <= frame.keys())

        try:
            scene_frame = await engine.bridge.wait_for(observed_scene, timeout=6)
        except TimeoutError:
            latest = engine.bridge.snapshot() or {}
            progress["last_scene_rows"] = sorted(SCENE_KEYS & latest.keys())
            progress["scene_status_error"] = engine.bridge.status_error
            raise
        assert engine.bridge.status_source == "memory"
        scene = scene_frame["native_scene"]
        assert (scene["active_map"], scene["saved_level"], scene["rest_level"], scene["instance_seed"], scene["status"]) == (
            OBSERVATORY, OBSERVATORY.rsplit("/", 1)[-1], OBSERVATORY.rsplit("/", 1)[-1], CHECKPOINT_SEED, "ok"), scene
        # The stock day cycle may already have advanced the restored checkpoint time.
        assert CHECKPOINT_SECONDS <= scene["game_seconds"] < CHECKPOINT_SECONDS + 3600, scene
        assert scene_frame[native_guest_clock.STATIC_WORLD_SEED] == {
            "map": OBSERVATORY, "value": CHECKPOINT_STATIC_SEED}, scene_frame
        rules = scene_frame["native_rules"]
        assert set(rules) == RULE_KEYS and all(type(value) is int for value in rules.values()), rules
        assert rules["replenish_loot"] == rules["save_on_level_transition"] == 1, rules
        assert all(value == scene_frame["native_reputation"].get(flag) for flag, value in CHECKPOINT_REPUTATION.items()), (
            scene_frame["native_reputation"])
        assert save_hashes() == expected_saves

        progress["step"] = "checkpointing"
        try:
            await engine.bridge.command("native-host-save-capture", GENERATION, timeout=5)
        except RuntimeError as error:
            assert str(error) == "host_save_capture_exists", error
        else:
            raise AssertionError("The native host overwrote the restored generation")
        assert save_hashes() == expected_saves

        host = service.Host(store, control, service.staged_build(work), link.make_server_identity(),
                            "127.0.0.1", port, False, None, native_backend=None, native_events=False,
                            native_guest=False, native_zones=True, authored_zones=True, native_profile=scope)
        host.last_game, host.last_seen = scene_frame, time.monotonic()
        original_revision = store.revision
        revision = await host.checkpoint_native(engine.bridge)
        durable = CampaignStore.read_existing(session_directory / "save",
                                              verify_world=service.verify_travel_checkpoint)
        captured = durable["world"]["native_host_save"]
        capture_reply = host.last_game["native_host_save"]
        assert revision == original_revision + 1 == durable["revision"], durable
        assert captured["slot"] != GENERATION and captured["map"] == OBSERVATORY
        assert captured["eather_remainder"] == TEST_EATHER_CARRY
        assert (capture_reply["state"], capture_reply["slot"], capture_reply["seed"], capture_reply["pawn"]) == (
            "captured", captured["slot"], CHECKPOINT_SEED, pawn["name"]), capture_reply
        assert capture_reply["backpack_count"] == restored["backpack_count"], capture_reply
        assert capture_reply["equipment_count"] == restored["equipment_count"], capture_reply
        native_host_save.verify_record(scope, captured)
        capture_file = native_host_save.slot_path(scope, captured["slot"])
        expected_saves[capture_file.relative_to(save_root).as_posix()] = captured["sha256"]
        assert save_hashes() == expected_saves

        progress["step"] = "returning"
        ready = await engine.release()
        returned = isolated(ready, None)
        assert returned > scene_frame["sequence"] and engine.returncode == 0 and engine.bridge.local_bridge is None
        assert ready[native_title_entry.KEY]["visible"] is True
        async with asyncio.timeout(6):
            while udp_ownership.owns_udp_port(title.pid, port):
                await asyncio.sleep(.025)

        assert [command["action"] for command in commands] == ["select", "resume", "capture", "return", "release"], commands
        assert [command["scope"] for command in commands] == [scope.id, scope.id, scope.id, scope.id, None], commands

        progress["step"] = "resuming_checkpoint"
        engine = EmbeddedEngine(title.pid, mailbox, saved, port, session_directory=session_directory)
        await engine.observe_title()
        engine.attach_local_bridge()
        await engine.select_save_scope(scope)
        resumed = await engine.resume_stock_host(scope, captured)
        assert resumed["sequence"] > returned and resumed["native_host_save"]["slot"] == captured["slot"], resumed
        assert resumed["native_host_save"]["seed"] == CHECKPOINT_SEED, resumed
        udp_ownership.verify_loopback_socket(title.pid, port)
        final = isolated(await engine.release(), None)
        assert final > resumed["sequence"]
        async with asyncio.timeout(6):
            while udp_ownership.owns_udp_port(title.pid, port):
                await asyncio.sleep(.025)

        assert_private_saved_tree(title.profile)
        assert save_hashes() == expected_saves and runtime._file_sha256(source) == CHECKPOINT_SHA256
        absent = ("status.tsv", "status.tsv.tmp", "command.tsv", "command-reply.tsv", "title-handoff-session.tsv")
        assert not any(os.path.lexists(mailbox / name) for name in absent), "The test used a Lua bridge file"
    finally:
        if engine.bridge.local_bridge is not None:
            engine.bridge.local_bridge.close()

    return {"verified": True, "pid": title.pid, "ordinary_attachment": True, "commands": commands,
            "scope": scope.id, "initial_sequence": initial, "host_sequence": hosted["sequence"],
            "solo_title_sequence": final, "host_save": restored, "source_sha256": CHECKPOINT_SHA256,
            "checkpoint_revision": revision, "captured_checkpoint": captured, "same_process_resume": resumed["sequence"],
            "host_scene_sequence": scene_frame["sequence"], "host_scene": {key: scene_frame[key] for key in sorted(SCENE_KEYS)},
            "solo_title_scene_absent": True,
            "loopback_port": port, "private_listener_closed": True, "copied_saves_unchanged": True}


async def run_fixture(title):
    progress = {"step": "startup"}
    receipt = title.bridge.directory / RESULT
    try:
        result = await verify(title, progress)
    except Exception as failure:
        runtime.write_json(receipt, {"verified": False, "pid": title.pid, **progress,
                                     "error_type": type(failure).__name__, "error": str(failure)[:1024]})
        raise
    runtime.write_json(receipt, result)

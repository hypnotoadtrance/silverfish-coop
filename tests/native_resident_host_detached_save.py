"""Proof for a detached stock guest save on an ordinary native listen host."""

import asyncio
import os
import re
import traceback
import uuid

from tools.silverfish import direct_ip, link, native_host_save, native_inventory, runtime, service
from tools.silverfish.campaign import CampaignStore
from tools.silverfish.control import Control
from tools.silverfish.embedded_engine import EmbeddedEngine, assert_private_saved_tree
from tools.silverfish.title_form_model import Selection
from tools.silverfish.title_handoff import _isolated_stock_title
from tools.silverfish.travel import OBSERVATORY


CAMPAIGN = "native-detached-save-proof"
HOST_RESULT = "native-host-detached-save-proof.json"
GUEST_RESULT = "native-guest-detached-save-proof.json"
HOST_TITLE_RESULT = "native-host-detached-save-title.json"
HOST_STARTUP_ERROR = "native-host-detached-save-startup-error.json"
SETTINGS = "native-host-detached-save-settings.json"
STARTING_HEALTH = 83
REJOIN_CHALLENGE = 173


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


async def message(path, matches=lambda value: True):
    def read():
        try:
            row = runtime.read_json(path, limit=16_384)
        except (FileNotFoundError, PermissionError):
            return None
        return row if matches(row) else None

    return await wait_for(read, path.name, timeout=30)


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


async def observe_host(work, engine, host):
    """Observe the real host worker without replacing admission or checkpoint handlers."""
    shared = workspace(work, "host")
    profile, campaign = engine.profile, engine.session_directory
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
    """Submit the same typed Load Game selection used by the resident title."""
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
    except Exception as error:
        runtime.write_json(shared / HOST_STARTUP_ERROR, {
            "pid": pid, "stage": stage, "error_type": type(error).__name__,
            "message": str(error)[:1024],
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
            created = await service._character_catalog(connection.session(), "Native detached guest", uuid.uuid4().hex)
            assert created["ok"], created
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

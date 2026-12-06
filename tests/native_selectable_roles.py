"""Prove ordinary Lua-free Host, Guest, and Host roles on one process."""

import asyncio
from contextlib import contextmanager
import ctypes
from ctypes import wintypes
import math
import os
from pathlib import Path
from shutil import copyfile
import socket
import time
import traceback
import uuid
from unittest.mock import patch

from tools.silverfish import direct_ip, native_anomaly_effects, native_host_save, native_session_exit, runtime, service
from tools.silverfish.campaign import CampaignStore
from tools.silverfish.control import status as control_status
from tools.silverfish.embedded_engine import EmbeddedEngine, ResidentRole, assert_private_saved_tree
from tools.silverfish.local_bridge import LocalCommandReplyUnavailable
from tools.silverfish.title_form_model import GuestCharacter, Selection
from tools.silverfish.title_handoff import Claim, _isolated_stock_title
from tools.silverfish.title_session import TitleSession
from tools.silverfish.travel import CROSSROADS, OBSERVATORY
from tools.silverfish.udp_ownership import owns_udp_port, verify_loopback_socket

from ._native_resident_host_detached_save_fixture import (
    ARMORED_CREATOR_PROFILE, CAMPAIGN, CREATOR_APPEARANCE, CREATOR_ARMOR, CREATOR_PROFILE,
    CREATOR_WATCHDOG, CREATOR_WATCHDOG_INPUT,
    CREATOR_WATCHDOG_PROOF, NEW_CAMPAIGN, SELECTABLE_SETTINGS, STOCK_HOST_CREATOR_FLAG, character_state, fingerprint,
    message, stock_pause_exit, wait_for, worker_events, workspace,
)
from ._native_stock_zone_travel_fixture import (
    StockZoneFixture, STOCK_MAP_PACKAGE_FLAG, STOCK_ZONE_TRAVEL_FLAG, UNLISTED_MAP, local_inventory,
    quick_slot_proof, quick_slot_row, travel_guest, travel_host,
)


FLAG = "SILVERFISH_COOP_NATIVE_SELECTABLE_ROLE_PROOF"
SETTINGS = SELECTABLE_SETTINGS
NEUTRAL = runtime.NATIVE_RESIDENT_TITLE_STATUS
ROLE = {"host": runtime.NATIVE_RESIDENT_HOST_STATUS, "guest": runtime.NATIVE_RESIDENT_GUEST_STATUS}
NAME = "Selectable role scout"
FIRST_ARRIVAL = "first_guest_arrival"
SAVED_ARRIVAL = "saved_guest_arrival"
WORLD_BEFORE_JOIN = "world_before_guest_join"
STREAMED_TIMED_PICKUP = "streamed_timed_pickup"
RESTORED_FLAYER = "restored_flayer_combat"
SPENT_LAUNCHER_GAS = "spent_launcher_gas_on_rejoin"
ACTIVE_LAUNCHER_EFFECTS = "active_launcher_effects_on_rejoin"
EXTINGUISHED_ACID = "extinguished_acid_on_rejoin"
COLD_RESTART = "cold_guest_restart"
UNREACHABLE_HOST = "unreachable_host"
HOST_WORKER_FAILURE = "host_worker_failure"
HOST_CHECKPOINT_RECOVERY = "host_checkpoint_recovery"
PAUSE_OFFER_RECOVERY = "pause_offer_recovery"
LOST_JOIN_REPLIES = "lost_join_replies"


def context(work):
    seat = work.parent.name
    replica = {"host": "a", "guest": "b"}[seat]
    assert os.environ.get(FLAG) == "1" and os.environ.get("SILVERFISH_COOP_NATIVE_SELECTABLE_ROLE") == "1"
    assert all(os.environ.get(flag) != "1" for flag in
               ("SILVERFISH_COOP_NATIVE_HOST_STATUS", "SILVERFISH_COOP_NATIVE_GUEST_STATUS"))
    shared = workspace(work, seat)
    image = runtime.content_root(work)
    assert image.name == replica.upper() and shared.parent.parent == image.parent / "proof"
    return shared, replica


def role_frame(frame, role, bridge, *, area=OBSERVATORY):
    assert bridge.status_source == "memory" and bridge.local_bridge is not None
    assert {key for key in (*ROLE.values(), NEUTRAL) if frame.get(key) is True} == {ROLE[role]}, frame
    assert frame["map"] == area and frame["save_scope"], frame
    assert type(frame["sequence"]) is int and frame["sequence"] > 0
    return frame["sequence"]


def checkpoint(engine):
    return CampaignStore.read_existing(
        engine.session_directory / "save", verify_world=service.verify_travel_checkpoint,
        verify_checkpoint=lambda data: native_host_save.verify_checkpoint(engine.profile, data),
    )


def stock_files(engine):
    directory = engine.profile / "Saved/SaveGames"
    return {path: value for path, value in fingerprint(engine.profile).items() if Path(path).parent == directory}


def pawn_position(frame, slot, pawn):
    current = frame.get("pawns", {}).get(slot, {})
    point = current.get("location", ())
    if (frame.get("map") == OBSERVATORY and current.get("name") == pawn and isinstance(point, (tuple, list))
            and len(point) == 3
            and all(type(axis) in (float, int) and math.isfinite(axis) for axis in point)):
        return tuple(point)
    return None


async def stage_guest_arrival(host, pause_exit, pawn, *, origin=None):
    origin = origin if origin is not None else pawn_position(host.last_game, "local", pawn)
    assert origin is not None and host.last_game["remote_clients"] == 0, host.last_game.get("pawns")
    fixture = StockZoneFixture(host, pause_exit, "host")
    moved = await fixture.action(5, pawn)
    assert moved == b"stock_door_approach_positioned", moved
    previous = None
    previous_sequence = None
    steady_since = 0.
    clock = asyncio.get_running_loop().time

    def host_at_door():
        nonlocal previous, previous_sequence, steady_since
        frame = host.last_game
        point = pawn_position(frame, "local", pawn)
        sequence = frame.get("sequence")
        if not point or math.dist(origin, point) < 1500 or sequence == previous_sequence:
            return None
        previous_sequence = sequence
        now = clock()
        if previous is None or math.dist(previous, point) > 2.:
            steady_since, previous = now, point
        return point if now - steady_since >= 1.0 else None

    anchor = await wait_for(host_at_door, "the host settled at least 15 metres from the starting position", timeout=8)
    return {"origin": origin, "anchor": anchor}


async def stock_world_before_join(fixture, staged=None):
    from ._native_stock_zone_travel_fixture import (
        OBSERVATORY_GAS_LAMPS, STOCK_GAS_LAMP_ACTION, await_stock_media,
        await_stock_power, prove_broken_gas_lamps,
    )

    if staged is None:
        for actor in OBSERVATORY_GAS_LAMPS:
            state = await fixture.action(28, actor)
            assert b"\tintact\t" in state, (actor, state)
            broken = await fixture.action(STOCK_GAS_LAMP_ACTION, f"break@{actor}")
            assert broken == b"stock_gas_lamp_break_invoked", (actor, broken)
        television = (await fixture.action(26)).decode("ascii")
        assert television.startswith("Prop_TV_"), television
        stock = await fixture.action(28, television)
        assert stock == b"power\t0\tnone", (television, stock)
        press = await fixture.action(27, television)
        assert press == b"stock_interact_pressed", (television, press)
        filename = None
    else:
        television, filename = staged["television"], staged["media"]
    await prove_broken_gas_lamps(fixture)
    await await_stock_power(fixture, television, True)
    return {"television": television, "media": await await_stock_media(fixture, television, filename),
            "broken_lamps": list(OBSERVATORY_GAS_LAMPS)}


async def verify_guest_arrival_on_host(shared, host, identity, character, guest_pawn, *, saved_slot=None):
    case, key = ("saved", SAVED_ARRIVAL) if saved_slot else ("first", FIRST_ARRIVAL)
    staged = identity[key]
    assert "error" not in staged, staged

    def arrival():
        if (host.control.generation, host.zone_epoch) != (identity["session"], identity["visit"]):
            return None
        owner = host.native_recipients().get(character, {})
        anchor = pawn_position(host.last_game, "local", identity["pawn"])
        point = pawn_position(host.last_game, owner.get("alias"), guest_pawn)
        if owner.get("pawn") == guest_pawn and anchor and point and math.dist(anchor, point) <= 300:
            return anchor, point
        return None

    anchor, position = await wait_for(arrival, f"the host's view of the {case} guest beside their pawn", timeout=9)
    # The staging teleport may leave the capsule above ground until stock movement settles.
    assert math.dist(anchor[:2], staged["anchor"][:2]) < 25 and math.dist(position, staged["origin"]) > 1000, (
        staged, anchor, position,
    )
    events = [event for event in worker_events(host.control) if event.get("character_id") == character
              and event.get("pawn") == guest_pawn]
    arrivals = [event["result"] for event in events if event.get("event") == "native_guest_travel_arrival"
                and event.get("map") == OBSERVATORY]
    assert arrivals == ["guest_join_near_host"], events
    if saved_slot:
        restored = [event["slot"] for event in events if event.get("event") == "native_guest_save_restored"]
        rebound = host.last_game.get("native_guest_save_rebound", {}).get(character) == guest_pawn
        if rebound:
            assert host.pending_guest_saves[character][0] == guest_pawn, events
        else:
            assert restored == [saved_slot], events
    runtime.write_json(shared / f"b-{case}-guest-position.json", {
        "session": identity["session"], "visit": identity["visit"], "map": OBSERVATORY, "character": character,
        "anchor": anchor, "position": position, "distance_from_start": math.dist(staged["origin"], position),
        "distance_from_host": math.dist(anchor, position), "saved_slot": saved_slot,
    })


async def verify_guest_arrival_on_guest(shared, client, identity, *, case="first"):
    host = await message(shared / f"b-{case}-guest-position.json", lambda row: all(row.get(key) == identity[key]
                         for key in ("session", "visit", "map", "character")), timeout=12)

    def placed():
        if (client.host_session, client.zone_epoch) != (identity["session"], identity["visit"]):
            return None
        point = pawn_position(client.last_game, "local", identity["pawn"])
        return point if point and math.dist(host["position"], point) <= 50 else None

    position = await wait_for(placed, f"the {case} guest's local position matching the host's view", timeout=9)
    runtime.write_json(shared / f"a-{case}-guest-position.json", {
        **identity, "position": position, "distance_from_host_view": math.dist(host["position"], position),
    })


async def observe_saved_arrival_on_host(shared, engine, host, pause_exit, identity, character, record, bound,
                                       *, gas_ready_at=None, active_effects=False, acid=False):
    from ._native_stock_door_live_fixture import run_optional
    from ._native_stock_dock_combat_proof_fixture import (
        clear_active_launcher_effects, clear_spent_launcher_gas, observe_active_launcher_effects,
        read_launcher_payload, stage_active_launcher_effects, stage_extinguished_acid, wait_gas_phase,
    )

    previous = await message(shared / "a-saved-guest-before-quit.json", lambda row: (
        row.get("session"), row.get("visit"), row.get("character")) == (
            identity["session"], host.zone_epoch, character))
    pawn = host.last_game["pawns"]["local"]["name"]
    attempt = {**identity, "map": OBSERVATORY, "visit": host.zone_epoch, "character": character, "pawn": pawn}
    def matches(row):
        return all(row.get(key) == attempt[key] for key in ("session", "visit", "map", "character"))

    acid_fixture = StockZoneFixture(host, pause_exit, "host") if acid else None
    acid_cleared = False

    async def clear_acid():
        nonlocal acid_cleared
        assert await acid_fixture.action(194, "acid-clear") == b"stock-acid-cleared"
        acid_cleared = True

    try:
        if active_effects:
            assert gas_ready_at is None, "Select one launcher rejoin scenario per campaign"
            await stage_active_launcher_effects(StockZoneFixture(host, pause_exit, "host"))
            attempt[ACTIVE_LAUNCHER_EFFECTS] = True
            attempt["launcher_effects_started_at"] = time.monotonic()
        if not acid:
            try:
                attempt[SAVED_ARRIVAL] = await stage_guest_arrival(host, pause_exit, pawn, origin=previous["position"])
            except AssertionError as error:
                attempt[SAVED_ARRIVAL] = {"error": str(error)}
        if gas_ready_at is not None:
            # The stock canister stops venting after 80 seconds and removes
            # its child ten seconds later. Let that happen with no guest.
            await asyncio.sleep(max(0., gas_ready_at - time.monotonic()))
            attempt[SPENT_LAUNCHER_GAS] = True
        if active_effects:
            # A fresh local fuse must differ from the host's by more than the fade duration.
            elapsed = time.monotonic() - attempt["launcher_effects_started_at"]
            await asyncio.sleep(max(0., 8. - elapsed))
        if acid:
            acid_revision = checkpoint(engine)["revision"]
            attempt[EXTINGUISHED_ACID] = await stage_extinguished_acid(acid_fixture, host)
        runtime.write_json(shared / "b-saved-guest-ready.json", attempt)
        await message(shared / "a-saved-guest-joined.json", matches, timeout=52)
        returning = await wait_for(bound, "the restored character's new stock binding", timeout=20)
        if not acid:
            await run_optional(shared, attempt, "b", verify_guest_arrival_on_host(
                shared, host, attempt, character, returning, saved_slot=record["slot"]),
                name="saved-guest-arrival", area=OBSERVATORY, timeout=27)
        else:
            assert returning != previous["pawn"], previous
            runtime.write_json(shared / "b-stock-acid-rejoin-binding.json", {
                **attempt, "saved_slot": record["slot"], "host_guest_pawn": returning,
            })
        if gas_ready_at is not None:
            async def observe_spent_gas():
                fixture = StockZoneFixture(host, pause_exit, "host")
                await wait_gas_phase(fixture, b"retired", 8)
                canister = await read_launcher_payload(fixture, "gas")
                runtime.write_json(shared / "b-spent-launcher-gas.json", {**attempt, **canister})
                await message(shared / "a-spent-launcher-gas.json", matches, timeout=16)

            await run_optional(shared, attempt, "b", observe_spent_gas(),
                               name="spent-launcher-gas", area=OBSERVATORY, timeout=26)
        if active_effects:
            await run_optional(shared, attempt, "b", observe_active_launcher_effects(
                shared, StockZoneFixture(host, pause_exit, "host"), attempt, host=True),
                name="active-launcher-effects", area=OBSERVATORY, timeout=232)
        if acid:
            async def verify_acid_return():
                stage = attempt[EXTINGUISHED_ACID]
                name = stage["name"]

                def extinguished_row():
                    return next((row for row in host.last_game.get(native_anomaly_effects.ACID_POOLS, ())
                                 if row.startswith(f"{name}:e:")), None)

                roster = await wait_for(extinguished_row, "the host's extinguished pool roster after rejoin", timeout=12)
                observed = await message(shared / "a-stock-acid-rejoin-residue.json", matches, timeout=18)
                assert observed["verified"] and observed["name"] == name, observed
                assert checkpoint(engine)["revision"] == acid_revision
                assert bound() == returning and host.control.generation == attempt["session"]
                await clear_acid()
                await wait_for(lambda: not any(row.startswith(name + ":")
                               for row in host.last_game.get(native_anomaly_effects.ACID_POOLS, ())), "the host pool retirement")
                runtime.write_json(shared / "b-stock-acid-rejoin-retired.json", {**attempt, "verified": True, "roster": roster})
                await message(shared / "a-stock-acid-rejoin-retired.json", matches, timeout=16)

            await run_optional(shared, attempt, "b", verify_acid_return(),
                               name="extinguished-acid-rejoin", area=OBSERVATORY, timeout=45)
    finally:
        if acid and not acid_cleared:
            await clear_acid()
        if attempt.get(ACTIVE_LAUNCHER_EFFECTS):
            await clear_active_launcher_effects(StockZoneFixture(host, pause_exit, "host"))
        if gas_ready_at is not None:
            await clear_spent_launcher_gas(StockZoneFixture(host, pause_exit, "host"))
    quit_receipt = await message(shared / "a-saved-guest-quit.json", matches)
    await wait_for(lambda: host.last_game.get("remote_clients") == 0, "the restored guest's stock Quit retirement")
    committed = checkpoint(engine)
    assert committed["revision"] == quit_receipt["revision"]
    assert bound() is None and host.control.generation == identity["session"]
    return committed


async def verify_saved_arrival_on_guest(shared, client, pause_exit, identity, *, check_position=True):
    before = runtime.read_json(shared / "a-saved-guest-before-quit.json")
    assert before["pawn"] != identity["pawn"] and before["character"] == identity["character"], (before, identity)
    if check_position:
        await verify_guest_arrival_on_guest(shared, client, identity, case="saved")
    await wait_for(lambda: client.guest_inventory_bootstrap.ready(client), "the restored guest's stock inventory", timeout=12)
    fixture = StockZoneFixture(client, pause_exit, "guest")
    inventory = await local_inventory(fixture, NAME)
    assert inventory == before["inventory"], (before["inventory"], inventory)
    if guid := before.get("sidearm_guid"):
        restored = quick_slot_row(await fixture.action(17, guid), guid, selected=None)
        runtime.write_json(shared / "a-saved-guest-sidearm.json", {**identity, "stock_slot": restored})


async def run_host_update_fixture(work, controller, relay, transport):
    shared, replica = context(work)
    if replica != "b" or runtime.read_json(shared / SETTINGS).get(HOST_WORKER_FAILURE) is not True:
        await relay(transport)
        return

    async def fail_after_guest_gameplay():
        await message(shared / "b-host-worker-trigger.json", lambda row: row.get("session") == controller.control.generation,
                      timeout=420)
        raise RuntimeError("private background fault test")

    async with asyncio.TaskGroup() as tasks:
        tasks.create_task(fail_after_guest_gameplay())
        await relay(transport)


async def observe_host(work, engine, host, pause_exit):
    shared, replica = context(work)
    frame = host.last_game
    options = runtime.read_json(shared / SETTINGS)
    restored_flayer = replica == "b" and options.get(RESTORED_FLAYER) is True
    starting_area = CROSSROADS if restored_flayer else OBSERVATORY
    sequence = role_frame(frame, "host", engine.bridge, area=starting_area)
    assert (frame["state"], frame["mode"], frame["server_connection"]) == ("hosting", "host", False), frame
    before = checkpoint(engine)
    scope = native_host_save.checkpoint_profile(engine.profile, before)
    assert host.native_profile == scope and frame["save_scope"] == scope.id
    pawn = frame["pawns"]["local"]["name"]
    restored = frame["native_host_save"]
    assert (restored["state"], restored["slot"], restored["pawn"]) == (
        "restored", before["world"]["native_host_save"]["slot"], pawn), restored
    relay = await wait_for(lambda: host.relay, f"{replica} native listener")
    await asyncio.to_thread(verify_loopback_socket, engine.pid, host.port)
    evidence = {"pid": engine.pid, "session": host.control.generation, "visit": host.zone_epoch,
                "scope": scope.id, "pawn": pawn, "sequence": sequence, "port": host.port,
                "restored": before["world"]["native_host_save"], "revision_before": before["revision"]}

    if replica == "a":
        label = "second" if (shared / "a-host-first.json").is_file() else "first"
        current = lambda: fingerprint(engine.profile, engine.session_directory)
        fault = shared / "a-host-unsafe-checkpoint.json"
        if (label == "second" and runtime.read_json(shared / SETTINGS).get(HOST_CHECKPOINT_RECOVERY) is True
                and not fault.exists()):
            from tools.silverfish.title_session import STATUS_FILE

            await message(engine.bridge.directory / STATUS_FILE, lambda row: row.get("state") == "ready")
            runtime.write_json(fault, {**evidence, "fingerprint": {path: list(value) for path, value in current().items()}})
            host.native_checkpoint_unsafe = host.stopping = True
            return
        retire = label == "second" and runtime.read_json(shared / SETTINGS).get(PAUSE_OFFER_RECOVERY) is True
        final, pause = await stock_pause_exit(host, pause_exit, "save_and_quit", current(), current, retire_offer=retire)
        committed = checkpoint(engine)
        assert committed["revision"] == final["revision"] > before["revision"], final
        runtime.write_json(shared / f"a-host-{label}.json", {
            **evidence, "pause": pause, "checkpoint": committed["world"]["native_host_save"],
            "revision": committed["revision"], "verified": True,
        })
        return

    if options.get(FIRST_ARRIVAL) is True:
        try:
            evidence[FIRST_ARRIVAL] = await stage_guest_arrival(host, pause_exit, pawn)
        except AssertionError as error:
            evidence[FIRST_ARRIVAL] = {"error": str(error)}
    if options.get(WORLD_BEFORE_JOIN) is True:
        assert host.last_game["remote_clients"] == 0
        files = fingerprint(engine.profile, engine.session_directory)
        evidence[WORLD_BEFORE_JOIN] = await stock_world_before_join(StockZoneFixture(host, pause_exit, "host"))
        assert host.last_game["remote_clients"] == 0 and fingerprint(engine.profile, engine.session_directory) == files
    runtime.write_json(shared / "b-host-ready.json", evidence)
    joined = await message(shared / "a-guest-joined.json", lambda row: row.get("session") == evidence["session"],
                           timeout=60)
    assert joined["visit"] == evidence["visit"] and joined["pid"] != engine.pid
    character = joined["character"]

    def bound():
        recipient = host.native_recipients().get(character, {})
        target = recipient.get("pawn")
        owner = host.last_game.get("native_guest_save_members", {}).get(target, {})
        return target if recipient.get("connected") and owner.get("state") == "bound" else None

    guest_pawn = await wait_for(bound, "the detached guest on B", timeout=20)
    assert guest_pawn != pawn and host.last_game["remote_clients"] == 1
    current = checkpoint(engine)
    assert not character_state(current, character).get("native_guest_save"), current
    admission = {}
    if runtime.read_json(shared / SETTINGS).get("armored_guest") is True:
        inventory = await engine.bridge.capture_guest_inventory(
            evidence["session"], evidence["visit"], frame["map"], character, guest_pawn,
        )
        assert inventory.startswith(b"inventory-layout\t")
        armor = [row.split(b"\t", 5) for row in inventory.splitlines() if row.startswith(b"item\tarmor\t")]
        assert len(armor) == 1 and armor[0][2] == b"0" and armor[0][4] == CREATOR_ARMOR, armor
        admission["starter_armor"] = armor[0][4].decode("ascii")
    runtime.write_json(shared / "b-guest-bound.json", {
        **evidence, "character": character, "guest_pawn": guest_pawn, "before_guest_quit": current["revision"],
        **admission,
    })
    if restored_flayer:
        from ._native_stock_door_live_fixture import run_optional
        from ._native_stock_zone_travel_fixture import prove_restored_flayer_combat

        identity = {**joined, "map": CROSSROADS}
        await run_optional(shared, identity, "b", prove_restored_flayer_combat(
            shared, StockZoneFixture(host, pause_exit, "host"), identity, engine=engine, host=host,
            pawn=guest_pawn, checkpoint=checkpoint), name="restored-flayer", area=CROSSROADS, timeout=135)
    if options.get(STREAMED_TIMED_PICKUP) is True:
        from ._native_stock_placed_pickup_proof_fixture import prove_host_streamed_timed

        await prove_host_streamed_timed(shared, StockZoneFixture(host, pause_exit, "host"), engine, host,
                                        {**joined, "map": frame["map"]}, checkpoint,
                                        claim=options.get("streamed_timed_claim") is True)
    if options.get(COLD_RESTART) is True:
        from ._native_selectable_recovery_fixture import cold_host, cold_travel_wipe_host, cold_wipe_host

        prove = cold_wipe_host if options.get("cold_wipe") is True else cold_host
        if options.get("cold_wipe_travel") is True:
            prove = cold_travel_wipe_host
        selection = {}
        if options.get("cold_wipe_travel_settled") is True:
            selection["settled"] = True
        if options.get("cold_wipe_travel_expired") is True:
            selection["expired"] = True
        if options.get("cold_wipe_travel_loading") is True:
            selection["loading"] = True
        if options.get("cold_wipe_prepared") is True:
            selection["prepared"] = True
        if options.get("cold_wipe_settled") is True:
            selection["settled"] = True
        await prove(shared, engine, host, pause_exit, evidence, character, bound, checkpoint, **selection)
        before_end = checkpoint(engine)
        assert character_state(before_end, character)["native_guest_save"]["character_id"] == character
        final = await host.end_session(engine.bridge, relay)
        saved = checkpoint(engine)
        assert saved["revision"] == final["revision"] > before_end["revision"]
        assert character_state(saved, character)["native_guest_save"]["character_id"] == character
        return
    if options.get(FIRST_ARRIVAL) is True:
        from ._native_stock_door_live_fixture import run_optional

        await run_optional(shared, {**evidence, "map": OBSERVATORY}, "b",
                           verify_guest_arrival_on_host(shared, host, evidence, character, guest_pawn),
                           name="first-guest-arrival", area=OBSERVATORY, timeout=27)
    if os.environ.get(STOCK_ZONE_TRAVEL_FLAG) == "1" and options.get("stock_level_crossings", True):
        guest_pawn = await travel_host(shared, engine, host, pause_exit, evidence, character, guest_pawn,
                                       NAME, checkpoint, bound)
        if runtime.read_json(shared / SETTINGS).get("transport_recovery") is True:
            from ._native_selectable_recovery_fixture import host as recover_host

            fixture = StockZoneFixture(host, pause_exit, "host") if options.get("recover_stock_power") is True else None
            guest_pawn = await recover_host(shared, engine, host, evidence, character, bound, checkpoint, role_frame,
                                            power_fixture=fixture)
        current = checkpoint(engine)
        pawn = host.last_game["pawns"]["local"]["name"]
    if options.get(HOST_WORKER_FAILURE) is True:
        before_fault = checkpoint(engine)["revision"]
        fault_scope = {"session": evidence["session"], "visit": host.zone_epoch, "character": character}
        runtime.write_json(shared / "b-host-worker-trigger.json", fault_scope)

        def log_entry():
            return next((row for row in worker_events(host.control)
                         if (row.get("event"), row.get("worker")) == ("host_worker_failed", "world-updates")), None)

        diagnostic = await wait_for(log_entry, "the host worker failure diagnostic")
        assert diagnostic["error_type"] == "ExceptionGroup" and not diagnostic["faults_truncated"], diagnostic
        leaf, = diagnostic["faults"]
        assert (leaf["type"], leaf["function"]) == ("RuntimeError", "fail_after_guest_gameplay"), diagnostic
        assert not host.stopping and host.last_game["remote_clients"] == 1 and bound() == guest_pawn
        runtime.write_json(shared / "b-host-worker-continued.json", {**fault_scope, "faults": diagnostic["faults"]})
        confirmed = await message(shared / "a-host-worker-snapshot.json",
                                  lambda row: all(row.get(key) == value for key, value in fault_scope.items()))
        assert not host.stopping and checkpoint(engine)["revision"] == before_fault and confirmed["verified"]
        runtime.write_json(shared / "b-host-worker-proof.json", {
            **fault_scope, "verified": True, "faults": diagnostic["faults"], "revision": before_fault,
        })
    gas_ready_at = None
    if options.get(SPENT_LAUNCHER_GAS) is True:
        from ._native_stock_dock_combat_proof_fixture import stage_launcher_gas

        fixture = StockZoneFixture(host, pause_exit, "host")
        try:
            await stage_launcher_gas(fixture)
            gas_ready_at = time.monotonic() + 93
            stage = {"verified": True}
        except (AssertionError, ValueError, OSError) as error:
            stage = {"verified": False, "error": repr(error)}
        runtime.write_json(shared / "b-spent-launcher-gas-ready.json", {
            "session": evidence["session"], "visit": host.zone_epoch, "character": character, **stage,
        })
    quit_receipt = await message(shared / "a-guest-quit.json", lambda row: row.get("session") == evidence["session"])
    assert (quit_receipt["character"], quit_receipt["visit"]) == (character, host.zone_epoch)
    await wait_for(lambda: host.last_game.get("remote_clients") == 0, "the stock Guest Quit retirement")
    committed = checkpoint(engine)
    record = character_state(committed, character)["native_guest_save"]
    assert committed["revision"] == quit_receipt["revision"] > current["revision"]
    assert record["slot"] != committed["world"]["native_host_save"]["slot"]
    native_host_save.guest_record(scope, record, character)
    assert role_frame(host.last_game, "host", engine.bridge, area=starting_area) > sequence
    assert host.control.generation == evidence["session"] and host.last_game["pawns"]["local"]["name"] == pawn
    runtime.write_json(shared / "b-guest-checkpoint.json", {
        **evidence, "character": character, "guest_save": record, "revision": committed["revision"],
        "guest_pawn": guest_pawn, "host_stayed_in_world": True,
    })
    if options.get(SAVED_ARRIVAL) is True:
        committed = await observe_saved_arrival_on_host(
            shared, engine, host, pause_exit, evidence, character, record, bound, gas_ready_at=gas_ready_at,
            active_effects=options.get(ACTIVE_LAUNCHER_EFFECTS) is True,
            acid=options.get(EXTINGUISHED_ACID) is True,
        )
    if options.get(UNREACHABLE_HOST) is True:
        before = checkpoint(engine)
        marker = {**evidence, "character": character, "revision": before["revision"]}
        runtime.write_json(shared / "b-host-link-timeout-ready.json", marker)
        returned = await message(shared / "a-host-link-timeout-returned.json", lambda row: (
            row.get("session"), row.get("character"), row.get("pid")) ==
            (evidence["session"], character, joined["pid"]), timeout=75)
        assert checkpoint(engine)["revision"] == before["revision"] and not host.stopping
        assert host.control.generation == evidence["session"] and host.last_game["state"] == "hosting"
        lease = host.store.status()["leases"]
        assert any(row["character_id"] == character and row["state"] == "reserved" for row in lease), lease
        runtime.write_json(shared / "b-host-link-timeout-proof.json", {
            **marker, "guest": returned, "verified": True, "host_stayed_in_world": True,
        })
    await message(shared / "a-result.json", lambda row: row.get("pid") == joined["pid"], timeout=60)
    final = await host.end_session(engine.bridge, relay)
    assert final["revision"] > committed["revision"]


async def observe_guest(client, pause_exit):
    engine = client.bridge.process
    shared, replica = context(engine.session_directory.parents[1])
    assert replica == "a"
    frame = await wait_for(lambda: client.last_game if client.last_game.get("state") == "connected" else None,
                           "the authenticated native guest world", timeout=30)
    options = runtime.read_json(shared / SETTINGS)
    resumed_cross_map = (options.get("cold_wipe_travel") is True and not options.get("cold_wipe_travel_expired")
                         and not options.get("cold_wipe_travel_loading") and (shared / "b-cold-armed.json").is_file())
    restored_flayer = options.get(RESTORED_FLAYER) is True
    sequence = role_frame(frame, "guest", client.bridge, area=CROSSROADS if resumed_cross_map or restored_flayer else OBSERVATORY)
    assert (frame["state"], frame["mode"], frame["server_connection"]) == ("connected", "client", True), frame
    character = client.invite["character_id"]
    assert frame["save_scope"] == uuid.UUID(character).hex
    identity = {"pid": engine.pid, "character": character, "session": client.host_session, "visit": client.zone_epoch,
                "scope": frame["save_scope"], "pawn": frame["pawns"]["local"]["name"], "sequence": sequence}
    if options.get(UNREACHABLE_HOST) is True and (shared / "b-host-link-timeout-ready.json").is_file():
        from ._native_selectable_recovery_fixture import drop_guest_datagrams

        ready = runtime.read_json(shared / "b-host-link-timeout-ready.json")
        assert (ready["session"], ready["character"]) == (identity["session"], character)
        transport = client.transport
        peer = client.invite["host"], client.invite["port"]
        before = fingerprint(engine.profile)
        with drop_guest_datagrams(transport, peer) as dropped:
            await wait_for(lambda: client.host_link_lost_at is not None and not transport.connected,
                           "a real guest UDP timeout without an authenticated close", timeout=23)
            assert transport.session_end is None and not client.stopping
            if options.get("offline_pause_exit") is True:
                current = lambda: fingerprint(engine.profile)
                receipt, pause = await stock_pause_exit(client, pause_exit, "quit_to_menu", before, current, role="guest")
                assert receipt == {"offline": True} and client.session_stop_reason == native_session_exit.GUEST_LEFT_OFFLINE
            else:
                # The worker and Unreal still take their normal paths after the elapsed grace period.
                client.host_link_lost_at -= service.DEFAULT_RECONNECT_GRACE
                await wait_for(lambda: client.stopping and client.session_stop_reason == native_session_exit.HOST_UNREACHABLE,
                               "the unreachable-host recovery decision", timeout=10)
                pause = None
            assert transport.session_end is None and dropped["send"] > 0
        assert fingerprint(engine.profile) == before
        runtime.write_json(shared / "a-host-link-timeout-observed.json", {
            **identity, "verified": True, "packets_dropped": dropped["send"], "stock_files_unchanged": True,
            "pause": pause, "stop_reason": client.session_stop_reason,
        })
        return
    if options.get(COLD_RESTART) is True:
        from ._native_selectable_recovery_fixture import cold_guest, cold_travel_wipe_guest, cold_wipe_guest

        prove = cold_wipe_guest if options.get("cold_wipe") is True else cold_guest
        if options.get("cold_wipe_travel") is True:
            prove = cold_travel_wipe_guest
        selection = {}
        if options.get("cold_wipe_travel_settled") is True:
            selection["settled"] = True
        if options.get("cold_wipe_travel_expired") is True:
            selection["expired"] = True
        if options.get("cold_wipe_travel_loading") is True:
            selection["loading"] = True
        if options.get("cold_wipe_prepared") is True:
            selection["prepared"] = True
        if options.get("cold_wipe_settled") is True:
            selection["settled"] = True
        await prove(shared, client, pause_exit, {**identity, "map": frame["map"]}, **selection)
        return
    if options.get(SAVED_ARRIVAL) is True and (shared / "b-saved-guest-ready.json").is_file():
        from ._native_stock_door_live_fixture import run_optional
        from ._native_stock_dock_combat_proof_fixture import (
            observe_active_launcher_effects, observe_rejoined_acid, verify_spent_launcher_gas,
        )

        identity["map"] = OBSERVATORY
        runtime.write_json(shared / "a-saved-guest-joined.json", identity)
        ready = runtime.read_json(shared / "b-saved-guest-ready.json")
        if ready.get(EXTINGUISHED_ACID):
            await verify_saved_arrival_on_guest(shared, client, pause_exit, identity, check_position=False)
        else:
            await run_optional(shared, identity, "a", verify_saved_arrival_on_guest(shared, client, pause_exit, identity),
                               name="saved-guest-arrival", area=OBSERVATORY, timeout=27)
        if ready.get(SPENT_LAUNCHER_GAS) is True:
            async def observe_spent_gas():
                canister = await message(shared / "b-spent-launcher-gas.json", lambda row: all(
                    row.get(key) == identity[key] for key in ("session", "visit", "map", "character")), timeout=14)
                sample = await verify_spent_launcher_gas(StockZoneFixture(client, pause_exit, "guest"), canister)
                runtime.write_json(shared / "a-spent-launcher-gas.json", {**identity, **sample})

            await run_optional(shared, identity, "a", observe_spent_gas(), name="spent-launcher-gas", area=OBSERVATORY,
                               timeout=26)
        if ready.get(ACTIVE_LAUNCHER_EFFECTS) is True:
            await run_optional(shared, identity, "a", observe_active_launcher_effects(
                shared, StockZoneFixture(client, pause_exit, "guest"), identity),
                name="active-launcher-effects", area=OBSERVATORY, timeout=232)
        if stage := ready.get(EXTINGUISHED_ACID):
            await run_optional(shared, identity, "a", observe_rejoined_acid(
                shared, StockZoneFixture(client, pause_exit, "guest"), identity, stage),
                name="extinguished-acid-rejoin", area=OBSERVATORY, timeout=45)
        current = lambda: fingerprint(engine.profile)
        departure, pause = await stock_pause_exit(client, pause_exit, "quit_to_menu", current(), current, role="guest",
                                                 retire_offer=options.get(PAUSE_OFFER_RECOVERY) is True)
        assert departure["retirement_confirmed"] is True, departure
        runtime.write_json(shared / "a-saved-guest-quit.json", {**identity, "pause": pause, "revision": departure["revision"]})
        return
    runtime.write_json(shared / "a-guest-joined.json", identity)
    admission = await message(shared / "b-guest-bound.json", lambda row: (
        row.get("character"), row.get("session"), row.get("visit")) == (
            character, identity["session"], identity["visit"]))
    if options.get(WORLD_BEFORE_JOIN) is True:
        files = fingerprint(engine.profile)
        staged = admission[WORLD_BEFORE_JOIN]
        replicated = await stock_world_before_join(StockZoneFixture(client, pause_exit, "guest"), staged)
        assert replicated == staged and fingerprint(engine.profile) == files
        runtime.write_json(shared / "a-world-before-join-proof.json", {**identity, **replicated, "verified": True})
    if options.get(STREAMED_TIMED_PICKUP) is True:
        from ._native_stock_placed_pickup_proof_fixture import prove_guest_streamed_timed

        await prove_guest_streamed_timed(shared, StockZoneFixture(client, pause_exit, "guest"), client,
                                         {**identity, "map": frame["map"]},
                                         claim=options.get("streamed_timed_claim") is True)
    if restored_flayer:
        from ._native_stock_door_live_fixture import run_optional
        from ._native_stock_zone_travel_fixture import prove_restored_flayer_combat

        flayer_scope = {**identity, "map": CROSSROADS}
        await run_optional(shared, flayer_scope, "a", prove_restored_flayer_combat(
            shared, StockZoneFixture(client, pause_exit, "guest"), flayer_scope, client=client),
            name="restored-flayer", area=CROSSROADS, timeout=135)
    if options.get(FIRST_ARRIVAL) is True:
        from ._native_stock_door_live_fixture import run_optional

        arrival = {**identity, "map": OBSERVATORY}
        await run_optional(shared, arrival, "a", verify_guest_arrival_on_guest(shared, client, arrival),
                           name="first-guest-arrival", area=OBSERVATORY, timeout=27)
    if options.get("armored_guest") is True:
        assert admission.get("starter_armor") == CREATOR_ARMOR.decode("ascii"), admission
        await wait_for(lambda: client.guest_inventory_bootstrap.ready(client),
                       "the guest's projected stock starter outfit", timeout=18)
        assert client.last_game["pawns"]["local"]["name"] == identity["pawn"]
        assert client.last_game["save_scope"] == identity["scope"]
        runtime.write_json(shared / "a-armored-guest-proof.json", {
            **identity, "starter_armor": admission["starter_armor"], "host_pid": admission["pid"], "verified": True,
        })
    if os.environ.get(STOCK_ZONE_TRAVEL_FLAG) == "1" and options.get("stock_level_crossings", True):
        identity = await travel_guest(shared, client, pause_exit, identity, NAME, role_frame)
        if options.get("transport_recovery") is True:
            from ._native_selectable_recovery_fixture import guest as recover_guest

            fixture = StockZoneFixture(client, pause_exit, "guest") if options.get("recover_stock_power") is True else None
            identity = await recover_guest(shared, client, identity, role_frame, power_fixture=fixture)
            wipe = client.gameplay.get("wipe")
            if isinstance(wipe, dict) and wipe.get("id"):
                try:
                    await wait_for(lambda: not client.gameplay.get("wipe"), "the party wipe to clear", timeout=8)
                except AssertionError as error:
                    runtime.write_json(shared / "a-guest-quit-blocked.json", {
                        **identity, "verified": False, "blocked_by": "party-wipe", "wipe_id": wipe["id"],
                    })
                    raise AssertionError("Stock Guest Quit is blocked by the still-active party wipe") from error
    if options.get(SAVED_ARRIVAL) is True:
        fixture = StockZoneFixture(client, pause_exit, "guest")
        inventory = await local_inventory(fixture, NAME)
        launch_state = {**identity, "inventory": inventory}
        previous = quick_slot_proof(shared)
        selection = client.last_game.get("native_guest_equipment_selection", {})
        if previous and previous.get("verified") is True and (
            selection.get("pawn"), selection.get("guid")
        ) == (identity["pawn"], previous["guest"]["guid"]):
            guid = previous["guest"]["guid"]
            quick_slot_row(await fixture.action(17, guid), guid, selected=None)
            launch_state["sidearm_guid"] = guid
        position = pawn_position(client.last_game, "local", identity["pawn"])
        assert position is not None, client.last_game.get("pawns")
        runtime.write_json(shared / "a-saved-guest-before-quit.json", {**launch_state, "position": position})
    if options.get(SPENT_LAUNCHER_GAS) is True:
        await message(shared / "b-spent-launcher-gas-ready.json", lambda row: all(
            row.get(key) == identity[key] for key in ("session", "visit", "character")), timeout=145)
    if options.get(HOST_WORKER_FAILURE) is True:
        await message(shared / "b-host-worker-continued.json", lambda row: row.get("session") == identity["session"])
        snapshot = await client.transport.request({"action": "snapshot"}, timeout=5)
        assert (snapshot.get("ok"), snapshot.get("zone"), snapshot.get("zone_epoch")) == (
            True, client.last_game["map"], identity["visit"]), snapshot
        assert client.last_game["state"] == "connected" and not client.stopping
        runtime.write_json(shared / "a-host-worker-snapshot.json", {**identity, "verified": True})
    current = lambda: fingerprint(engine.profile)
    departure, pause = await stock_pause_exit(client, pause_exit, "quit_to_menu", current(), current, role="guest")
    assert departure["retirement_confirmed"] is True, departure
    runtime.write_json(shared / "a-guest-quit.json", {**identity, "pause": pause, "revision": departure["revision"]})


async def prove_creator_watchdog(title, host, shared, work, saved, port, initial):
    """Run the packaged start/cancel supervisor against the normal native host plan."""
    campaign = work / "campaigns" / NEW_CAMPAIGN
    assert not campaign.exists()
    assert not (shared / CREATOR_WATCHDOG_INPUT).exists() and not (shared / CREATOR_WATCHDOG_PROOF).exists()
    before = stock_files(title)
    supervisor = TitleSession(title.bridge, {"host": host}, resident=True, title_saved_directory=saved,
                              on_title_ready=lambda: None)
    claim = Claim("host", uuid.uuid4().hex, uuid.uuid4().hex, host,
                  host_settings=(NEW_CAMPAIGN, "127.0.0.1", str(port)), stock_creator=True)
    original_title = _isolated_stock_title(title.bridge.snapshot(), saved)
    assert original_title and original_title[0] >= initial
    assert STOCK_HOST_CREATOR_FLAG not in os.environ
    os.environ[STOCK_HOST_CREATOR_FLAG] = "1"
    try:
        assert await supervisor._launch(claim, original_title) is False
    finally:
        os.environ.pop(STOCK_HOST_CREATOR_FLAG)
    status = supervisor._published
    assert status["state"] == "stopped" and status["last_failure"] is None, status
    assert status["attempt"] == {"action": "host", "generation": claim.generation, "request_id": claim.request_id}
    stopped = control_status(campaign / "run")
    inputs = runtime.read_json(shared / CREATOR_WATCHDOG_INPUT)
    assert (stopped["pid"], stopped["generation"], stopped["state"], stopped["stop_reason"], stopped["active"]) == (
        title.pid, inputs["generation"], "stopped", "creator_cancelled", False), stopped
    assert inputs["pid"] == title.pid and inputs["wait_seconds"] > 60
    assert stock_files(title) == before and not await asyncio.to_thread(owns_udp_port, title.pid, port)
    frame = title.bridge.snapshot()
    returned = _isolated_stock_title(frame, saved)
    assert title.poll() is None and returned and returned[0] > inputs["stock_inputs"][-1]["sequence"]
    assert frame.get(NEUTRAL) is True and frame.get("save_scope") is None
    proof = {**inputs, "verified": True, "transport": "Direct IP", "public_steam_verified": False,
             "title_attempt": status["attempt"], "stop_reason": stopped["stop_reason"],
             "returned_sequence": returned[0], "stock_saves_unchanged": True}
    runtime.write_json(shared / CREATOR_WATCHDOG_PROOF, proof)
    return proof


async def open_guest_catalogue(join_settings, port):
    generation = uuid.uuid4().hex
    join_settings.begin_native(generation)
    try:
        catalogue = await join_settings.connect_native(generation, "127.0.0.1", str(port))
    except direct_ip.HostTrustRequired as trust:
        catalogue = await join_settings.connect_native(generation, "127.0.0.1", str(port), fingerprint=trust.fingerprint)
    return generation, catalogue


async def play_guest(join, join_settings, seat, generation, catalogue, character, pid, *, stop_reason="guest_left",
                     loss_proof=None):
    claim = Claim("join", uuid.uuid4().hex, generation, object(),
                  join_settings=(catalogue.import_id, seat.name, character))
    plan = join.resolve_claim(claim)
    join_settings.disarm_native()
    if loss_proof is None:
        await plan.start()
    else:
        command = runtime.Bridge.command
        joins, departures = [], []

        async def lose_lifecycle_reply(bridge, action, *args, **options):
            receipt = await command(bridge, action, *args, **options)
            if action == "native-resident-guest-return":
                scope, = args
                assert receipt["ack"] == {"id": options["command_id"], "result": "accepted", "message": "leaving session"}
                departures.append({"scope": scope, "command": options["command_id"]})
                if len(departures) in (1, 3):
                    raise LocalCommandReplyUnavailable("Private fixture discarded a stock departure reply")
                if len(departures) == 2:
                    raise TimeoutError("Private fixture discarded the return travel departure reply")
                return receipt
            if action != "native-resident-guest-join":
                return receipt
            scope, session, visit, area, *_ = args
            assert receipt["ack"] == {"id": options["command_id"], "result": "accepted",
                                      "message": "client travel requested"}
            joins.append({"scope": scope, "session": session, "visit": visit, "map": area,
                          "command": options["command_id"]})
            if len(joins) == 1:
                raise LocalCommandReplyUnavailable("Private fixture discarded the initial join reply")
            if len(joins) == 2:
                raise TimeoutError("Private fixture discarded the outbound travel reply")
            return receipt

        with patch.object(runtime.Bridge, "command", new=lose_lifecycle_reply):
            await plan.start()
        arrive = [runtime.read_json(loss_proof / f"a-travel-{index}.json") for index in range(3)]
        assert len(joins) == 3 and len({receipt["visit"] for receipt in joins}) == 3
        assert len(departures) == 3 and len({receipt["command"] for receipt in departures}) == 3
        for receipt, departure, arrival in zip(joins, departures, arrive, strict=True):
            assert arrival["pid"] == pid and arrival["character"] == character
            assert all(receipt[key] == arrival[key] for key in ("scope", "session", "visit", "map"))
            assert departure["scope"] == arrival["scope"]
        runtime.write_json(loss_proof / "a-stock-join-receipt-recovery.json", {
            "pid": pid, "character": character, "verified": True,
            "joins": joins, "departures": departures, "discarded_replies": 5,
        })
    stopped = plan.read_status()
    assert (stopped["state"], stopped["stop_reason"], stopped["pid"], stopped["character_id"]) == (
        "stopped", stop_reason, pid, character), stopped


async def prove_unlisted_host_resume(shared, title, mailbox, saved_directory, seat):
    witness = runtime.read_json(shared / "b-unlisted-host-generation.json")
    record = witness["record"]
    assert record["map"] == UNLISTED_MAP
    scope = native_host_save.SaveScope(title.profile, uuid.uuid4().hex)
    copied = native_host_save.slot_path(scope, record["slot"])
    copied.parent.mkdir(parents=True)
    copyfile(shared / "b-unlisted-host-generation.sav", copied)
    port = runtime.spare_udp_port()
    engine = EmbeddedEngine(title.pid, mailbox, saved_directory, port, session_directory=seat,
                            resident_role=ResidentRole.HOST)
    await engine.observe_title()
    engine.attach_local_bridge()
    await engine.select_save_scope(scope)
    command = engine.bridge.command
    lookup, mutations = [], []

    async def delay_once(action, *args, **options):
        if action == "native-map-package":
            assert args == (UNLISTED_MAP, "register") and options["skip_if_busy"]
            assert not owns_udp_port(title.pid, port) and not mutations
            if not lookup:
                lookup.append("map-package:unavailable")
                return {"ack": {"message": lookup[-1]}}
            receipt = await command(action, *args, **options)
            lookup.append(receipt["ack"]["message"])
            return receipt
        if action == "native-resident-host-resume":
            assert lookup[-1] == "map-package:world"
            mutations.append(args)
        return await command(action, *args, **options)

    try:
        with patch.object(engine.bridge, "command", side_effect=delay_once):
            world = await engine.resume_stock_host(scope, record)
        assert len(mutations) == 1 and world["native_host_save"]["slot"] == record["slot"]
        assert world["map"] == UNLISTED_MAP and role_frame(world, "host", engine.bridge, area=UNLISTED_MAP)
        await asyncio.to_thread(verify_loopback_socket, title.pid, port)
    finally:
        neutral = await engine.release()
    assert not await asyncio.to_thread(owns_udp_port, title.pid, port)
    native_host_save.verify_record(scope, record)
    runtime.write_json(shared / "b-unlisted-host-resume.json", {
        **witness, "pid": title.pid, "scope": scope.id, "lookup": lookup, "resume_commands": len(mutations),
        "host_sequence": world["sequence"], "title_sequence": neutral["sequence"], "verified": True,
    })


@contextmanager
def locked_generation(path):
    """Hold a real sharing lock on an isolated generation while the title tries to read it."""
    assert path.is_file()
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    create = kernel.CreateFileW
    create.argtypes = (wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, ctypes.c_void_p, wintypes.DWORD,
                       wintypes.DWORD, wintypes.HANDLE)
    create.restype = wintypes.HANDLE
    close = kernel.CloseHandle
    close.argtypes, close.restype = (wintypes.HANDLE,), wintypes.BOOL
    handle = create(str(path), 0x80000000, 0, None, 3, 0x80, None)  # Read, exclusive share, existing file.
    if handle == ctypes.c_void_p(-1).value:
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        yield
    finally:
        assert close(handle)


async def resume_after_unsafe_checkpoint(title, host, selection, saved, campaign, shared, neutral):
    from tools.silverfish.embedded_engine import _current_startup
    from tools.silverfish.native_title_forms import NativeTitleForms, NativeTitleFormWire

    from ._native_title_live_pair_actor_fixture import Actor

    boot = _current_startup(())
    wire = NativeTitleFormWire.connect(boot.image)
    assert wire is not None
    forms = NativeTitleForms(wire, title.read_native_title, saved)
    supervisor = TitleSession(title.bridge, {"host": host}, resident=True, native_forms=forms, selectable_roles=True,
                              title_saved_directory=saved, on_title_ready=lambda: None)
    original = await wait_for(lambda: _isolated_stock_title(forms.snapshot(), saved), "the native title forms")
    plan = host.resolve_claim(selection)
    claim = Claim("host", uuid.uuid4().hex, uuid.uuid4().hex, plan)
    assert not await supervisor._launch(claim, original)
    stopped = plan.read_status()
    assert (stopped["state"], stopped["stop_reason"], stopped["cleanup_failed"]) == (
        "stopped", native_session_exit.HOST_CHECKPOINT_UNSAFE, False), stopped
    fault = await message(shared / "a-host-unsafe-checkpoint.json", lambda row: row.get("pid") == title.pid)
    revision = fault["revision_before"]
    assert stopped["campaign"]["revision"] == revision
    assert {path: list(value) for path, value in fingerprint(title.profile, campaign).items()} == fault["fingerprint"]
    assert not await asyncio.to_thread(owns_udp_port, title.pid, fault["port"])
    returned = await neutral(fault["sequence"])
    evidence = {"pages": [], "title_inputs": []}
    controls = Actor(title, forms, supervisor, None, boot, evidence)
    task = asyncio.create_task(supervisor.run())
    try:
        page_revision, _, page = await controls.page("multiplayer-recovery", keys=("resume-host",))
        assert page["focus"] == "resume-host", page
        scope = native_host_save.SaveScope(title.profile, fault["scope"])
        saved_generation = native_host_save.slot_path(scope, fault["restored"]["slot"])
        with locked_generation(saved_generation):
            await controls.input("click", "resume-host")
            await wait_for(lambda: (supervisor._last_failure or {}).get("code") == "checkpoint_read_busy",
                           "the blocked checkpoint read")
            assert plan.read_status() == stopped and not await asyncio.to_thread(owns_udp_port, title.pid, fault["port"])
            page_revision, _, retry = await controls.page(
                "multiplayer-recovery", keys=("resume-host",), after=page_revision)
            assert retry["focus"] == "resume-host", retry
        assert {path: list(value) for path, value in fingerprint(title.profile, campaign).items()} == fault["fingerprint"]
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as unavailable:
            if hasattr(socket, "SO_EXCLUSIVEADDRUSE"):
                unavailable.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
            unavailable.bind(("127.0.0.1", fault["port"]))
            busy_read = supervisor._last_failure["request_id"]
            await controls.input("click", "resume-host")
            await wait_for(lambda: supervisor._notice == "retry-recover-host" and supervisor._last_failure
                           and supervisor._last_failure["request_id"] != busy_read,
                           "the refused recovery launch", timeout=30)
            failed = plan.read_status()
            assert (failed["state"], failed["stop_reason"], failed["cleanup_failed"]) == (
                "failed", native_session_exit.HOST_SESSION_FAILED, False), failed
            assert failed["campaign"]["revision"] == revision
            assert {path: list(value) for path, value in fingerprint(title.profile, campaign).items()} == fault["fingerprint"]
            _, _, retry = await controls.page("multiplayer-recovery", keys=("resume-host",), after=page_revision)
            assert retry["focus"] == "resume-host", retry
        await controls.input("click", "resume-host")
        resumed = await message(shared / "a-host-second.json", lambda row: row.get("pid") == title.pid, timeout=45)
        assert (resumed["scope"], resumed["port"], resumed["revision_before"], resumed["restored"]) == (
            fault["scope"], fault["port"], revision, fault["restored"]), resumed
        assert resumed["session"] != fault["session"] and resumed["sequence"] > returned
        after = await neutral(resumed["sequence"])
    finally:
        task.cancel()
        await asyncio.gather(task, return_exceptions=True)
    runtime.write_json(shared / "a-host-unsafe-recovery-proof.json", {
        **evidence, "verified": True, "pid": title.pid, "scope": fault["scope"], "revision": revision,
        "port": fault["port"], "interrupted": fault["session"], "resumed": resumed["session"], "title_sequence": returned,
        "failed_resume_retried": True, "locked_generation_retry": True,
    })
    return resumed, after


async def run_roles(work, mailbox, saved, seat, host, join, join_settings):
    """Take real resident plans while the observer never acquires the command lane."""
    shared, replica = context(work)
    pid = os.getpid()
    title = EmbeddedEngine(pid, mailbox, saved, None, session_directory=seat)
    assert_private_saved_tree(title.profile)
    original = stock_files(title)
    assert original
    stage = "initial_title"

    async def neutral(after=0):
        last = None
        missing = 0

        def observed():
            nonlocal last, missing
            frame = title.bridge.snapshot()
            if not frame:
                missing += 1
                return None
            last = frame
            if (_isolated_stock_title(frame, saved) and frame.get(NEUTRAL) is True
                    and frame.get("save_scope") is None and frame["sequence"] > after
                    and all(not frame.get(key) for key in ROLE.values())):
                assert title.bridge.status_source == "memory" and title.bridge.local_bridge is None
                return frame["sequence"]
            return None

        try:
            return await wait_for(observed, f"{replica} neutral native stock title", timeout=18)
        except AssertionError:
            runtime.write_json(shared / f"{replica}-stock-title-timeout.json", {
                "pid": pid, "stage": stage, "after_sequence": after, "missing_observations": missing,
                "source": title.bridge.status_source, "local_bridge": title.bridge.local_bridge is not None,
                "resident_status": title.bridge.resident_status is not None,
                "last": {key: last.get(key) for key in ("state", "map", "sequence", NEUTRAL, *ROLE.values())}
                if last else None,
                "last_stock_title": bool(last and _isolated_stock_title(last, saved)),
                "last_scoped": bool(last and last.get("save_scope")),
            })
            raise

    try:
        initial = await neutral()
        options = await message(shared / SETTINGS)
        if options.get(SPENT_LAUNCHER_GAS) is True:
            assert options.get(SAVED_ARRIVAL) is True, "The spent gas check needs an ordinary saved character rejoin"
        if options.get("unlisted_host_resume") is True:
            assert all(os.environ.get(flag) == "1" for flag in (STOCK_ZONE_TRAVEL_FLAG, STOCK_MAP_PACKAGE_FLAG)), (
                "Unlisted host resume needs the stock travel route that creates its checkpoint")
        ports = options["ports"]
        assert set(ports) == {"a", "b"} and ports["a"] != ports["b"] and all(type(p) is int and 0 < p <= 65535
                                                                          for p in ports.values())
        watchdog = None
        if options.get(CREATOR_WATCHDOG) is True:
            stage = "creator_watchdog"
            if replica == "a":
                watchdog = await prove_creator_watchdog(title, host, shared, work, saved, ports["a"], initial)
                initial = await neutral(watchdog["returned_sequence"])
            else:
                await message(shared / CREATOR_WATCHDOG_PROOF,
                              lambda row: row.get("verified") is True and row["pid"] != pid, timeout=125)
        selection = Selection("host", host_settings=(CAMPAIGN, "127.0.0.1", str(ports[replica])), stock_resume=True)

        async def start_host(label, prior):
            plan = host.resolve_claim(selection)
            await plan.start()
            stopped = plan.read_status()
            assert (stopped["state"], stopped["stop_reason"], stopped["pid"]) == ("stopped", "host_session_ended", pid)
            proof = await message(shared / label, lambda row: row.get("pid") == pid)
            assert proof["sequence"] > prior
            return proof, await neutral(proof["sequence"])

        if replica == "b":
            stage = "persistent_host"
            pair, returned = await start_host("b-host-ready.json", initial)
            if options.get("unlisted_host_resume") is True:
                stage = "resume_unlisted_host"
                await prove_unlisted_host_resume(shared, title, mailbox, saved, seat)
                returned = await neutral(returned)
            assert stock_files(title) == original and not await asyncio.to_thread(owns_udp_port, pid, ports["b"])
            runtime.write_json(shared / "b-result.json", {
                "pid": pid, "initial": initial, "returned": returned, "host": pair, "solo_save_unchanged": True,
            })
            return

        if options.get(COLD_RESTART) is True:
            stage = "cold_guest_session"
            b = await message(shared / "b-host-ready.json")
            before = None
            if (shared / "b-cold-armed.json").is_file():
                before = await message(shared / "b-cold-armed.json")
                assert pid != before["guest_pid"]
            generation, catalogue = await open_guest_catalogue(join_settings, ports["b"])
            if before is not None:
                assert tuple(catalogue.characters) == ((before["character"], NAME),), catalogue.characters
                character = before["character"]
                runtime.write_json(shared / "a-cold-catalogue.json", {
                    "character": character, "pid": pid, "opened_at": time.time(),
                })
            else:
                assert not catalogue.characters
                catalogue = await join_settings.create_native(
                    generation, catalogue.import_id, uuid.uuid4().hex,
                    GuestCharacter(NAME, CREATOR_APPEARANCE, CREATOR_PROFILE),
                )
                ((character, name),) = catalogue.characters
                assert name == NAME
            assert b["pid"] != pid and b["port"] == ports["b"]
            await play_guest(join, join_settings, seat, generation, catalogue, character, pid)
            proof = await message(shared / "a-cold-returned.json", lambda row: row.get("pid") == pid)
            returned = await neutral(proof["sequence"])
            assert stock_files(title) == original
            runtime.write_json(shared / "a-result.json", {
                "pid": pid, "initial": initial, "returned": returned, "solo_save_unchanged": True,
            })
            return

        stage = "first_host"
        first, after_host = await start_host("a-host-first.json", initial)
        assert not await asyncio.to_thread(owns_udp_port, pid, ports["a"])
        assert stock_files(title) == original
        before_join = fingerprint(title.profile, work / "campaigns" / CAMPAIGN)

        stage = "authenticated_guest_catalogue"
        b = await message(shared / "b-host-ready.json")
        assert b["pid"] != pid and b["port"] == ports["b"] and b["scope"] != first["scope"], b
        generation, catalogue = await open_guest_catalogue(join_settings, ports["b"])
        assert not catalogue.characters
        profile = CREATOR_PROFILE
        if options.get("armored_guest") is True:
            # Keep the standard starter bag used by subsequent stock inventory proofs.
            profile = ARMORED_CREATOR_PROFILE.replace("kit3|", "kit2|", 1)
        catalogue = await join_settings.create_native(
            generation, catalogue.import_id, uuid.uuid4().hex,
            GuestCharacter(NAME, CREATOR_APPEARANCE, profile),
        )
        assert len(catalogue.characters) == 1
        character, name = catalogue.characters[0]
        assert name == NAME
        stage = "guest_session"
        await play_guest(join, join_settings, seat, generation, catalogue, character, pid,
                         loss_proof=shared if options.get(LOST_JOIN_REPLIES) is True else None)
        guest = await message(shared / "a-guest-quit.json", lambda row: row.get("pid") == pid)
        saved_guest = await message(shared / "b-guest-checkpoint.json", lambda row: row.get("pid") == b["pid"])
        assert (guest["character"], guest["revision"], guest["session"]) == (
            character, saved_guest["revision"], b["session"])
        assert guest["scope"] not in (first["scope"], b["scope"]) and guest["sequence"] > after_host
        after_guest = await neutral(guest["sequence"])
        assert fingerprint(title.profile, work / "campaigns" / CAMPAIGN) == before_join
        if options.get(SAVED_ARRIVAL) is True:
            stage = "saved_guest_session"
            timeout = 135 if options.get(SPENT_LAUNCHER_GAS) is True else 30
            await message(shared / "b-saved-guest-ready.json", lambda row: row.get("session") == b["session"], timeout=timeout)
            generation, catalogue = await open_guest_catalogue(join_settings, ports["b"])
            assert tuple(catalogue.characters) == ((character, NAME),), catalogue.characters
            await play_guest(join, join_settings, seat, generation, catalogue, character, pid)
            returned = await message(shared / "a-saved-guest-quit.json", lambda row: row.get("pid") == pid)
            assert returned["sequence"] > after_guest and returned["scope"] == guest["scope"], returned
            assert returned["session"] == guest["session"] and returned["revision"] > guest["revision"], returned
            after_guest = await neutral(returned["sequence"])
            assert fingerprint(title.profile, work / "campaigns" / CAMPAIGN) == before_join

        if options.get(UNREACHABLE_HOST) is True:
            stage = "unreachable_host"
            await message(shared / "b-host-link-timeout-ready.json", lambda row: row.get("session") == b["session"])
            generation, catalogue = await open_guest_catalogue(join_settings, ports["b"])
            assert tuple(catalogue.characters) == ((character, NAME),), catalogue.characters
            stop_reason = (native_session_exit.GUEST_LEFT_OFFLINE if options.get("offline_pause_exit") is True
                           else native_session_exit.HOST_UNREACHABLE)
            await play_guest(join, join_settings, seat, generation, catalogue, character, pid, stop_reason=stop_reason)
            observed = await message(shared / "a-host-link-timeout-observed.json", lambda row: row.get("pid") == pid)
            assert (observed["session"], observed["character"]) == (b["session"], character)
            after_guest = await neutral(max(after_guest, observed["sequence"]))
            assert fingerprint(title.profile, work / "campaigns" / CAMPAIGN) == before_join
            runtime.write_json(shared / "a-host-link-timeout-returned.json", {
                **observed, "neutral_title_sequence": after_guest,
            })

        stage = "resumed_host"
        if options.get(HOST_CHECKPOINT_RECOVERY) is True:
            second, after_resume = await resume_after_unsafe_checkpoint(
                title, host, selection, saved, work / "campaigns" / CAMPAIGN, shared, neutral,
            )
        else:
            second, after_resume = await start_host("a-host-second.json", after_guest)
        assert second["scope"] == first["scope"] and second["session"] != first["session"]
        assert second["restored"] == first["checkpoint"] and second["revision_before"] == first["revision"]
        assert stock_files(title) == original and not await asyncio.to_thread(owns_udp_port, pid, ports["a"])
        runtime.write_json(shared / "a-result.json", {
            "pid": pid, "first_host": first, "guest": guest, "second_host": second,
            "neutral_sequences": [initial, after_host, after_guest, after_resume],
            "guest_did_not_change_host_or_stock_saves": True, "solo_save_unchanged": True,
            **({CREATOR_WATCHDOG: watchdog} if watchdog else {}),
        })
    except Exception as error:
        runtime.write_json(shared / f"{replica}-role-error.json", {
            "pid": pid, "stage": stage, "error": repr(error)[:1024],
            "traceback": traceback.format_exc(limit=8)[-6144:],
        })
        raise

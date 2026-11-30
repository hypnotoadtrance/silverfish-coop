"""Verify a resident guest's stock first-open and the shared typed loot outcome."""

import asyncio
from contextlib import asynccontextmanager
from hashlib import sha256
import json
import math
import os
import re
import time
from unittest.mock import patch

from tools.silverfish import native_crate_outcome, native_loot, native_world_loot, party, runtime
from tools.silverfish.travel import CROSSROADS, OBSERVATORY

from ._native_resident_host_detached_save_fixture import fingerprint, message, wait_for, worker_events
from ._native_stock_door_live_fixture import PRESSED, RETRY, run_optional as run_stock_optional
from ._native_stock_guest_prop_proof_fixture import await_stock_guest_prop_approach
from ._native_stock_zone_travel_fixture import assert_checkpoint_unchanged


FLAG = "SILVERFISH_COOP_NATIVE_STOCK_CRATE_PROOF"
CLAIM_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_CRATE_CLAIM_PROOF"
RUNTIME_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_RUNTIME_CRATE_PROOF"
RUNTIME_TOOLBOX = "Loot_ToolBox_BP_C /Game/Classes/Actors/Lootables/Loot_ToolBox_BP.Loot_ToolBox_BP_C runtime:"
CRATE = f"LootCrate_Small_BP_C {OBSERVATORY}.Observitory_P:PersistentLevel.LootCrate_Small_BP_C_1"
CROSSROADS_CRATE = f"LootCrate_Small_BP_C {CROSSROADS}.CrossRoads_P:PersistentLevel.LootCrate_Small_BP_C_3"
COMPLETE = "b-stock-crate-proof.json"
CLAIM_COMPLETE = "b-stock-crate-claim-proof.json"
FRAME_SAMPLE_FLAG = "SILVERFISH_COOP_NATIVE_CROSSROADS_TRANSPORT_PROOF"
BREAKDOWN_PHASES = (
    "open_graph", "resolve_respawn", "affect_karma", "signal_opened", "temp_activation", "save_flag",
    "placement_id", "open_sound", "destroy_box", "lid_movement",
)
DISPATCH_INTERVALS = ("observed_pre_callbacks_us", "observed_original_us", "observed_post_callbacks_us")
DISPATCH_GRAPH_INTERVALS = ("original_before_graph_us", "observed_graph_us", "original_after_graph_us")
SCRIPT_PRE_SPANS = ("wrapper_local", "wrapper_internal", "graph_local", "graph_internal")
UNOBSERVED_SPAN = {"unavailable", "unpaired", "unobserved", "prevented"}


async def wait_message(shared, name, identity, *, timeout=12):
    return await message(shared / name, lambda row: (row.get("session"), row.get("visit"), row.get("map")) == (
        identity["session"], identity["visit"], identity["map"]), timeout=timeout)


async def run_optional(shared, identity, side, run, *, name="crate", area=OBSERVATORY):
    if name == "crate-claim":
        try:
            blocked = [seat for seat in ("a", "b") if not (
                await wait_message(shared, f"{seat}-stock-crate-outcome.json", identity))["verified"]]
        except BaseException:
            run.close()
            raise
        if blocked:
            run.close()
            runtime.write_json(shared / f"{side}-stock-crate-claim-outcome.json", {
                **identity, "verified": False, "blocked_by": "stock-crate-first-open", "failed_seats": blocked,
            })
            peer = {"a": "b", "b": "a"}[side]
            await wait_message(shared, f"{peer}-stock-crate-claim-outcome.json", identity)
            return
    await run_stock_optional(shared, identity, side, run, name=name, area=area)


@asynccontextmanager
async def sample_guest_ticks(fixture):
    sample = {}
    if os.environ.get(FRAME_SAMPLE_FLAG) != "1":
        yield sample
        return

    start = await fixture.action(178)
    assert start == b"stock-crate-frame-sample-started", start
    try:
        yield sample
    finally:
        # Include the next frame after the result was applied.
        try:
            await asyncio.sleep(.14)
            result = (await fixture.action(179)).decode("ascii").split("\t")
            assert result[0] == "stock-crate-frame-sample" and len(result) == 24, result
            (intervals, p50, p99, longest, max_pre, max_engine, viewport_frames, engine, between, resident, dispatch,
             crate_roll, crate_receipt) = map(int, result[1:14])
            sequence, admission, trait, qualify, bind, stock, spawn, spawn_calls, verify, early = map(int, result[14:])
            assert intervals > 0 and 0 < p50 <= p99 <= longest, result
            assert min(max_pre, max_engine, viewport_frames, engine, between, resident, dispatch,
                       crate_roll, crate_receipt) >= 0, result
            assert engine <= max_engine and engine + between <= longest, result
            assert min(sequence, admission, trait, qualify, bind, stock, spawn, spawn_calls, verify) >= 0, result
            assert spawn <= stock and early in (0, 1), result
            if sequence:
                sample["crate_open"] = {
                    "sequence": sequence, "admission_us": admission, "trait_us": trait, "qualify_us": qualify,
                    "bind_us": bind, "stock_us": stock, "spawn_us": spawn, "spawn_calls": spawn_calls,
                    "verify_us": verify, "dispatched_early": bool(early),
                }
            sample["engine_tick"] = {"intervals": intervals, "p50_us": p50, "p99_us": p99, "max_us": longest,
                "max_pre_us": max_pre, "max_engine_us": max_engine, "viewport_frames": viewport_frames,
                "longest_frame_engine_us": engine, "longest_frame_between_us": between,
                "max_resident_us": resident, "max_dispatch_us": dispatch,
                "max_crate_roll_us": crate_roll, "max_crate_receipt_us": crate_receipt}
        except (AssertionError, RuntimeError, TimeoutError, ValueError) as error:
            sample["engine_tick_error"] = repr(error)


def elapsed_ms(request_unix, result_unix):
    # Both timestamps come from the same guest process and include its fixture dispatch.
    assert result_unix >= request_unix, (request_unix, result_unix)
    return round((result_unix - request_unix) * 1000, 3)


def crate_open_breakdown(raw):
    fields = raw.decode("ascii").split("\t")
    phase_end = 2 + len(BREAKDOWN_PHASES) * 3
    if (len(fields) < phase_end or fields[0] != "stock-crate-open-breakdown"
            or fields[1] not in {"0", "1"}):
        raise ValueError(f"Invalid stock crate breakdown: {raw!r}")
    phases = {}
    for offset, name in enumerate(BREAKDOWN_PHASES):
        first = 2 + offset * 3
        calls, skipped, elapsed_ns = map(int, fields[first:first + 3])
        if min(calls, skipped, elapsed_ns) < 0 or (not calls and elapsed_ns):
            raise ValueError(f"Invalid stock crate phase {name}: {raw!r}")
        phases[name] = {"calls": calls, "skipped": skipped, "inclusive_us": round(elapsed_ns / 1000, 2)}
    result = {"open_graph_finished": fields[1] == "1", "phases": phases}
    if len(fields) == phase_end:
        return result

    extra = fields[phase_end:]
    if len(extra) < 2 or extra[0] != "process-event-v1":
        raise ValueError(f"Invalid stock crate dispatch breakdown: {raw!r}")
    status = extra[1]
    if status in UNOBSERVED_SPAN and len(extra) == 2:
        result["process_event"] = {"status": status}
        return result
    names = DISPATCH_INTERVALS
    if status == "split":
        names += DISPATCH_GRAPH_INTERVALS
    dispatch_end = 2 + len(names)
    if status not in {"split", "outer"} or len(extra) < dispatch_end:
        raise ValueError(f"Invalid stock crate dispatch status: {raw!r}")
    times = list(map(int, extra[2:dispatch_end]))
    if min(times) < 0 or (status == "split" and (fields[1] != "1" or sum(times[3:]) != times[1])):
        raise ValueError(f"Invalid stock crate dispatch intervals: {raw!r}")
    result["process_event"] = {"status": status, **{
        name: round(elapsed_ns / 1000, 2) for name, elapsed_ns in zip(names, times, strict=True)
    }}
    vm = extra[dispatch_end:]
    if vm:
        if len(vm) != 1 + 3 * len(SCRIPT_PRE_SPANS) or vm[0] != "vm-pre-v1":
            raise ValueError(f"Invalid stock crate VM timing: {raw!r}")
        sections = {}
        for offset, section in enumerate(SCRIPT_PRE_SPANS):
            state, first, last = vm[1 + offset * 3:4 + offset * 3]
            start, stop = int(first), int(last)
            sections[section] = {"status": state}
            if state == "observed" and 0 <= start <= stop <= times[1]:
                sections[section].update(start_from_pre_tail_us=round(start / 1000, 2),
                                         end_from_pre_tail_us=round(stop / 1000, 2),
                                         pre_callbacks_us=round((stop - start) / 1000, 2))
            elif state not in UNOBSERVED_SPAN or start or stop:
                raise ValueError(f"Invalid stock crate VM timing span {section}: {raw!r}")
        result["process_event"]["vm_pre"] = sections
    return result


def local_roll(control, crate, operation=None):
    rows = [row for row in worker_events(control) if row.get("event") == "native_loot_locally_rolled"
            and row.get("crate") == crate and (operation is None or operation == row.get("operation_id"))]
    assert len(rows) <= 1, rows
    return rows[0] if rows else None


def check_roll(roll, character, area, crate):
    assert (roll["map"], roll["crate"], roll["opener"]) == (area, crate, character), roll
    assert party.REQUEST_ID.fullmatch(roll["id"]) and isinstance(roll["lucky_looter"], bool)
    assert native_loot.valid_loot_trait_calls(crate, roll["trait_calls"]), roll
    minimum = 0 if (area, crate) == (CROSSROADS, CROSSROADS_CRATE) else 1
    assert minimum <= len(roll["items"]) <= native_loot.loot_capacity(crate), roll
    ids = {row["guid"] for row in roll["items"]}
    assert len(ids) == len(roll["items"]) and all(native_loot.valid_guid(key) for key in ids), roll


async def crate_lid_pose(fixture):
    tag, *angles = (await fixture.action(9, "lid-pose")).decode("ascii").split("\t")
    assert tag == "crate-lid-pose" and len(angles) == 3, (tag, angles)
    pose = tuple(map(float, angles))
    assert all(map(math.isfinite, pose)), pose
    return pose


async def wait_for_crate_lid_motion(fixture, before):
    async with asyncio.timeout(3):
        while True:
            pose = await crate_lid_pose(fixture)
            if any(abs(math.remainder(after - start, 360)) > 1 for start, after in zip(before, pose, strict=True)):
                return pose
            await asyncio.sleep(.025)


async def guest(shared, fixture, client, identity, *, crate=CRATE, name="crate"):
    area = identity["map"]
    stem = f"stock-{name}"
    initial = fingerprint(client.bridge.process.profile)
    assert await fixture.action(9) == b"crate\t0\t0"
    lid_before = await crate_lid_pose(fixture) if (area, crate) == (CROSSROADS, CROSSROADS_CRATE) else None
    assert local_roll(client.control, crate) is None
    runtime.write_json(shared / f"a-{stem}-ready.json", identity)
    expected_scope = (identity["session"], identity["visit"], area, identity["pawn"])
    release_report = asyncio.Event()
    gameplay_action = client.gameplay_action

    async def hold_report(action, operation, target, *args, **kwargs):
        if action == native_crate_outcome.REPORT:
            await release_report.wait()
        return await gameplay_action(action, operation, target, *args, **kwargs)

    def pending_preview(operation):
        pending = client.provisional_crate_rolls.get(crate)
        if pending is None:
            return None
        scope, preview, settlement = pending
        assert scope == expected_scope and preview["id"] == operation and not settlement.done()
        assert crate not in client.gameplay.get(native_loot.STATE_KEY, {})
        return preview

    def visible_preview(operation):
        preview = pending_preview(operation)
        if preview is None:
            return None
        replicas = client.last_game.get(native_world_loot.KEY, {})
        for row in preview["items"]:
            projected = native_world_loot.crate_identity(operation, row["guid"])
            if replica := replicas.get(projected):
                assert (replica["id"], replica["pawn"], replica["map"], replica["class_path"]) == (
                    projected, identity["pawn"], area, row["class_path"]
                ), replica
                return replica["actor"]
        return None

    try:
        with patch.object(client, "gameplay_action", hold_report):
            for side in (1, 2):
                staged = await wait_message(shared, f"b-{stem}-stage-{side}.json", identity)
                if area == CROSSROADS:
                    await await_stock_guest_prop_approach(client, staged["position"], identity=identity, tolerance=35,
                                                          label="the guest's exact Crossroads crate approach")
                async with sample_guest_ticks(fixture) as sample:
                    for _ in range(15):
                        requested = time.time()
                        pressed = await fixture.action(12)
                        if pressed not in RETRY:
                            break
                        await asyncio.sleep(.1)
                    assert pressed == PRESSED or pressed in RETRY, pressed
                    if pressed == PRESSED:
                        rolled = await wait_for(lambda: local_roll(client.control, crate), "the exact stock local crate roll")
                        sample["input_to_local_roll_ms"] = elapsed_ms(requested, rolled["time_unix"])
                        if rolled["item_count"] == 0:
                            assert lid_before is not None, rolled
                            lid_open = await wait_for_crate_lid_motion(fixture, lid_before)
                            preview = pending_preview(rolled["operation_id"])
                            assert preview is not None and preview["items"] == [], preview
                            assert not any(item.claim_action == native_world_loot.CRATE_CLAIM
                                           and (item.claim_target or "").endswith(f"@{crate}")
                                           for item in client.world_loot.items.values())
                            assert (await fixture.action(9)).startswith(b"crate\t1\t")
                            sample["empty_stock_roll"] = {"lid_before": lid_before, "lid_open": lid_open,
                                "input_to_lid_feedback_ms": elapsed_ms(requested, time.time())}
                        else:
                            actor = await wait_for(lambda: visible_preview(rolled["operation_id"]),
                                                   "the guest's stock loot before sending its report", timeout=5)
                            sample["input_to_visible_loot_ms"] = elapsed_ms(requested, time.time())
                            sample["actor_before_report"] = actor
                        release_report.set()
                runtime.write_json(shared / f"a-{stem}-press-{side}.json",
                                   {**identity, "result": pressed.decode("ascii")})
                if pressed == PRESSED:
                    break
    finally:
        release_report.set()
    assert pressed == PRESSED, pressed
    host = await wait_message(shared, f"b-{stem}-adopted.json", identity, timeout=14)
    roll = await wait_for(lambda: client.gameplay.get(native_loot.STATE_KEY, {}).get(crate),
                          "the authenticated local crate outcome")
    check_roll(roll, identity["character"], area, crate)
    assert roll == host["roll"]
    assert (rolled["operation_id"], rolled["item_count"]) == (roll["id"], len(roll["items"])), rolled
    assert rolled["outcome_source"] == "memory_input", rolled

    def operation_complete():
        return next((row for row in worker_events(client.control)
                     if row.get("event") == "native_stock_crate_interaction" and row.get("crate") == crate
                     and row.get("operation_id") == roll["id"]), None)

    interaction = await wait_for(operation_complete, "the same stock crate operation on the guest worker")
    assert interaction["native_loot_roll"] == roll
    if os.environ.get(FRAME_SAMPLE_FLAG) == "1":
        timing = sample.get("engine_tick")
        assert timing and timing["max_crate_roll_us"] > 0 and timing["max_crate_receipt_us"] > 0, sample
        phase = sample.get("crate_open")
        assert phase and phase["sequence"] == interaction["sequence"] and phase["stock_us"] > 0, sample
        try:
            sample["stock_breakdown"] = crate_open_breakdown(await fixture.action(9, "open-breakdown"))
        except (AssertionError, RuntimeError, TimeoutError, ValueError) as error:
            sample["stock_breakdown_error"] = repr(error)
    assert (await fixture.action(9)).startswith(b"crate\t1\t")
    assert fingerprint(client.bridge.process.profile) == initial
    runtime.write_json(shared / f"a-{stem}-adopted.json", {**identity, "roll": roll,
                       "local_event": rolled, "interaction": interaction, "timing": sample})
    if area == CROSSROADS:
        restored = await wait_message(shared, f"b-{stem}-restored.json", identity)
        await await_stock_guest_prop_approach(client, restored["position"], identity=identity, tolerance=35,
                                              label="the guest's restored Crossroads crate approach")


async def host_open(shared, fixture, engine, host, identity, character, pawn, checkpoint, crate, stem):
    area = identity["map"]
    initial = fingerprint(engine.profile, engine.session_directory)
    revision = checkpoint(engine)["revision"]
    assert await fixture.action(9) == b"crate\t0\t0"
    assert crate not in host.party.get(native_loot.STATE_KEY, {})
    await wait_message(shared, f"a-{stem}-ready.json", identity)
    for side, action in ((1, 10), (2, 11)):
        result = await fixture.action(action, pawn)
        stage = result.decode("ascii").split("\t")
        assert stage[0] == "stock_crate_approach_positioned", (action, result, pawn)
        details = {"action": action, "result": result.decode("ascii")}
        if area == CROSSROADS:
            assert len(stage) == 4, stage
            details["position"] = list(map(float, stage[1:]))
            assert all(map(math.isfinite, details["position"])), details
        else:
            assert len(stage) == 1, stage
        runtime.write_json(shared / f"b-{stem}-stage-{side}.json", {**identity, **details})
        pressed = await wait_message(shared, f"a-{stem}-press-{side}.json", identity)
        if pressed["result"] == PRESSED.decode():
            break
    assert pressed["result"] == PRESSED.decode(), pressed
    retained = await wait_for(lambda: host.party.get(native_loot.STATE_KEY, {}).get(crate),
                              "the authenticated guest crate report")
    roll = native_loot.public_roll(retained)
    check_roll(roll, character, area, crate)
    receipt, = [row for row in host.party["receipts"][character] if row["id"] == roll["id"]]
    assert receipt["request"][:2] == [native_crate_outcome.REPORT, crate], receipt
    request_hash, = receipt["request"][2:]
    assert re.fullmatch("[0-9a-f]{64}", request_hash)
    assert receipt["result"]["native_loot_roll"] == roll
    assert retained["escrow"]["pending"] and retained["escrow"]["map"] == area
    adopted, = [row for row in worker_events(host.control)
                if row.get("event") == "native_loot_roll_accepted" and row.get("id") == roll["id"]]
    assert adopted["origin"] == "player" and adopted["opener"] == character, adopted
    assert (await fixture.action(9)).startswith(b"crate\t1\t")
    runtime.write_json(shared / f"b-{stem}-adopted.json", {**identity, "roll": roll})
    peer = await wait_message(shared, f"a-{stem}-adopted.json", identity)
    assert peer["roll"] == roll
    if area == CROSSROADS:
        mirror = assert_checkpoint_unchanged(engine, checkpoint, revision, initial)
    else:
        assert checkpoint(engine)["revision"] == revision
        assert fingerprint(engine.profile, engine.session_directory) == initial
        mirror = None
    return {**identity, "pid": engine.pid, "verified": True, "roll": roll, "accepted": adopted,
            "local_event": peer["local_event"], "interaction": peer["interaction"], "timing": peer["timing"],
            "request_hash": request_hash, "checkpoint_unchanged": True, "prior_checkpoint_mirror": mirror}


async def host(shared, fixture, engine, host, identity, character, pawn, checkpoint, *, crate=CRATE, name="crate"):
    stem = f"stock-{name}"
    failure = None
    try:
        proof = await host_open(shared, fixture, engine, host, identity, character, pawn, checkpoint, crate, stem)
    except BaseException as error:
        failure = error
        raise
    finally:
        if identity["map"] == CROSSROADS:
            try:
                restored = (await fixture.action(187, pawn)).decode("ascii").split("\t")
                if failure is None or restored != ["stock-crate-stage-restored", "no-stage"]:
                    assert len(restored) == 4 and restored[0] == "stock-crate-stage-restored", restored
                    position = list(map(float, restored[1:]))
                    assert all(map(math.isfinite, position)), restored
                    runtime.write_json(shared / f"b-{stem}-restored.json", {**identity, "position": position})
            except (AssertionError, RuntimeError, TimeoutError, ValueError) as error:
                if failure is None:
                    raise
                failure.add_note(f"Crossroads crate approach restoration failed: {error!r}")
    runtime.write_json(shared / f"b-{stem}-proof.json", proof)


def select_claim(roll):
    item = min(roll["items"], key=lambda candidate: candidate["class_path"] in native_loot.CASH_RANGES)
    return item, native_world_loot.crate_identity(roll["id"], item["guid"])


async def press_runtime_crate_pickup(shared, fixture, identity, actor):
    attempts = []
    clock = asyncio.get_running_loop().time

    async def action(verb):
        requested = time.time()
        raw = await fixture.action(197, verb if verb == "nearby-close" else f"{verb}|{actor}")
        result = raw.decode("ascii", errors="backslashreplace")
        attempts.append({"input": verb, "result": result})
        return requested, result

    async def menu(verb):
        deadline = clock() + 2
        expected = "stock-drop-menu\t" + verb.removeprefix("nearby-")
        while True:
            _, result = await action(verb)
            if result == expected:
                return
            assert result.startswith("stock_drop_waiting_inventory_") and clock() < deadline, result
            await asyncio.sleep(.10)

    try:
        for verb in ("pickup-focus", *(f"pickup-focus-{side}" for side in range(4))):
            requested, result = await action(verb)
            if result == "board_fixture_exact_floor_unavailable":
                continue
            tag, *fields = result.split("\t")
            assert tag == "runtime-crate-pickup-focus" and len(fields) == 4, result
            if fields[0] == PRESSED.decode("ascii"):
                return requested, "interact"
            assert fields[0] in {"door_fixture_stock_focus_missed_exact_knob", "door_fixture_guest_not_at_knob"}, result

        for side in (None, 1, 3):
            if side is not None:
                _, positioned = await action(f"pickup-approach-{side}")
                if positioned == "board_fixture_exact_floor_unavailable":
                    continue
                assert positioned.startswith("runtime-crate-pickup-positioned\t"), positioned
            try:
                await menu("nearby-open")
                deadline = clock() + 1
                while True:
                    requested, result = await action("nearby-pickup")
                    if result.startswith("runtime-crate-nearby-pickup\t"):
                        _, guid, count = result.split("\t")
                        assert native_loot.valid_guid(guid) and int(count) >= 0, result
                        return requested, "nearby"
                    assert result.startswith("stock_drop_waiting_nearby_"), result
                    if clock() >= deadline:
                        break
                    await asyncio.sleep(.10)
            finally:
                await menu("nearby-close")
        raise AssertionError(f"The exact projected Toolbox item could not be reached by stock input: {attempts!r}")
    finally:
        runtime.write_json(shared / "a-stock-runtime-crate-pickup-input.json", {
            **identity, "actor": actor, "attempts": attempts,
        })


async def guest_claim(shared, fixture, client, identity, *, stem="stock-crate", roll=None):
    if roll is None:
        roll = runtime.read_json(shared / "a-stock-crate-adopted.json")["roll"]
    crate = roll["crate"]
    item, projected = select_claim(roll)
    original = fingerprint(client.bridge.process.profile)
    scope = (identity["session"], identity["visit"], OBSERVATORY, identity["pawn"])
    seat = ("connected", OBSERVATORY, identity["pawn"])

    def current_scope():
        return (client.stock_interaction_scope() == scope and client.last_game.get("save_scope") == identity["scope"]
                and client.world_loot.seat == seat)

    replica = await wait_for(lambda: client.last_game.get(native_world_loot.KEY, {}).get(projected),
                             "the actual guest stock crate item", timeout=12)
    projection_epoch = client.world_loot.epoch
    assert current_scope() and party.REQUEST_ID.fullmatch(projection_epoch or ""), (scope, projection_epoch)
    assert (replica["map"], replica["epoch"], replica["pawn"], replica["class_path"], replica["id"]) == (
        OBSERVATORY, projection_epoch, identity["pawn"], item["class_path"], projected), replica
    def retired():
        assert current_scope() and client.world_loot.epoch == projection_epoch, (scope, projection_epoch)
        current = client.gameplay.get(native_loot.STATE_KEY, {}).get(crate, {})
        if projected not in client.last_game.get(native_world_loot.KEY, {}) and any(
                row["guid"] == item["guid"] and row.get("claimed_by") == identity["character"]
                for row in current.get("items", ())):
            return True
        return None

    async with sample_guest_ticks(fixture) as sample:
        if stem == "stock-runtime-crate":
            requested, input_source = await press_runtime_crate_pickup(shared, fixture, identity, replica["actor"])
        else:
            requested = time.time()
            pressed = await fixture.action(13, replica["actor"])
            assert pressed == PRESSED, pressed
            input_source = "interact"
        applied = await wait_message(shared, f"b-{stem}-claim-accepted.json", identity, timeout=12)
        claim = applied["claim"]
        assert claim["guid"] == item["guid"] and claim["claimed_by"] == identity["character"]
        await wait_for(retired, "the claimed stock item retired on the guest", timeout=12)
        sample["input_to_pickup_retired_ms"] = elapsed_ms(requested, time.time())
        guid = applied.get("inventory_guid")
        if guid:
            def pickup_event():
                return next((row for row in worker_events(client.control)
                             if row.get("event") == "native_pickup_inventory_applied"
                             and row.get("operation_id") == claim["operation_id"] and row.get("guid") == guid), None)

            event = await wait_for(pickup_event, "the exact typed guest stock pickup result", timeout=8)
            sample["input_to_inventory_applied_ms"] = elapsed_ms(requested, event["time_unix"])
    evidence = {"projected_actor": replica["actor"], "projection_epoch": projection_epoch, "retired": True,
                "timing": sample, "claim_operation": claim["operation_id"], "crate": crate, "input_source": input_source}
    if guid:
        assert event["outcome"] in {"added", "present", "merged"}
        tag, _, text = (await fixture.action(14, guid)).partition(b"\t")
        assert tag == b"inventory" and text.startswith(b"(") and text.endswith(b")"), (tag, text)
        assert sha256(text).hexdigest() == applied["inventory_sha256"]
        evidence.update(inventory_sha256=applied["inventory_sha256"], applied=event)
    assert fingerprint(client.bridge.process.profile) == original
    runtime.write_json(shared / f"a-{stem}-claim-applied.json", {**identity, **evidence})
    return evidence


async def host_claim(shared, fixture, engine, host, identity, character, pawn, checkpoint, *, stem="stock-crate", roll=None):
    if roll is None:
        roll = runtime.read_json(shared / COMPLETE)["roll"]
    crate = roll["crate"]
    item, projected = select_claim(roll)
    original = fingerprint(engine.profile, engine.session_directory)
    initial_revision = checkpoint(engine)["revision"]

    def accepted():
        rows = [row for row in worker_events(host.control) if row.get("event") == "native_loot_claim_accepted"
                and row.get("guid") == item["guid"] and row.get("claimed_by") == character]
        assert len(rows) <= 1, rows
        return rows[0] if rows else None

    claim = await wait_for(accepted, "one authenticated guest stock pickup", timeout=19)
    receipt, = [row for row in host.party["receipts"][character] if row["id"] == claim["operation_id"]]
    assert receipt["result"]["native_loot_crate"] == crate and receipt["result"]["native_loot_claim"]["guid"] == item["guid"]
    assert receipt["request"] == [native_loot.CLAIM, item["guid"], crate]
    assert any(row["guid"] == item["guid"] and row.get("claimed_by") == character
               for row in host.party[native_loot.STATE_KEY][crate]["items"])
    proof = {"claim": claim, "identity": projected}
    if not claim.get("wallet_credit"):
        guid = claim.get("inventory_guid", item["guid"])
        body = await engine.bridge.capture_guest_inventory(host.control.generation, host.zone_epoch, OBSERVATORY,
                                                           character, pawn)
        rows = [line.split(b"\t", 5) for line in body.splitlines() if line.startswith(b"item\tbackpack\t")]
        row, = [row for row in rows if row[3] == guid.encode("ascii") and row[4] == item["class_path"].encode("ascii")]
        proof.update(inventory_guid=guid, inventory_sha256=sha256(row[5]).hexdigest())
    runtime.write_json(shared / f"b-{stem}-claim-accepted.json", {**identity, **proof})
    peer = await wait_message(shared, f"a-{stem}-claim-applied.json", identity, timeout=15)
    assert peer["retired"] and peer.get("inventory_sha256") == proof.get("inventory_sha256")
    assert (peer["crate"], peer["claim_operation"]) == (crate, claim["operation_id"]), peer
    assert checkpoint(engine)["revision"] == initial_revision
    assert fingerprint(engine.profile, engine.session_directory) == original
    evidence = {**identity, **proof, "guest": peer, "pid": engine.pid, "checkpoint_unchanged": True, "verified": True}
    runtime.write_json(shared / (CLAIM_COMPLETE if stem == "stock-crate" else f"b-{stem}-claim-proof.json"), evidence)
    return evidence


async def guest_runtime(shared, fixture, client, identity):
    initial = fingerprint(client.bridge.process.profile)
    staged = await wait_message(shared, "b-stock-runtime-crate-born.json", identity, timeout=10)
    crate = staged["crate"]
    assert crate.startswith(RUNTIME_TOOLBOX) and native_loot.crate_area(crate) == OBSERVATORY, crate
    await wait_for(lambda: client.last_game.get("native_loot_crates", {}).get(crate, {}).get("state") == "ready",
                   "the exact native runtime crate owner reference", timeout=8)
    observed = await fixture.action(197, f"observe|{crate}")
    assert observed == b"runtime-crate-ready", observed
    runtime.write_json(shared / "a-stock-runtime-crate-ready.json", {**identity, "crate": crate})
    native_action = client.gameplay_action
    request = None

    async def observe_report(action, operation, target, *args, **kwargs):
        nonlocal request
        if action == native_crate_outcome.REPORT and json.loads(target).get("crate") == crate:
            assert request in (None, (action, operation, target)), operation
            request = action, operation, target
        return await native_action(action, operation, target, *args, **kwargs)

    with patch.object(client, "gameplay_action", observe_report):
        for side in (1, 2):
            stage = await wait_message(shared, f"b-stock-runtime-crate-stage-{side}.json", identity)
            await await_stock_guest_prop_approach(client, stage["position"], identity=identity, tolerance=35,
                                                  label="the exact runtime crate approach")
            for _ in range(12):
                pressed = await fixture.action(197, f"press|{crate}")
                if pressed not in RETRY:
                    break
                await asyncio.sleep(.1)
            assert pressed == PRESSED or pressed in RETRY, pressed
            runtime.write_json(shared / f"a-stock-runtime-crate-press-{side}.json",
                               {**identity, "result": pressed.decode("ascii")})
            if pressed == PRESSED:
                break
        assert pressed == PRESSED, pressed
        settled = await wait_message(shared, "b-stock-runtime-crate-adopted.json", identity)
    roll = settled["roll"]
    check_roll(roll, identity["character"], OBSERVATORY, crate)
    assert request is not None and request[1] == roll["id"], (request, roll)
    await wait_for(lambda: client.gameplay.get(native_loot.STATE_KEY, {}).get(crate) == roll,
                   "the shared native runtime crate roll", timeout=8)
    observed = await fixture.action(197, f"observe|{crate}")
    assert observed == b"runtime-crate-exhausted", observed
    projected = {native_world_loot.crate_identity(roll["id"], item["guid"]) for item in roll["items"]}
    await wait_for(lambda: projected <= client.last_game.get(native_world_loot.KEY, {}).keys(),
                   "the exact runtime crate item projections", timeout=8)
    runtime.write_json(shared / "a-stock-runtime-crate-adopted.json", {**identity, "roll": roll, "projected": sorted(projected)})
    claim = await guest_claim(shared, fixture, client, identity, stem="stock-runtime-crate", roll=roll)
    await wait_message(shared, "b-stock-runtime-crate-retired.json", identity)
    await wait_for(lambda: crate not in client.last_game.get("native_loot_crates", {})
                   and crate not in client.gameplay.get(native_loot.STATE_KEY, {})
                   and not projected.intersection(client.last_game.get(native_world_loot.KEY, {})),
                   "retirement of the exact owner and its runtime loot", timeout=8)
    try:
        await native_action(*request)
    except RuntimeError as refused:
        assert str(refused) == "native_loot_runtime_crate_ended", refused
    else:
        raise AssertionError("A retired runtime crate accepted another report")
    assert fingerprint(client.bridge.process.profile) == initial
    runtime.write_json(shared / "a-stock-runtime-crate-proof.json", {
        **identity, "verified": True, "roll": roll, "projected": sorted(projected), "stale_report_refused": True,
        "claim_operation": claim["claim_operation"], "pid": client.bridge.process.pid, "pickup_input": claim["input_source"],
    })


async def host_runtime(shared, fixture, engine, worker, identity, character, pawn, checkpoint):
    initial = fingerprint(engine.profile, engine.session_directory)
    revision = checkpoint(engine)["revision"]
    spawned = (await fixture.action(197, "spawn")).decode("ascii", errors="backslashreplace")
    runtime.write_json(shared / "b-stock-runtime-crate-spawn.json", {**identity, "result": spawned})
    assert spawned.startswith("runtime-crate-spawned\t"), spawned
    try:
        _, spawned_actor, *xyz = spawned.split("\t")
        assert spawned_actor.startswith(f"Loot_ToolBox_BP_C {OBSERVATORY}.") and len(xyz) == 3, spawned
        position = list(map(float, xyz))
        assert len(position) == 3 and all(map(math.isfinite, position)), spawned
        observations = {}
        try:
            async with asyncio.timeout(8):
                crate = None
                while crate is None:
                    for name in worker.last_game.get("native_loot_crates", {}):
                        if not name.startswith(RUNTIME_TOOLBOX) or native_loot.crate_area(name) != OBSERVATORY:
                            continue
                        result = await fixture.action(197, f"identify|{name}")
                        observations[name] = result.decode("ascii", errors="backslashreplace")
                        if result == b"runtime-crate-identified":
                            crate = name
                            break
                    if crate is None:
                        await asyncio.sleep(.07)
        except TimeoutError as error:
            error.add_note(f"Runtime toolbox {spawned_actor} never bound to its native owner reference: {observations!r}")
            raise
        assert crate not in worker.party.get(native_loot.STATE_KEY, {}), crate
        runtime.write_json(shared / "b-stock-runtime-crate-born.json", {
            **identity, "crate": crate, "spawned_actor": spawned_actor, "spawned_position": position,
        })
        ready = await wait_message(shared, "a-stock-runtime-crate-ready.json", identity)
        assert ready["crate"] == crate, ready
        for side, verb in ((1, "stage"), (2, "stage-alternate")):
            tag, *xyz = (await fixture.action(197, f"{verb}|{pawn}")).decode("ascii").split("\t")
            assert tag == "runtime-crate-staged" and len(xyz) == 3, (tag, xyz)
            position = list(map(float, xyz))
            runtime.write_json(shared / f"b-stock-runtime-crate-stage-{side}.json", {**identity, "position": position})
            pressed = await wait_message(shared, f"a-stock-runtime-crate-press-{side}.json", identity)
            if pressed["result"] == PRESSED.decode("ascii"):
                break
        assert pressed["result"] == PRESSED.decode("ascii"), pressed
        retained = await wait_for(lambda: worker.party.get(native_loot.STATE_KEY, {}).get(crate),
                                  "the authenticated runtime crate adoption", timeout=12)
        roll = native_loot.public_roll(retained)
        check_roll(roll, character, OBSERVATORY, crate)
        assert retained["runtime_visit"] == identity["visit"] and retained["escrow"]["pending"] is True, retained
        assert crate not in native_loot.checkpoint_party(worker.party).get(native_loot.STATE_KEY, {}), crate
        observed = await fixture.action(197, f"observe|{crate}")
        assert observed == b"runtime-crate-exhausted", observed
        runtime.write_json(shared / "b-stock-runtime-crate-adopted.json", {**identity, "roll": roll})
        guest = await wait_message(shared, "a-stock-runtime-crate-adopted.json", identity)
        assert guest["roll"] == roll and len(guest["projected"]) == len(roll["items"]), guest
        claim = await host_claim(shared, fixture, engine, worker, identity, character, pawn, checkpoint,
                                 stem="stock-runtime-crate", roll=roll)
        assert worker.party[native_loot.STATE_KEY][crate]["runtime_visit"] == identity["visit"], crate
        destroyed = await fixture.action(197, "destroy")
        assert destroyed == b"runtime-crate-destroyed", destroyed
        await wait_for(lambda: crate in worker.last_game.get(native_loot.RUNTIME_ENDED, {})
                       and crate not in worker.party.get(native_loot.STATE_KEY, {}),
                       "the host's exact native runtime crate retirement", timeout=8)
        runtime.write_json(shared / "b-stock-runtime-crate-retired.json", {**identity, "crate": crate})
        finished = await wait_message(shared, "a-stock-runtime-crate-proof.json", identity)
    finally:
        destroyed = await fixture.action(197, "destroy")
        restored = await fixture.action(197, f"restore|{pawn}")
        assert destroyed in (b"runtime-crate-destroyed", b"runtime-crate-already-absent"), destroyed
        assert restored in (b"runtime-crate-restored", b"runtime-crate-not-staged"), restored
    assert finished["verified"] and finished["stale_report_refused"] and finished["roll"] == roll, finished
    assert_checkpoint_unchanged(engine, checkpoint, revision, initial)
    runtime.write_json(shared / "b-stock-runtime-crate-proof.json", {
        **identity, "verified": True, "roll": roll, "checkpoint_unchanged": True,
        "retired": True, "stale_report_refused": True, "guest": finished,
        "claim_operation": claim["claim"]["operation_id"], "pid": engine.pid,
    })

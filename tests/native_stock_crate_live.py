"""Verify a resident guest's stock first-open and the shared typed loot outcome."""

import asyncio
from collections import deque
from contextlib import asynccontextmanager, contextmanager
from hashlib import sha256
import json
import math
import os
import re
import time
import traceback
from unittest.mock import patch

from tools.silverfish import native_crate_outcome, native_loot, native_world_loot, party, runtime
from tools.silverfish.authored_loot import SMALL_CABINET as LAB_CABINET
from tools.silverfish.local_bridge import LocalCommandNotSubmitted, LocalCommandReplyUnavailable
from tools.silverfish.travel import CROSSROADS, OBSERVATORY

from ._native_resident_host_detached_save_fixture import fingerprint, message, wait_for, worker_events
from ._native_stock_door_live_fixture import PRESSED, RETRY, run_optional as run_stock_optional
from ._native_stock_guest_prop_proof_fixture import await_stock_guest_prop_approach
from ._native_stock_zone_travel_fixture import assert_checkpoint_unchanged


FLAG = "SILVERFISH_COOP_NATIVE_STOCK_CRATE_PROOF"
CLAIM_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_CRATE_CLAIM_PROOF"
RUNTIME_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_RUNTIME_CRATE_PROOF"
RUNTIME_TOOLBOX = "Loot_ToolBox_BP_C /Game/Classes/Actors/Lootables/Loot_ToolBox_BP.Loot_ToolBox_BP_C runtime:"
RUNTIME_SMALL_CABINET = (
    "LootCabnet_Small_BP_C /Game/Classes/Actors/Lootables/LootCabnet_Small_BP.LootCabnet_Small_BP_C runtime:"
)
CABINET_ROLL_ITEM = "/Game/Classes/Items/Ammo_Pistol_BP.Ammo_Pistol_BP_C"
CABINET_ROLL_EXPECTED_VALUE = 128.
CABINET_ROLL_PREIMAGE = (
    "crate", "item_class", "weight", "item_expected_value", "spawner_expected_value_before", "table_rows_before",
    "table_preimage",
)
CABINET_GROUND_STEM = "stock-streamed-runtime-small-cabinet-ground"
CABINET_STANCE_ANGLES = (0, 30, -30, 55, -55)
CABINET_GROUND_TOLERANCE = 35.
CABINET_PICKUP_STANCE_TOLERANCE = 3.
CABINET_APPROACH_REFUSED = {b"door_fixture_stock_focus_missed_exact_knob", b"door_fixture_guest_not_at_knob"}
CABINET_PICKUP_RETRY = {"door_fixture_guest_input_not_ready", "door_fixture_stock_input_not_ready"}
CRATE = f"LootCrate_Small_BP_C {OBSERVATORY}.Observitory_P:PersistentLevel.LootCrate_Small_BP_C_1"
OBSERVATORY_CABINET = f"LootCabnet_Small_BP_C {OBSERVATORY}.Observitory_P:PersistentLevel.LootCabnet_Small_BP_C_3"
CROSSROADS_CRATE = f"LootCrate_Small_BP_C {CROSSROADS}.CrossRoads_P:PersistentLevel.LootCrate_Small_BP_C_3"
DISCOVERED_CRATE_CLASS = "/Game/Classes/Actors/Lootables/LootCrate_Small_BP.LootCrate_Small_BP_C"
DISCOVERED_CRATE = f"LootCrate_Small_BP_C {DISCOVERED_CRATE_CLASS} {CROSSROADS}.CrossRoads_P:PersistentLevel.LootCrate_Small_BP_C_8"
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


async def observe_timed_crate(fixture):
    async with asyncio.timeout(16):
        while (raw := await fixture.action(197, "timed-observe")) in {b"timed-crate-waiting", b"timed-crate-not-ready"}:
            await asyncio.sleep(.08)
        fields = raw.decode("ascii").split("\t")
        assert len(fields) == 7 and fields[0] == "timed-crate-observed", raw
        _, path, exhausted, active, recreated, count, persistent = fields
        assert all(value in {"true", "false"} for value in (exhausted, active, recreated, persistent)), raw
        crate = f"LootCrate_Small_BP_C {DISCOVERED_CRATE_CLASS} {CROSSROADS}|{path}"
        assert native_loot.resident_placed_crate(crate), crate
        return {"crate": crate, "exhausted": exhausted == "true", "active": active == "true",
                "recreated": recreated == "true", "activations": int(count), "persistent": persistent == "true"}


async def unload_timed_room(fixture):
    assert await fixture.action(197, "timed-unload") == b"timed-crate-unloading"
    async with asyncio.timeout(14):
        while (raw := await fixture.action(197, "timed-observe")) == b"timed-crate-waiting":
            await asyncio.sleep(.08)
    assert raw == b"timed-crate-unloaded", raw


async def restore_timed_stage(fixture, pawn):
    deadline = time.monotonic() + 5
    while True:
        restored = await fixture.action(187, pawn)
        if restored.startswith(b"stock-crate-stage-restored\t") and not restored.endswith(b"no-stage"):
            return
        if restored != b"crate_fixture_stage_restore_unverified" or time.monotonic() >= deadline:
            raise AssertionError(restored)
        await asyncio.sleep(.1)


async def host_timed_streamed_crate(shared, fixture, engine, worker, identity, character, pawn, checkpoint):
    initial = fingerprint(engine.profile, engine.session_directory)
    revision = checkpoint(engine)["revision"]
    assert await fixture.action(197, "timed-load") == b"timed-crate-loading"
    stock = await observe_timed_crate(fixture)
    assert not stock["exhausted"] and not stock["active"], stock
    crate = stock["crate"]
    assert crate not in worker.party.get(native_loot.STATE_KEY, {})
    try:
        assert await fixture.action(197, "timed-control") == b"timed-crate-control-registered"
        guest = await wait_message(shared, "a-timed-crate-original-ready.json", identity, timeout=30)
        assert guest["crate"] == crate, guest
        raw = await fixture.action(197, f"timed-stage|{pawn}")
        fields = raw.decode("ascii").split("\t")
        assert len(fields) == 4 and fields[0] == "timed-crate-stage", raw
        position = list(map(float, fields[1:]))
        assert all(map(math.isfinite, position)), raw
        runtime.write_json(shared / "b-timed-crate-original-stage.json", {**identity, "position": position})
        original = native_loot.public_roll(await wait_for(
            lambda: worker.party.get(native_loot.STATE_KEY, {}).get(crate), "the original timed crate roll"))
        check_roll(original, character, CROSSROADS, crate)
        stock = await observe_timed_crate(fixture)
        assert stock["exhausted"] and stock["active"] and stock["persistent"], stock
        runtime.write_json(shared / "b-timed-crate-original-roll.json", {**identity, "roll": original, "stock": stock})

        guest = await wait_message(shared, "a-timed-crate-unloaded.json", identity, timeout=25)
        assert guest["roll"] == original, guest
        await unload_timed_room(fixture)
        runtime.write_json(shared / "b-timed-crate-host-away-active.json", {**identity, "roll": original})
        prior = await wait_message(shared, "a-timed-crate-active-reloaded.json", identity, timeout=25)
        assert prior["projection_allowed"] and prior["stock"]["exhausted"], prior
        await wait_message(shared, "a-timed-crate-active-unloaded.json", identity, timeout=20)
        assert await fixture.action(197, "timed-load") == b"timed-crate-loading"
        stock = await observe_timed_crate(fixture)
        assert stock["recreated"] and stock["exhausted"] and stock["active"], stock
        days = []
        for _ in range(12):
            if not stock["active"]:
                break
            result = (await fixture.action(197, "timed-day")).decode("ascii").split("\t")
            assert len(result) == 3 and result[0] == "timed-crate-day", result
            days.append(result[1:])
            stock = await observe_timed_crate(fixture)
        assert days and not stock["active"] and stock["exhausted"], (stock, days)
        await unload_timed_room(fixture)
        assert native_loot.published_for_host(worker, CROSSROADS).get(crate) == original
        runtime.write_json(shared / "b-timed-crate-host-away-expired.json", {**identity, "roll": original})
        early = await wait_message(shared, "a-timed-crate-expired-reloaded.json", identity, timeout=25)
        assert not early["projection_allowed"] and not early["stock"]["exhausted"], early
        restage = (await fixture.action(197, f"timed-restage|{pawn}")).decode("ascii").split("\t")
        assert len(restage) == 4 and restage[0] == "timed-crate-stage", restage
        runtime.write_json(shared / "b-timed-crate-replenished-stage.json",
                           {**identity, "position": list(map(float, restage[1:]))})

        def replacement():
            candidate = worker.party.get(native_loot.STATE_KEY, {}).get(crate)
            if candidate and candidate["id"] != original["id"]:
                return candidate
            return None

        roll = native_loot.public_roll(await wait_for(replacement, "the guest's roll while the host room is absent"))
        check_roll(roll, character, CROSSROADS, crate)
        item, _ = select_claim(roll)
        assert item["class_path"] == "/Game/Classes/Items/Item_Bandage.Item_Bandage_C", roll
        assert worker.party[native_loot.RETIRED][original["id"]] == crate
        assert await fixture.action(197, "timed-observe") == b"timed-crate-unloaded"
        runtime.write_json(shared / "b-timed-crate-replenished-roll.json", {**identity, "roll": roll, "host_unloaded": True})
        pickup = await host_claim(shared, fixture, engine, worker, identity, character, pawn, checkpoint,
                                  stem="timed-crate-replenished", roll=roll)
        assert await fixture.action(197, "timed-observe") == b"timed-crate-unloaded"
        claimed = native_loot.published_for_host(worker, CROSSROADS)[crate]
        assert claimed["id"] == roll["id"] and any(row["guid"] == item["guid"] and row["claimed_by"] == character
                                                    for row in claimed["items"])
        assert await fixture.action(197, "timed-load") == b"timed-crate-loading"
        stock = await observe_timed_crate(fixture)
        assert stock["crate"] == crate and stock["recreated"] and stock["exhausted"] and stock["active"], stock
        assert native_loot.published_for_host(worker, CROSSROADS).get(crate) == claimed
        await restore_timed_stage(fixture, pawn)
        runtime.write_json(shared / "b-timed-crate-replenished-ready.json", {**identity, "days": days, "stock": stock})
        await wait_message(shared, "a-timed-crate-finished.json", identity)
        assert_checkpoint_unchanged(engine, checkpoint, revision, initial)
        runtime.write_json(shared / "b-stock-timed-crate-proof.json",
                           {**identity, "old_roll": original, "new_roll": roll, "days": days,
                            "before_expiry": prior, "after_expiry": early, "pickup": pickup,
                            "host_unloaded_at_pickup": True, "verified": True})
    finally:
        await fixture.action(187, pawn)
        await unload_timed_room(fixture)


async def guest_timed_streamed_crate(shared, fixture, client, identity):
    save_scope = client.last_game.get("save_scope")
    assert save_scope and client.resident_world_loot_metadata(client.stock_interaction_scope())
    identity = {**identity, "scope": save_scope}

    async def reload_before_host(label, allowed):
        on_host_away = await wait_message(shared, f"b-timed-crate-host-away-{label}.json", identity, timeout=40)
        assert on_host_away["roll"] == original
        checked = asyncio.Event()
        decisions = []
        check = client.check_resident_crate_projection

        async def observe(scope, target, roll):
            answer = await check(scope, target, roll)
            if (target, roll) == (crate, original["id"]):
                if answer == ("retained" if allowed else "expired"):
                    decisions.append(answer == "retained")
                    checked.set()
            return answer

        with patch.object(client, "check_resident_crate_projection", observe):
            assert await fixture.action(197, "timed-load") == b"timed-crate-loading"
            loaded = await observe_timed_crate(fixture)
            assert not loaded["active"] and loaded["recreated"], loaded
            async with asyncio.timeout(9):
                await checked.wait()
                while True:
                    stock = await observe_timed_crate(fixture)
                    if stock["exhausted"] == allowed:
                        break
                    await asyncio.sleep(.08)
            assert client.gameplay.get(native_loot.STATE_KEY, {}).get(crate) == original
            runtime.write_json(shared / f"a-timed-crate-{label}-reloaded.json",
                               {**identity, "loaded": loaded, "stock": stock,
                                "projection_allowed": decisions[-1], "roll": original})

    assert await fixture.action(197, "timed-load") == b"timed-crate-loading"
    stock = await observe_timed_crate(fixture)
    assert not stock["exhausted"] and not stock["active"], stock
    crate = stock["crate"]
    try:
        runtime.write_json(shared / "a-timed-crate-original-ready.json", {**identity, "crate": crate})
        stage = await wait_message(shared, "b-timed-crate-original-stage.json", identity)
        await await_stock_guest_prop_approach(client, stage["position"], identity=identity, tolerance=35,
                                              label="the guest near the timed crate")
        assert await fixture.action(197, "timed-press") == PRESSED
        host = await wait_message(shared, "b-timed-crate-original-roll.json", identity, timeout=16)
        original = host["roll"]
        await wait_for(lambda: client.gameplay.get(native_loot.STATE_KEY, {}).get(crate) == original,
                       "the guest receiving the original timed crate roll")
        stock = await observe_timed_crate(fixture)
        assert stock["exhausted"] and not stock["active"], stock
    finally:
        await unload_timed_room(fixture)
    runtime.write_json(shared / "a-timed-crate-unloaded.json", {**identity, "roll": original})

    await reload_before_host("active", True)
    await unload_timed_room(fixture)
    runtime.write_json(shared / "a-timed-crate-active-unloaded.json", identity)
    await reload_before_host("expired", False)
    try:
        stage = await wait_message(shared, "b-timed-crate-replenished-stage.json", identity)
        await await_stock_guest_prop_approach(client, stage["position"], identity=identity, tolerance=35,
                                              label="the guest near the replenished timed crate")
        setup = await fixture.action(197, "timed-prepare-item")
        assert setup == b"timed-crate-pickup-loot-prepared", setup
        pressed = await fixture.action(197, "timed-press")
        assert pressed == PRESSED, pressed
        host = await wait_message(shared, "b-timed-crate-replenished-roll.json", identity, timeout=16)
        roll = host["roll"]
        assert host["host_unloaded"] and roll["id"] != original["id"]
        await wait_for(lambda: client.gameplay.get(native_loot.STATE_KEY, {}).get(crate) == roll,
                       "the guest receiving the replenished roll while the host room is absent")
        stock = await observe_timed_crate(fixture)
        assert stock["exhausted"] and not stock["active"], stock
        await guest_claim(shared, fixture, client, identity, stem="timed-crate-replenished", roll=roll)
        await wait_message(shared, "b-timed-crate-replenished-ready.json", identity)
        runtime.write_json(shared / "a-timed-crate-finished.json", {**identity, "roll": roll})
    finally:
        await unload_timed_room(fixture)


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


def samples_guest_ticks(area):
    return area in (OBSERVATORY, CROSSROADS) and os.environ.get(FRAME_SAMPLE_FLAG) == "1"


@asynccontextmanager
async def sample_guest_ticks(fixture, area):
    sample = {}
    if not samples_guest_ticks(area):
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
            assert result[0] == "stock-crate-frame-sample" and len(result) in (24, 29), result
            (intervals, p50, p99, longest, max_pre, max_engine, viewport_frames, engine, between, resident, dispatch,
             crate_roll, crate_receipt) = map(int, result[1:14])
            sequence, admission, trait, qualify, bind, stock, spawn, spawn_calls, verify, early = map(int, result[14:24])
            assert intervals > 0 and 0 < p50 <= p99 <= longest, result
            assert min(max_pre, max_engine, viewport_frames, engine, between, resident, dispatch,
                       crate_roll, crate_receipt) >= 0, result
            assert engine <= max_engine and engine + between <= longest, result
            assert min(sequence, admission, trait, qualify, bind, stock, spawn, spawn_calls, verify) >= 0, result
            assert spawn <= stock and early in (0, 1), result
            if len(result) == 29:
                assert result[24] == "crate-input-v1", result
                input_sequence, submitted_us, dispatched_us, enqueued_us = map(int, result[25:])
                assert input_sequence > 0 and 0 < submitted_us <= dispatched_us, result
                assert enqueued_us == 0 or dispatched_us <= enqueued_us, result
                sample["native_input"] = (input_sequence, submitted_us, dispatched_us, enqueued_us)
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


@contextmanager
def capture_local_projection_timing(client, visit, *, enabled):
    if not enabled:
        yield None
        return

    original = client.control.event
    mailbox = client.bridge.local_bridge
    read_input = mailbox.read_input
    session, visit_id, area, pawn = visit
    expected = (b"native-resident-crate-press", session.encode(), visit_id.encode(),
                client.last_game["save_scope"].encode(), area.encode(), pawn.encode())
    crate = CROSSROADS_CRATE.encode()
    drains, projections, reads = deque(maxlen=8), deque(maxlen=8), deque(maxlen=8)

    def read(limit=64):
        began_us = time.monotonic_ns() // 1000
        records = read_input(limit)
        returned_us = time.monotonic_ns() // 1000
        for raw in records:
            if not raw.startswith(expected[0]):
                continue
            prefix, _, reply = raw.partition(b"\n")
            row = prefix.split(b"\t")
            if (len(row) == 8 and tuple(row[:6]) == expected and row[7] == crate
                    and re.fullmatch(rb"[1-9][0-9]{0,19}", row[6])
                    and reply.startswith(b"native-loot-outcome-reply\t")):
                reads.append((int(row[6]), began_us, returned_us))
        return records

    def collect(event, **fields):
        if event == "native_crate_input_timing":
            if fields.get("crate") == CROSSROADS_CRATE:
                drains.append(fields)
            return
        if event == "native_crate_projection_timing":
            pending = client.provisional_crate_rolls.get(CROSSROADS_CRATE)
            if pending and pending[0] == visit and fields.get("map") == visit[2]:
                roll = pending[1]
                requested = fields.get("crate_items", ())
                projected = client.last_game.get(native_world_loot.KEY, {})
                for item in roll["items"]:
                    identity = native_world_loot.crate_identity(roll["id"], item["guid"])
                    replica = projected.get(identity)
                    if (identity in requested and replica and
                            (replica.get("id"), replica.get("map"), replica.get("pawn"), replica.get("class_path")) ==
                            (identity, visit[2], visit[3], item["class_path"])):
                        projections.append((roll["id"], identity, fields, time.monotonic_ns() // 1000))
            return
        return original(event, **fields)

    # Reuse the worker's optional timing stamps without logging every frame.
    with (patch.object(client, "trace_crate_timing", True), patch.object(client.control, "event", collect),
          patch.object(mailbox, "read_input", read)):
        yield drains, projections, reads


def projection_intervals(capture, rolled, item, requested_us, observed_us):
    drains, projections, _ = capture
    operation = rolled["operation_id"]
    drain = next((row for row in drains if row["operation_id"] == operation), {})
    projection = next(((fields, visible_us) for op, identity, fields, visible_us in projections
                       if op == operation and identity == item and "native_reply_us" in fields), None)
    if projection is None:
        return {"status": "matching_projection_unobserved", "operation": operation, "item": item}
    fields, visible_us = projection
    keys = ("worker_frame_start_us", "worker_frame_ready_us", "lane_enter_us", "lane_acquired_us",
            "native_submit_return_us", "native_reply_us")
    times = (requested_us, drain.get("worker_input_drained_us"), rolled.get("worker_projection_wake_us"),
             *(fields.get(key) for key in keys), visible_us, observed_us)
    names = ("request_to_worker_drain_us", "worker_drain_to_preview_wake_us", "preview_wake_to_worker_frame_us",
             "worker_frame_build_us", "command_setup_us", "command_lane_wait_us", "native_submit_us",
             "native_submit_to_reply_us", "reply_to_worker_visibility_us", "worker_visibility_to_fixture_observation_us")
    result = {"operation": operation, "item": item, "bridge_ticket": fields.get("bridge_ticket")}
    if not all(type(value) is int for value in times) or times != tuple(sorted(times)):
        return {**result, "status": "incomplete_or_unordered"}
    return {**result, "status": "complete", **{
        name: end - start for name, start, end in zip(names, times[:-1], times[1:], strict=True)
    }}


def local_input_intervals(capture, native, requested_us, interaction):
    sequence = interaction["sequence"]
    if native is None:
        return {"status": "native_input_timing_unavailable", "sequence": sequence}
    drains, _, reads = capture
    match = next(((began, returned) for press, began, returned in reads if press == sequence), None)
    native_sequence, submitted_us, dispatched_us, enqueued_us = native
    result = {"sequence": sequence}
    if not match or native_sequence != sequence or not enqueued_us:
        return {**result, "status": "unmatched_input"}
    read_began_us, read_returned_us = match
    times = requested_us, submitted_us, dispatched_us, enqueued_us, read_returned_us
    if times != tuple(sorted(times)):
        return {**result, "status": "unordered_input", "marks_us": times}
    names = ("request_to_native_submit_us", "native_submit_to_stock_dispatch_us", "stock_dispatch_to_fifo_enqueue_us",
             "fifo_enqueue_to_first_worker_read_us")
    result.update(status="complete", **{
        name: end - start for name, start, end in zip(names, times[:-1], times[1:], strict=True)
    })
    result["first_worker_read_call_us"] = read_returned_us - read_began_us
    drain = next((row for row in drains if row["operation_id"] == interaction["operation_id"]
                  and row["sequence"] == sequence), None)
    if drain:
        # Negative when the crate worker measures entry before it reads this same batch.
        result["crate_worker_entry_minus_first_read_us"] = drain["worker_input_drained_us"] - read_returned_us
    return result


def check_roll(roll, character, area, crate):
    assert (roll["map"], roll["crate"], roll["opener"]) == (area, crate, character), roll
    assert party.REQUEST_ID.fullmatch(roll["id"]) and isinstance(roll["lucky_looter"], bool)
    assert native_loot.valid_loot_trait_calls(crate, roll["trait_calls"]), roll
    minimum = 0 if crate in (CROSSROADS_CRATE, DISCOVERED_CRATE, LAB_CABINET) or "|" in crate else 1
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
    cabinet = crate in (OBSERVATORY_CABINET, LAB_CABINET)
    if cabinet:
        assert not small_cabinet_doors_open(await stock_small_cabinet_pose(fixture, crate))
    lid_before = await crate_lid_pose(fixture) if area == CROSSROADS else None
    assert local_roll(client.control, crate) is None
    runtime.write_json(shared / f"a-{stem}-ready.json", identity)
    expected_scope = (identity["session"], identity["visit"], area, identity["pawn"])
    release_report = asyncio.Event()
    gameplay_action = client.gameplay_action

    async def hold_report(action, operation, target, *args, **kwargs):
        if action == native_crate_outcome.REPORT and not cabinet:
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
                return replica["actor"], projected
        return None

    try:
        sample_projection = (
            (area, crate) == (CROSSROADS, CROSSROADS_CRATE) and os.environ.get(FRAME_SAMPLE_FLAG) == "1"
        )
        with (patch.object(client, "gameplay_action", hold_report),
              capture_local_projection_timing(client, expected_scope, enabled=sample_projection) as projection_capture):
            for side in (1, 2):
                staged = await wait_message(shared, f"b-{stem}-stage-{side}.json", identity)
                if area == CROSSROADS or cabinet:
                    position = await await_stock_guest_prop_approach(
                        client, staged["position"], identity=identity, tolerance=35, label="the guest's exact crate approach")
                    if cabinet:
                        runtime.write_json(shared / f"a-{stem}-at-{side}.json", {**identity, "position": position})
                async with sample_guest_ticks(fixture, area) as sample:
                    attempts = []
                    for _ in range(6 if cabinet else 15):
                        requested_us = time.monotonic_ns() // 1000
                        requested = time.time()
                        raw = await fixture.action(12, "input-timing" if sample_projection else "")
                        pressed = raw.split(b"\t", 1)[0] if cabinet else raw
                        if cabinet:
                            attempts.append(raw.decode("ascii", errors="backslashreplace"))
                            runtime.write_json(shared / f"a-{stem}-attempts-{side}.json", {**identity, "results": attempts})
                        if pressed not in RETRY:
                            break
                        await asyncio.sleep(.1)
                    assert pressed == PRESSED or pressed in RETRY, pressed
                    runtime.write_json(shared / f"a-{stem}-press-{side}.json",
                                       {**identity, "result": pressed.decode("ascii")})
                    if pressed == PRESSED:
                        try:
                            rolled = await wait_for(lambda: local_roll(client.control, crate),
                                                    "the exact stock local crate roll", timeout=5 if cabinet else 12)
                        except AssertionError:
                            if cabinet:
                                _, _, _, sequence, known, inventory_ready, opened = attempts[-1].split("\t")
                                diagnostic = {"sequence": sequence, "known": known, "inventory_ready": inventory_ready,
                                              "opened_on_press": opened}
                                try:
                                    result = await client.bridge.command(native_crate_outcome.LOCAL_ROLL, crate, sequence,
                                                                        timeout=2, update_status=False)
                                    diagnostic["roll_available"] = result.get("outcome") is not None
                                except (OSError, RuntimeError, ValueError) as error:
                                    diagnostic["roll_read_error"] = str(error)
                                diagnostic["current_crate"] = (await fixture.action(9)).decode("ascii")
                                runtime.write_json(shared / f"a-{stem}-missing-roll.json", {**identity, **diagnostic})
                            raise
                        sample["input_to_local_roll_ms"] = elapsed_ms(requested, rolled["time_unix"])
                        if cabinet:
                            if crate == LAB_CABINET:
                                await wait_for_small_cabinet_doors(fixture, crate)
                            else:
                                assert rolled["item_count"] > 0, ("The cabinet must roll loot for the pickup check", rolled)
                        elif rolled["item_count"] == 0:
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
                            if projection_capture is not None:
                                sample["local_projection"] = {"status": "empty_roll"}
                        else:
                            actor, item = await wait_for(lambda: visible_preview(rolled["operation_id"]),
                                                         "the guest's stock loot before sending its report", timeout=5)
                            observed_us = time.monotonic_ns() // 1000
                            sample["input_to_visible_loot_ms"] = elapsed_ms(requested, time.time())
                            sample["actor_before_report"] = actor
                            if projection_capture is not None:
                                sample["local_projection"] = projection_intervals(
                                    projection_capture, rolled, item, requested_us, observed_us)
                        release_report.set()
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
    if samples_guest_ticks(area):
        timing = sample.get("engine_tick")
        assert timing and timing["max_crate_roll_us"] > 0 and timing["max_crate_receipt_us"] > 0, sample
        phase = sample.get("crate_open")
        assert phase and phase["sequence"] == interaction["sequence"] and phase["stock_us"] > 0, sample
        if sample_projection:
            sample["local_input"] = local_input_intervals(
                projection_capture, sample.pop("native_input", None), requested_us, interaction)
        try:
            sample["stock_breakdown"] = crate_open_breakdown(await fixture.action(9, "open-breakdown"))
        except (AssertionError, RuntimeError, TimeoutError, ValueError) as error:
            sample["stock_breakdown_error"] = repr(error)
    assert (await fixture.action(9)).startswith(b"crate\t1\t")
    if cabinet:
        sample["cabinet_doors"] = await wait_for_small_cabinet_doors(fixture, crate)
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
    cabinet = crate in (OBSERVATORY_CABINET, LAB_CABINET)
    if cabinet:
        assert not small_cabinet_doors_open(await stock_small_cabinet_pose(fixture, crate))
        observer = await fixture.action(9, "cabinet-observer")
        assert observer == b"stock_crate_approach_positioned", observer
    assert crate not in host.party.get(native_loot.STATE_KEY, {})
    await wait_message(shared, f"a-{stem}-ready.json", identity)
    for side, action in ((1, 10), (2, 11)):
        result = await fixture.action(action, pawn)
        stage = result.decode("ascii").split("\t")
        assert stage[0] == "stock_crate_approach_positioned", (action, result, pawn)
        details = {"action": action, "result": result.decode("ascii")}
        if area == CROSSROADS or cabinet:
            assert len(stage) == 4, stage
            details["position"] = list(map(float, stage[1:]))
            assert all(map(math.isfinite, details["position"])), details
        else:
            assert len(stage) == 1, stage
        runtime.write_json(shared / f"b-{stem}-stage-{side}.json", {**identity, **details})
        pressed = await wait_message(shared, f"a-{stem}-press-{side}.json", identity, timeout=22 if cabinet else 12)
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
    doors = await wait_for_small_cabinet_doors(fixture, crate) if cabinet else None
    runtime.write_json(shared / f"b-{stem}-adopted.json", {**identity, "roll": roll})
    peer = await wait_message(shared, f"a-{stem}-adopted.json", identity)
    assert peer["roll"] == roll
    if cabinet:
        assert small_cabinet_doors_open(peer["timing"]["cabinet_doors"]), peer["timing"]["cabinet_doors"]
    if area == CROSSROADS:
        mirror = assert_checkpoint_unchanged(engine, checkpoint, revision, initial)
    else:
        assert checkpoint(engine)["revision"] == revision
        assert fingerprint(engine.profile, engine.session_directory) == initial
        mirror = None
    return {**identity, "pid": engine.pid, "verified": True, "roll": roll, "accepted": adopted,
            "local_event": peer["local_event"], "interaction": peer["interaction"], "timing": peer["timing"],
            "request_hash": request_hash, "checkpoint_unchanged": True, "prior_checkpoint_mirror": mirror,
            **({"cabinet_doors": doors} if cabinet else {})}


async def host(shared, fixture, engine, host, identity, character, pawn, checkpoint, *, crate=CRATE, name="crate"):
    stem = f"stock-{name}"
    failure = None
    try:
        if crate == CRATE and name == "crate":
            command = engine.bridge.local_bridge.command
            reports = []
            recoveries = []
            adopt = native_crate_outcome.ADOPT.encode("ascii")
            recover = native_crate_outcome.RECOVER.encode("ascii")

            async def interrupt_adoption(payload, timeout, **options):
                fields = payload.rstrip(b"\n").split(b"\t")
                if len(fields) >= 6 and fields[1] == adopt and fields[3].decode("utf8") == crate:
                    reports.append(fields)
                    if len(reports) == 1:
                        raise LocalCommandNotSubmitted("crate adoption fixture held the native command lane")
                    reply = await command(payload, timeout, **options)
                    assert reply.endswith("\taccepted\tadopted\n"), reply
                    raise LocalCommandReplyUnavailable("crate adoption fixture withheld the committed reply")
                if len(fields) == 6 and fields[1] == recover and fields[3].decode("utf8") == crate:
                    recoveries.append(fields)
                    stale = [b"9" * 32, *fields[1:]]
                    reply = await command(b"\t".join(stale) + b"\n", timeout)
                    assert reply.endswith("\terror\tnative_loot_outcome_receipt_unavailable\n"), reply
                return await command(payload, timeout, **options)

            with patch.object(engine.bridge.local_bridge, "command", interrupt_adoption):
                proof = await host_open(shared, fixture, engine, host, identity, character, pawn, checkpoint, crate, stem)
            assert len(reports) == 2 and reports[0][2:4] == reports[1][2:4] and reports[0][5:] == reports[1][5:], reports
            assert recoveries == [[reports[1][0], recover, *reports[1][2:6]]], recoveries
            assert not host.stopping and not host.native_checkpoint_unsafe
            proof["busy_adoption_retried"] = True
            proof["committed_adoption_receipt_recovered"] = True
        else:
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
    cabinet = roll["crate"].startswith(RUNTIME_SMALL_CABINET)
    item = min(roll["items"], key=lambda candidate: (candidate["class_path"] in native_loot.CASH_RANGES,
                                                     -candidate["transform"]["position"][2] if cabinet else 0))
    return item, native_world_loot.crate_identity(roll["id"], item["guid"])


async def press_projected_crate_pickup(shared, fixture, identity, actor, stem, *, allow_nearby):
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

        for side in ((None, 1, 3) if allow_nearby else ()):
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
        raise AssertionError(f"The exact projected crate item could not be reached by stock input: {attempts!r}")
    finally:
        runtime.write_json(shared / f"a-{stem}-pickup-input.json", {
            **identity, "actor": actor, "attempts": attempts,
        })


async def guest_claim(shared, fixture, client, identity, *, stem="stock-crate", roll=None, pre_hide_focus=None):
    if roll is None:
        roll = runtime.read_json(shared / "a-stock-crate-adopted.json")["roll"]
    crate = roll["crate"]
    area = roll["map"]
    item, projected = select_claim(roll)
    original = fingerprint(client.bridge.process.profile)
    scope = (identity["session"], identity["visit"], area, identity["pawn"])
    seat = ("connected", area, identity["pawn"])

    def current_scope():
        return (client.stock_interaction_scope() == scope and client.last_game.get("save_scope") == identity["scope"]
                and client.world_loot.seat == seat)

    replica = await wait_for(lambda: client.last_game.get(native_world_loot.KEY, {}).get(projected),
                             "the actual guest stock crate item", timeout=12)
    projection_epoch = client.world_loot.epoch
    assert current_scope() and party.REQUEST_ID.fullmatch(projection_epoch or ""), (scope, projection_epoch)
    assert (replica["map"], replica["epoch"], replica["pawn"], replica["class_path"], replica["id"]) == (
        area, projection_epoch, identity["pawn"], item["class_path"], projected), replica
    def retired():
        assert current_scope() and client.world_loot.epoch == projection_epoch, (scope, projection_epoch)
        current = client.gameplay.get(native_loot.STATE_KEY, {}).get(crate, {})
        if projected not in client.last_game.get(native_world_loot.KEY, {}) and any(
                row["guid"] == item["guid"] and row.get("claimed_by") == identity["character"]
                for row in current.get("items", ())):
            return True
        return None

    async with sample_guest_ticks(fixture, area) as sample:
        if pre_hide_focus:
            pressed = await streamed_runtime_pickup_focus(
                shared, fixture, client, identity, roll, "after-show", before=pre_hide_focus, stem=stem)
            assert pressed, f"The restored container item did not receive stock Interact from {pre_hide_focus!r}"
            requested, input_source = pressed["requested_unix"], "interact"
        elif native_loot.runtime_crate(crate) or stem == "timed-crate-replenished":
            requested, input_source = await press_projected_crate_pickup(
                shared, fixture, identity, replica["actor"], stem, allow_nearby=True)
        else:
            requested = time.time()
            pressed = await fixture.action(13, replica["actor"])
            if pressed in CABINET_APPROACH_REFUSED:
                requested, input_source = await press_projected_crate_pickup(
                    shared, fixture, identity, replica["actor"], stem, allow_nearby=False)
            else:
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

    recovered = False
    if stem in {"stock-crate", "timed-crate-replenished"}:
        command = engine.bridge.local_bridge.command
        applied, reads = [], []
        apply_action, read_action = (action.encode("ascii") for action in (native_loot.CLAIM, native_loot.CLAIM_RECOVER))

        async def lose_pickup_reply(payload, timeout, **options):
            fields = payload.rstrip(b"\n").split(b"\t")
            if (len(fields) == 11 and fields[1] in (apply_action, read_action)
                    and fields[3:5] == [crate.encode("utf8"), item["guid"].encode("ascii")]):
                if fields[1] == apply_action:
                    reply = await command(payload, timeout, **options)
                    assert reply.startswith(native_loot.CLAIM_REPLY_HEADER), reply
                    applied.append((fields, reply))
                    raise LocalCommandReplyUnavailable("crate pickup fixture withheld the committed reply")
                reads.append(fields)
                wrong = fields.copy()
                wrong[4] = b"9" * 32
                refused = await command(b"\t".join(wrong) + b"\n", timeout)
                assert refused == "native-loot-claim-receipt-unavailable\n", refused
                reply = await command(payload, timeout, **options)
                assert len(applied) == 1 and reply == applied[0][1]
                return reply
            return await command(payload, timeout, **options)

        with patch.object(engine.bridge.local_bridge, "command", lose_pickup_reply):
            claim = await wait_for(accepted, "one authenticated guest stock pickup", timeout=19)
        assert len(applied) == 1 and reads == [[applied[0][0][0], read_action, *applied[0][0][2:]]]
        assert not host.stopping and not host.native_checkpoint_unsafe
        recovered = True
    else:
        claim = await wait_for(accepted, "one authenticated guest stock pickup", timeout=19)
    receipt, = [row for row in host.party["receipts"][character] if row["id"] == claim["operation_id"]]
    assert receipt["result"]["native_loot_crate"] == crate and receipt["result"]["native_loot_claim"]["guid"] == item["guid"]
    request = [native_loot.CLAIM, item["guid"], crate]
    expected = [request + [reference, identity["visit"]] for reference in (f"item:{projected}", roll["id"])]
    if stem != "timed-crate-replenished":
        expected.append(request)
    assert receipt["request"] in expected, (receipt["request"], expected)
    assert any(row["guid"] == item["guid"] and row.get("claimed_by") == character
               for row in host.party[native_loot.STATE_KEY][crate]["items"])
    proof = {"claim": claim, "identity": projected}
    if not claim.get("wallet_credit"):
        guid = claim.get("inventory_guid", item["guid"])
        body = await engine.bridge.capture_guest_inventory(host.control.generation, host.zone_epoch, roll["map"],
                                                           character, pawn)
        rows = [line.split(b"\t", 5) for line in body.splitlines() if line.startswith(b"item\tbackpack\t")]
        row, = [row for row in rows if row[3] == guid.encode("ascii") and row[4] == item["class_path"].encode("ascii")]
        proof.update(inventory_guid=guid, inventory_sha256=sha256(row[5]).hexdigest())
    runtime.write_json(shared / f"b-{stem}-claim-accepted.json", {**identity, **proof})
    peer = await wait_message(shared, f"a-{stem}-claim-applied.json", identity, timeout=15)
    assert peer["retired"] and peer.get("inventory_sha256") == proof.get("inventory_sha256")
    assert (peer["crate"], peer["claim_operation"]) == (crate, claim["operation_id"]), peer
    if crate == OBSERVATORY_CABINET and not claim.get("wallet_credit"):
        actor = next(row for row in host.last_game["pawns"].values() if row["name"] == pawn)
        listener = host.last_game["pawns"]["local"]
        distance = math.dist(actor["location"], listener["location"])
        assert distance <= 450., ("The host needs to be beside the guest for the pickup cue", distance)

        def host_pickup_sound():
            played = [row for row in worker_events(host.control) if row.get("event") == "native_pickup_sound_played"
                      and row.get("operation_id") == claim["operation_id"] and row.get("map") == OBSERVATORY]
            assert len(played) <= 1, played
            return played[0] if played else None

        proof["host_pickup_sound"] = await wait_for(host_pickup_sound, "the exact spatial pickup cue on the host", timeout=4)
        proof["listener_distance_cm"] = distance
    assert checkpoint(engine)["revision"] == initial_revision
    assert fingerprint(engine.profile, engine.session_directory) == original
    evidence = {**identity, **proof, "guest": peer, "pid": engine.pid, "checkpoint_unchanged": True, "verified": True,
                "committed_claim_receipt_recovered": recovered}
    runtime.write_json(shared / (CLAIM_COMPLETE if stem == "stock-crate" else f"b-{stem}-claim-proof.json"), evidence)
    return evidence


async def wait_streamed_runtime_loot(shared, fixture, client, identity, crate, level, roll, stem):
    expected = {native_world_loot.crate_identity(roll["id"], item["guid"]): item["guid"] for item in roll["items"]}
    observed_states = set()

    def visible_again():
        game = client.last_game
        crate_row = game.get("native_loot_crates", {}).get(crate, {})
        state = crate_row.get("state", "absent")
        observed_states.add(state)
        return state == "exhausted" and expected.keys() <= game.get(native_world_loot.KEY, {}).keys()

    try:
        await wait_for(visible_again, "the same native stream crate and loot after show", timeout=12)
    except AssertionError as error:
        game = client.last_game
        crate_rows = game.get("native_loot_crates", {})
        pickup_rows = game.get(native_world_loot.KEY, {})
        position = game.get("pawns", {}).get("local", {}).get("location")
        witness = {**identity, "crate": crate, "level": level, "observed_scope": client.stock_interaction_scope(),
                   "bridge_sequence": game.get("sequence"), "position": position,
                   "crate_row": crate_rows.get(crate), "observed_crate_states": sorted(observed_states),
                   "other_level_crates": [name for name in crate_rows if name != crate and name.partition("|")[2] == level][:4],
                   "roll_id": client.gameplay.get(native_loot.STATE_KEY, {}).get(crate, {}).get("id"),
                   "expected_pickups": expected, "visible_pickups": {
                       guid: {"id": item, "actor": pickup_rows[item].get("actor")}
                       for item, guid in expected.items() if item in pickup_rows}}
        path = shared / f"a-{stem}-post-show-timeout.json"
        try:
            async with asyncio.timeout(2):
                raw = await fixture.action(197, f"stream-observe|{crate}")
            witness["native_observation"] = raw.decode("ascii", errors="backslashreplace").splitlines()
        except (AssertionError, RuntimeError, TimeoutError, ValueError) as reason:
            witness["native_observation_error"] = str(reason)
        finally:
            runtime.write_json(path, witness)
        error.add_note(f"Post-show observations: {path.name}")
        raise


async def streamed_runtime_pickup_focus(shared, fixture, client, identity, roll, phase, before=None,
                                        *, stem="stock-streamed-runtime-crate", opening=None):
    item, projected = select_claim(roll)
    if before and "opening" in before:
        assert (before["guid"], before["projection"]) == (item["guid"], projected), before
        opening = before["opening"]
    cabinet = roll["crate"].startswith(RUNTIME_SMALL_CABINET)
    assert (opening is not None) == cabinet, (roll["crate"], opening)
    scope = (identity["session"], identity["visit"], identity["map"], identity["pawn"])
    projection_epoch = client.world_loot.epoch

    def current_projection():
        game = client.last_game
        observed = client.stock_interaction_scope(), game.get("save_scope"), client.world_loot.epoch
        assert observed == (scope, identity["scope"], projection_epoch), observed
        replica = game.get(native_world_loot.KEY, {}).get(projected)
        if replica is not None:
            assert (replica["id"], replica["class_path"], replica["pawn"], replica["map"], replica["epoch"]) == (
                projected, item["class_path"], identity["pawn"], identity["map"], projection_epoch), replica
        return replica

    replica = await wait_for(current_projection, "the exact streamed crate projection for stock focus", timeout=2)
    actor = replica["actor"]
    if cabinet:
        candidates = (None,)
    elif before:
        candidates = (before["side"],)
    else:
        birth = await wait_message(shared, f"b-{stem}-born.json", identity)
        assert birth["crate"] == roll["crate"], birth
        crate = birth["spawned_position"]
        position, rotation = item["transform"]["position"], item["transform"]["rotation"]
        dx, dy = position[0] - crate[0], position[1] - crate[1]
        # The roll can land against the toolbox. Try the side away from the box first.
        angles = (0, 45, -45, 90, -90, 135, -135, 180)
        bearings = tuple(math.radians(rotation[1] + angle) for angle in angles)
        candidates = sorted(range(len(angles)), key=lambda side:
                            -(dx * math.cos(bearings[side]) + dy * math.sin(bearings[side])))
    action = "pickup-press" if before else "pickup-check"
    accepted = PRESSED.decode("ascii") if before else "stock_focus_matched"
    attempts = []
    selected = None
    clock = asyncio.get_running_loop().time
    deadline = clock() + (2. if cabinet else 1.2)
    try:
        for side in candidates:
            verb = f"cabinet-{action}" if cabinet else f"{action}-{side}"
            while True:
                # Primary status rows omit loot projections. Native action 197 still validates the actual actor.
                if current := current_projection():
                    actor = current["actor"]
                requested = time.time()
                raw = (await fixture.action(197, f"{verb}|{actor}")).decode("ascii", errors="backslashreplace")
                observation = {"side": side, "input": verb, "actor": actor, "readback": raw,
                               "requested_unix": requested}
                attempts.append(observation)
                if raw == "runtime_crate_fixture_pickup_projection_unavailable" or (cabinet and (
                    raw == "runtime_crate_fixture_cabinet_pickup_owner_waiting"
                    or raw.startswith("runtime_crate_fixture_cabinet_pickup_stance_waiting\t")
                )):
                    if clock() >= deadline:
                        break
                    await asyncio.sleep(.08)
                    continue
                if raw.startswith("crate_fixture_stock_approach_not_found:"):
                    assert not cabinet, raw
                    break
                fields = raw.split("\t")
                expected = (6, "runtime-crate-cabinet-pickup-focus") if cabinet else (5, "runtime-crate-pickup-focus")
                assert (len(fields), fields[0]) == expected, raw
                _, result, hit, *positions = fields
                approach, target, *eye = (tuple(map(float, value.split(","))) for value in positions)
                assert all(len(point) == 3 and all(map(math.isfinite, point)) for point in (approach, target)), raw
                observation.update(approach=approach, target=target, focus=hit)
                if cabinet:
                    assert len(eye[0]) == 3 and all(map(math.isfinite, eye[0])), raw
                    assert math.dist(opening["position"], approach) <= CABINET_PICKUP_STANCE_TOLERANCE, (opening, observation)
                    assert math.dist(opening["eye"], eye[0]) <= CABINET_PICKUP_STANCE_TOLERANCE, (opening, observation)
                    observation.update(eye=eye[0], opening=opening, guid=item["guid"], projection=projected)
                if before:
                    if not cabinet:
                        assert math.dist(before["approach"], approach) <= 3., (before, observation)
                    assert math.dist(before["target"], target) <= .5, (before, observation)
                if result == accepted:
                    assert hit == actor.rsplit(".", 1)[-1] + ".Box", (actor, raw)
                    selected = observation
                    break
                assert (result.encode("ascii") in CABINET_APPROACH_REFUSED
                        or (cabinet and result in CABINET_PICKUP_RETRY)), raw
                if not (before or cabinet) or clock() >= deadline:
                    break
                # Reuse the collision-checked stance while the stock lid opens. The host can
                # restore its staged guest position between samples.
                await asyncio.sleep(.08)
            if selected:
                break
    finally:
        witness = {
            **identity, "actor": actor, "crate": roll["crate"], "guid": item["guid"], "projection": projected,
            "attempts": attempts, "selected": selected,
        }
        try:
            if phase == "after-show" and (client.stock_interaction_scope(), client.last_game.get("save_scope"),
                                          client.world_loot.epoch) == (scope, identity["scope"], projection_epoch):
                async with asyncio.timeout(.75):
                    raw = await fixture.action(197, f"stream-observe|{roll['crate']}")
                    witness["native_observation"] = raw.decode("ascii", errors="backslashreplace").splitlines()
        except (AssertionError, RuntimeError, TimeoutError, ValueError) as error:
            witness["native_observation_error"] = str(error)
        finally:
            runtime.write_json(shared / f"a-{stem}-focus-{phase}.json", witness)
    return selected


def runtime_case(level, cabinet):
    if cabinet:
        assert level
        return "stock-streamed-runtime-small-cabinet", RUNTIME_SMALL_CABINET
    return ("stock-streamed-runtime-crate" if level else "stock-runtime-crate"), RUNTIME_TOOLBOX


async def stock_small_cabinet_roll_setup(shared, fixture, identity, crate, stem, side):
    raw = (await fixture.action(197, f"cabinet-roll-setup|{crate}")).decode("ascii", errors="backslashreplace")
    receipt = shared / f"{side}-{stem}-roll-setup.json"
    runtime.write_json(receipt, {**identity, "crate": crate, "raw": raw})
    fields = raw.split("\t")
    assert len(fields) == 10 and fields[0] == "runtime-crate-cabinet-roll-setup", raw
    _, seat, item, weight, item_expected, previous, expected, before, rows, signature = fields
    weight, previous, expected = map(float, (weight, previous, expected))
    item_expected, before, rows = map(int, (item_expected, before, rows))
    assert (seat, item, item_expected) == (("guest" if side == "a" else "host"), CABINET_ROLL_ITEM, 27), raw
    assert math.isfinite(weight) and 0. < weight <= 1024. and 2 <= before <= 128, raw
    assert math.isfinite(previous) and 0. < previous < CABINET_ROLL_EXPECTED_VALUE, raw
    assert (expected, rows) == ((CABINET_ROLL_EXPECTED_VALUE, 1) if side == "a" else (previous, before)), raw
    assert re.fullmatch(r"[0-9a-f]{16}", signature), raw
    setup = {"crate": crate, "seat": seat, "item_class": item, "weight": weight, "item_expected_value": item_expected,
             "spawner_expected_value_before": previous, "spawner_expected_value": expected,
             "table_rows_before": before, "table_rows": rows, "table_preimage": signature}
    runtime.write_json(receipt, {**identity, "raw": raw, "fixture_roll_setup": setup})
    return setup


async def stock_small_cabinet_pose(fixture, crate):
    action, target = (9, "cabinet-doors") if crate in (OBSERVATORY_CABINET, LAB_CABINET) else (197, f"cabinet-doors|{crate}")
    raw = (await fixture.action(action, target)).decode("ascii", errors="backslashreplace")
    fields = raw.split("\t")
    assert len(fields) == 5 and fields[0] == "runtime-crate-cabinet-doors", raw
    left_pos, left_rotation, right_pos, right_rotation = [list(map(float, row.split(","))) for row in fields[1:]]
    assert all(len(row) == 3 and all(map(math.isfinite, row))
               for row in (left_pos, left_rotation, right_pos, right_rotation)), raw
    return {"left": {"position": left_pos, "rotation": left_rotation},
            "right": {"position": right_pos, "rotation": right_rotation}}


def small_cabinet_doors_open(doors):
    return all(math.dist(doors[door]["position"], location) <= .5
               and all(abs(math.remainder(observed - expected, 360)) <= 1.5
                       for observed, expected in zip(doors[door]["rotation"], rotation, strict=True))
               for door, location, rotation in (("left", (-49, 23, 68), (0, 95, 0)),
                                                ("right", (49, 23, 68), (0, -95, 0))))


async def wait_for_small_cabinet_doors(fixture, crate):
    pose = None
    try:
        async with asyncio.timeout(3):
            while True:
                pose = await stock_small_cabinet_pose(fixture, crate)
                if small_cabinet_doors_open(pose):
                    return pose
                await asyncio.sleep(.08)
    except TimeoutError as error:
        raise AssertionError(f"The two stock cabinet doors did not reach their open poses: {pose!r}") from error


def cabinet_position(fields):
    assert len(fields) == 3, fields
    position = list(map(float, fields))
    assert all(map(math.isfinite, position)), fields
    return position


async def cabinet_stage(shared, fixture, identity, pawn, stem, stance):
    raw = (await fixture.action(197, f"cabinet-stage|{stance}|{pawn}")).decode("ascii", errors="backslashreplace")
    row = {**identity, "stance": stance, "front_angle": CABINET_STANCE_ANGLES[stance], "raw": raw}
    tag, *position = raw.split("\t")
    if tag == "runtime-crate-staged":
        row["position"] = cabinet_position(position)
    runtime.write_json(shared / f"b-{stem}-stage-{stance}.json", row)
    assert "position" in row or raw.startswith("crate_fixture_stock_approach_not_found:"), row
    return row


async def cabinet_press(shared, fixture, identity, crate, stem, stage):
    attempts = []
    row = {**identity, "stance": stage["stance"], "front_angle": stage["front_angle"], "attempts": attempts}
    for _ in range(6):
        raw = await fixture.action(197, f"cabinet-press|{crate}")
        fields = raw.decode("ascii", errors="backslashreplace").split("\t")
        witness = {"raw": fields}
        attempts.append(witness)
        runtime.write_json(shared / f"a-{stem}-press-{stage['stance']}-observed.json", row)
        if fields[0] == "runtime-crate-cabinet-press":
            assert len(fields) == 16, raw
            witness.update(observed_actor=fields[2], observed_component=fields[3],
                           position=cabinet_position(fields[4:7]), facing=cabinet_position(fields[7:10]),
                           eye=cabinet_position(fields[10:13]), target=cabinet_position(fields[13:16]))
            assert math.dist(witness["position"], stage["position"]) <= CABINET_PICKUP_STANCE_TOLERANCE, (stage, row)
            result = fields[1].encode("ascii")
        else:
            result = raw
        if result == PRESSED or result in CABINET_APPROACH_REFUSED or result not in RETRY:
            break
        await asyncio.sleep(.1)
    row["result"] = result.decode("ascii", errors="backslashreplace")
    if result == PRESSED:
        assert re.search(r"[.:]Box$", witness["observed_component"]), row
    runtime.write_json(shared / f"a-{stem}-press-{stage['stance']}.json", row)
    # An exact-press ambiguity or ownership change may have dispatched; never choose another angle in that case.
    assert result == PRESSED or result in RETRY, row
    return result, witness if result == PRESSED else None


async def cabinet_ground(fixture, identity, *, host_pawn=None, client=None, original=None):
    expected = host_pawn or identity["pawn"]
    scope = identity["session"], identity["visit"], identity["map"], identity["pawn"]
    raw = "out-of-scope"
    try:
        async with asyncio.timeout(7):
            while True:
                if client is None or client.stock_interaction_scope() == scope:
                    raw = (await fixture.action(197, f"cabinet-ground|{host_pawn or 'local'}")).decode(
                        "ascii", errors="backslashreplace")
                    tag, *fields = raw.split("\t")
                    if tag == "runtime-crate-cabinet-ground":
                        name, mode, *xyz = fields
                        assert (name, mode) in ((expected, "1"), (expected, "2")), raw
                        position = cabinet_position(xyz)
                        if original is None or math.dist(position, original) < CABINET_GROUND_TOLERANCE:
                            return {"observed_pawn": name, "movement_mode": int(mode), "position": position}
                    elif raw != "runtime_crate_fixture_cabinet_waiting_ground":
                        raise AssertionError(raw)
                await asyncio.sleep(.1)
    except TimeoutError as error:
        raise AssertionError(f"Cabinet ground did not settle for {expected} at {original}: {raw}") from error


async def cabinet_ground_before(shared, fixture, identity, side, *, host_pawn=None, client=None):
    path = f"{side}-{CABINET_GROUND_STEM}-before.json"
    if host_pawn is None:
        # The preceding fixture restores the server pawn before its location
        # reaches the owning client. Capture the guest's baseline at that pose.
        peer = await wait_message(shared, f"b-{CABINET_GROUND_STEM}-before.json", identity)
        before = await cabinet_ground(fixture, identity, client=client, original=peer["position"])
        runtime.write_json(shared / path, {**identity, **before})
        return before

    before = await cabinet_ground(fixture, identity, host_pawn=host_pawn, client=client)
    runtime.write_json(shared / path, {**identity, **before})
    peer = await wait_message(shared, f"a-{CABINET_GROUND_STEM}-before.json", identity)
    assert math.dist(before["position"], peer["position"]) < CABINET_GROUND_TOLERANCE, (before, peer)
    return before


async def cabinet_ground_after(shared, fixture, identity, side, before, *, host_pawn=None, client=None):
    row = {**identity, "before": before, "verified": False}
    path = shared / f"{side}-{CABINET_GROUND_STEM}-after.json"
    try:
        if host_pawn:
            try:
                destroyed = await fixture.action(197, "destroy")
                row["destroy"] = destroyed.decode("ascii", errors="backslashreplace")
                assert destroyed in (b"runtime-crate-destroyed", b"runtime-crate-already-absent"), row
            finally:
                restored = await fixture.action(197, f"restore-cabinet|{host_pawn}")
                row["restore"] = restored.decode("ascii", errors="backslashreplace")
                assert restored == b"runtime-crate-not-staged" or restored.startswith(b"runtime-crate-restored\t"), row
        else:
            # Host emits its local witness after publishing a stock correction to this exact autonomous pawn.
            peer = await wait_message(shared, f"b-{CABINET_GROUND_STEM}-after.json", identity, timeout=13)
            assert peer["verified"], peer
        after = await cabinet_ground(fixture, identity, host_pawn=host_pawn, client=client, original=before["position"])
        if not host_pawn:
            assert math.dist(peer["after"]["position"], after["position"]) < CABINET_GROUND_TOLERANCE, (after, peer)
        row.update(after=after, verified=True)
    except BaseException as error:
        row.update(error=repr(error), traceback="".join(traceback.format_exception(error))[-4000:])
        raise
    finally:
        runtime.write_json(path, row)
    if host_pawn:
        peer = await wait_message(shared, f"a-{CABINET_GROUND_STEM}-after.json", identity, timeout=12)
        assert peer["verified"] and math.dist(peer["after"]["position"], row["after"]["position"]) < (
            CABINET_GROUND_TOLERANCE), (row, peer)


async def require_cabinet_ground(shared, identity):
    try:
        before = runtime.read_json(shared / f"b-{CABINET_GROUND_STEM}-armed.json", limit=16_384)
    except FileNotFoundError:
        return
    if any(before.get(key) != identity[key] for key in ("session", "visit", "map")):
        return
    host = await wait_message(shared, f"b-{CABINET_GROUND_STEM}-after.json", identity, timeout=2)
    assert host["verified"], host
    guest = await wait_message(shared, f"a-{CABINET_GROUND_STEM}-after.json", identity, timeout=2)
    assert guest["verified"], guest
    assert math.dist(host["after"]["position"], guest["after"]["position"]) < CABINET_GROUND_TOLERANCE, (host, guest)


async def guest_runtime(shared, fixture, client, identity, *, stream=None, level=None, cabinet=False):
    stem, crate_prefix = runtime_case(level, cabinet)
    area = identity["map"]
    initial = fingerprint(client.bridge.process.profile)
    if cabinet:
        await stream.request_level("show", b"streamed-door-show-queued")
        visible = await stream.visible_actor()
        assert visible.split(" ", 1)[1].rsplit(".", 1)[0] == level, visible
    staged = await wait_message(shared, f"b-{stem}-born.json", identity, timeout=10)
    crate = staged["crate"]
    assert crate.startswith(crate_prefix) and native_loot.crate_area(crate) == area, crate
    assert crate.partition("|")[2] == (level or ""), crate
    if stream:
        nearby = await wait_message(shared, f"b-{stem}-relevant.json", identity)
        await await_stock_guest_prop_approach(client, nearby["position"], identity=identity, tolerance=35,
                                              label="the guest entering stock streamed-crate relevance")
    await wait_for(lambda: client.last_game.get("native_loot_crates", {}).get(crate, {}).get("state") == "ready",
                   "the exact native runtime crate owner reference", timeout=8)
    observed = await fixture.action(197, f"observe|{crate}")
    assert observed == b"runtime-crate-ready", observed
    doors = {}
    if cabinet:
        setup = await stock_small_cabinet_roll_setup(shared, fixture, identity, crate, stem, "a")
        doors["closed"] = await stock_small_cabinet_pose(fixture, crate)
        assert not small_cabinet_doors_open(doors["closed"]), doors
    runtime.write_json(shared / f"a-{stem}-ready.json", {
        **identity, "crate": crate, **({"fixture_roll_setup": setup} if cabinet else {}),
    })
    if cabinet:
        agreed = await wait_message(shared, f"b-{stem}-roll-setup-agreed.json", identity)
        assert agreed["fixture_roll_setup"] == setup, agreed
    native_action = client.gameplay_action
    request = None

    async def observe_report(action, operation, target, *args, **kwargs):
        nonlocal request
        if action == native_crate_outcome.REPORT and json.loads(target).get("crate") == crate:
            assert request in (None, (action, operation, target)), operation
            request = action, operation, target
        return await native_action(action, operation, target, *args, **kwargs)

    with patch.object(client, "gameplay_action", observe_report):
        sides = range(nearby["stance"], len(CABINET_STANCE_ANGLES)) if cabinet else (1, 2)
        for side in sides:
            stage = await wait_message(shared, f"b-{stem}-stage-{side}.json", identity)
            if cabinet and "position" not in stage:
                assert stage["raw"].startswith("crate_fixture_stock_approach_not_found:"), stage
                continue
            await await_stock_guest_prop_approach(client, stage["position"], identity=identity,
                                                  tolerance=CABINET_PICKUP_STANCE_TOLERANCE if cabinet else 35.,
                                                  label="the exact runtime crate approach")
            if cabinet:
                pressed, opening = await cabinet_press(shared, fixture, identity, crate, stem, stage)
                if pressed == PRESSED:
                    break
                continue
            for _ in range(12):
                pressed = await fixture.action(197, f"press|{crate}")
                if pressed not in RETRY:
                    break
                await asyncio.sleep(.1)
            assert pressed == PRESSED or pressed in RETRY, pressed
            runtime.write_json(shared / f"a-{stem}-press-{side}.json",
                               {**identity, "result": pressed.decode("ascii")})
            if pressed == PRESSED:
                break
        assert pressed == PRESSED, pressed
        settled = await wait_message(shared, f"b-{stem}-adopted.json", identity)
    roll = settled["roll"]
    check_roll(roll, identity["character"], area, crate)
    if cabinet:
        assert all(item["class_path"] == setup["item_class"] for item in roll["items"]), roll
    assert request is not None and request[1] == roll["id"], (request, roll)
    await wait_for(lambda: client.gameplay.get(native_loot.STATE_KEY, {}).get(crate) == roll,
                   "the shared native runtime crate roll", timeout=8)
    observed = await fixture.action(197, f"observe|{crate}")
    assert observed == b"runtime-crate-exhausted", observed
    projected = {native_world_loot.crate_identity(roll["id"], item["guid"]) for item in roll["items"]}
    await wait_for(lambda: projected <= client.last_game.get(native_world_loot.KEY, {}).keys(),
                   "the exact runtime crate item projections", timeout=8)
    runtime.write_json(shared / f"a-{stem}-adopted.json", {**identity, "roll": roll, "projected": sorted(projected)})
    focus_before = None
    if stream:
        if cabinet:
            doors["open"] = await wait_for_small_cabinet_doors(fixture, crate)
        focus_before = await streamed_runtime_pickup_focus(
            shared, fixture, client, identity, roll, "before-hide", stem=stem, opening=opening if cabinet else None)
        assert focus_before, f"The {stem} item had no exact stock pickup focus before hiding the level"
        away = await wait_message(shared, f"b-{stem}-hide-ready.json", identity)
        await await_stock_guest_prop_approach(client, away["position"], identity=identity, tolerance=35,
                                              label="a safe pose outside the streamed crate level")
        await stream.request_level("hide", b"streamed-door-hide-queued")
        await stream.wait_level(b"streamed-door-hidden")
        await wait_for(lambda: crate not in client.last_game.get("native_loot_crates", {}) and
                       not projected.intersection(client.last_game.get(native_world_loot.KEY, {})),
                       "the hidden stream's native crate and item projections", timeout=8)
        assert client.gameplay.get(native_loot.STATE_KEY, {}).get(crate) == roll, crate
        runtime.write_json(shared / f"a-{stem}-hidden.json", {**identity, "crate": crate})
        await stream.request_level("show", b"streamed-door-show-queued")
        await stream.visible_actor()
        runtime.write_json(shared / f"a-{stem}-visible.json", {**identity, "level": level})
        stage = await wait_message(shared, f"b-{stem}-claim-stage.json", identity)
        if cabinet:
            assert math.dist(stage["position"], opening["position"]) <= CABINET_PICKUP_STANCE_TOLERANCE, stage
        await await_stock_guest_prop_approach(client, opening["position"] if cabinet else stage["position"],
                                              identity=identity, tolerance=CABINET_PICKUP_STANCE_TOLERANCE if cabinet else 35.,
                                              label="the same streamed crate pickup approach")
        await wait_streamed_runtime_loot(shared, fixture, client, identity, crate, level, roll, stem)
        if cabinet:
            doors["restored"] = await wait_for_small_cabinet_doors(fixture, crate)
        runtime.write_json(shared / f"a-{stem}-shown.json", {**identity, "crate": crate, "roll": roll})
    claim = await guest_claim(shared, fixture, client, identity, stem=stem, roll=roll, pre_hide_focus=focus_before)
    await wait_message(shared, f"b-{stem}-retired.json", identity)
    await wait_for(lambda: crate not in client.last_game.get("native_loot_crates", {})
                   and crate not in client.gameplay.get(native_loot.STATE_KEY, {})
                   and not projected.intersection(client.last_game.get(native_world_loot.KEY, {})),
                   "retirement of the exact owner and its runtime loot", timeout=8)
    try:
        await native_action(*request)
    except ValueError as refused:
        assert str(refused) == "native_loot_runtime_crate_ended", refused
    else:
        raise AssertionError("A retired runtime crate accepted another report")
    assert fingerprint(client.bridge.process.profile) == initial
    inventory = {}
    if cabinet:
        assert claim["input_source"] == "interact" and native_loot.valid_guid(claim["applied"]["guid"]), claim
        inventory = {"inventory_guid": claim["applied"]["guid"], "inventory_sha256": claim["inventory_sha256"]}
    runtime.write_json(shared / f"a-{stem}-proof.json", {
        **identity, "verified": True, "roll": roll, "projected": sorted(projected), "stale_report_refused": True,
        "claim_operation": claim["claim_operation"], "pid": client.bridge.process.pid, "pickup_input": claim["input_source"],
        **({"same_roll_after_hide": True, "level": level} if stream else {}),
        **({"doors": doors, "fixture_roll_setup": setup, **inventory} if cabinet else {}),
    })


async def runtime_crate_stage(fixture, pawn, verb="stage"):
    raw = (await fixture.action(197, f"{verb}|{pawn}")).decode("ascii", errors="backslashreplace")
    tag, *xyz = raw.split("\t")
    assert tag == ("runtime-crate-restored" if verb == "restore-stream" else "runtime-crate-staged") and len(xyz) == 3, raw
    position = list(map(float, xyz))
    assert all(map(math.isfinite, position)), raw
    return position


async def host_runtime(shared, fixture, engine, worker, identity, character, pawn, checkpoint, *, level=None, cabinet=False):
    stem, crate_prefix = runtime_case(level, cabinet)
    area = identity["map"]
    initial = fingerprint(engine.profile, engine.session_directory)
    revision = checkpoint(engine)["revision"]
    spawn = "spawn|stream-small-cabinet" if cabinet else "spawn|stream" if level else "spawn"
    spawned = (await fixture.action(197, spawn)).decode("ascii", errors="backslashreplace")
    runtime.write_json(shared / f"b-{stem}-spawn.json", {**identity, "result": spawned})
    assert spawned.startswith("runtime-crate-spawned\t"), spawned
    try:
        _, spawned_actor, *xyz = spawned.split("\t")
        prefix = f"{level}." if level else f"{area}."
        assert spawned_actor.startswith(f"{crate_prefix.split()[0]} {prefix}") and len(xyz) == 3, spawned
        spawned_position = list(map(float, xyz))
        assert all(map(math.isfinite, spawned_position)), spawned
        observations = {}
        try:
            async with asyncio.timeout(8):
                crate = None
                while crate is None:
                    for name in worker.last_game.get("native_loot_crates", {}):
                        if (not name.startswith(crate_prefix) or native_loot.crate_area(name) != area
                                or name.partition("|")[2] != (level or "")):
                            continue
                        result = await fixture.action(197, f"identify|{name}")
                        observations[name] = result.decode("ascii", errors="backslashreplace")
                        if result == b"runtime-crate-identified":
                            crate = name
                            break
                    if crate is None:
                        await asyncio.sleep(.07)
        except TimeoutError as error:
            error.add_note(f"Runtime container {spawned_actor} never bound to its native owner reference: {observations!r}")
            raise
        assert crate not in worker.party.get(native_loot.STATE_KEY, {}), crate
        doors = {}
        if cabinet:
            setup = await stock_small_cabinet_roll_setup(shared, fixture, identity, crate, stem, "b")
            doors["closed"] = await stock_small_cabinet_pose(fixture, crate)
            assert not small_cabinet_doors_open(doors["closed"]), doors
        runtime.write_json(shared / f"b-{stem}-born.json", {
            **identity, "crate": crate, "spawned_actor": spawned_actor, "spawned_position": spawned_position,
        })
        if level:
            # The streamed Dock is beyond the owner's stock net cull distance from the Crossroads arrival.
            if cabinet:
                for first_stance in range(len(CABINET_STANCE_ANGLES)):
                    first_stage = await cabinet_stage(shared, fixture, identity, pawn, stem, first_stance)
                    if "position" in first_stage:
                        break
                assert "position" in first_stage, first_stage
                runtime.write_json(shared / f"b-{stem}-relevant.json", first_stage)
            else:
                position = await runtime_crate_stage(fixture, pawn)
                runtime.write_json(shared / f"b-{stem}-relevant.json", {**identity, "position": position})
        ready = await wait_message(shared, f"a-{stem}-ready.json", identity)
        assert ready["crate"] == crate, ready
        if cabinet:
            guest_setup = ready["fixture_roll_setup"]
            assert all(guest_setup[key] == setup[key] for key in CABINET_ROLL_PREIMAGE), (guest_setup, setup)
            assert (guest_setup["seat"], guest_setup["spawner_expected_value"], guest_setup["table_rows"]) == (
                "guest", CABINET_ROLL_EXPECTED_VALUE, 1), guest_setup
            runtime.write_json(shared / f"b-{stem}-roll-setup-agreed.json", {**identity, "fixture_roll_setup": guest_setup})
            for side in range(first_stance, len(CABINET_STANCE_ANGLES)):
                stage = first_stage if side == first_stance else await cabinet_stage(shared, fixture, identity, pawn, stem, side)
                if "position" not in stage:
                    continue
                position = stage["position"]
                pressed = await wait_message(shared, f"a-{stem}-press-{side}.json", identity)
                assert (pressed["stance"], pressed["front_angle"]) == (side, CABINET_STANCE_ANGLES[side]), pressed
                result = pressed["result"].encode("ascii")
                if result == PRESSED:
                    opening = pressed["attempts"][-1]
                    assert math.dist(opening["position"], position) <= CABINET_PICKUP_STANCE_TOLERANCE, (opening, stage)
                    break
                assert result in RETRY, pressed
        else:
            for side, verb in ((1, "stage"), (2, "stage-alternate")):
                position = await runtime_crate_stage(fixture, pawn, verb)
                runtime.write_json(shared / f"b-{stem}-stage-{side}.json", {**identity, "position": position})
                pressed = await wait_message(shared, f"a-{stem}-press-{side}.json", identity)
                if pressed["result"] == PRESSED.decode("ascii"):
                    break
        assert pressed["result"] == PRESSED.decode("ascii"), pressed
        open_approach = position
        retained = await wait_for(lambda: worker.party.get(native_loot.STATE_KEY, {}).get(crate),
                                  "the authenticated runtime crate adoption", timeout=12)
        roll = native_loot.public_roll(retained)
        check_roll(roll, character, area, crate)
        if cabinet:
            assert all(item["class_path"] == setup["item_class"] for item in roll["items"]), roll
        assert retained["runtime_visit"] == identity["visit"] and retained["escrow"]["pending"] is True, retained
        assert crate not in native_loot.checkpoint_party(worker.party).get(native_loot.STATE_KEY, {}), crate
        observed = await fixture.action(197, f"observe|{crate}")
        assert observed == b"runtime-crate-exhausted", observed
        if cabinet:
            doors["open"] = await wait_for_small_cabinet_doors(fixture, crate)
        runtime.write_json(shared / f"b-{stem}-adopted.json", {**identity, "roll": roll})
        guest = await wait_message(shared, f"a-{stem}-adopted.json", identity)
        assert guest["roll"] == roll and len(guest["projected"]) == len(roll["items"]), guest
        if level:
            if cabinet:
                focused = await wait_message(shared, f"a-{stem}-focus-before-hide.json", identity)
                item, projection = select_claim(roll)
                assert (focused["crate"], focused["guid"], focused["projection"]) == (
                    crate, item["guid"], projection), focused
                selected = focused["selected"]
                assert (selected and selected["opening"] == opening and selected["guid"] == item["guid"]
                        and selected["projection"] == projection and selected["input"] == "cabinet-pickup-check"), focused
            position = await runtime_crate_stage(fixture, pawn, "restore-stream")
            assert math.dist(position, spawned_position) > 1000., (position, spawned)
            runtime.write_json(shared / f"b-{stem}-hide-ready.json", {**identity, "position": position})
            hidden = await wait_message(shared, f"a-{stem}-hidden.json", identity, timeout=18)
            assert hidden["crate"] == crate and worker.party[native_loot.STATE_KEY][crate]["id"] == roll["id"], hidden
            visible = await wait_message(shared, f"a-{stem}-visible.json", identity, timeout=18)
            assert visible["level"] == level, visible
            position = await runtime_crate_stage(fixture, pawn, "stage-claim")
            assert math.dist(position, open_approach) < 35., (position, open_approach)
            if cabinet:
                assert math.dist(position, opening["position"]) <= CABINET_PICKUP_STANCE_TOLERANCE, (position, opening)
            runtime.write_json(shared / f"b-{stem}-claim-stage.json", {
                **identity, "position": position, "open_approach": open_approach,
            })
            shown = await wait_message(shared, f"a-{stem}-shown.json", identity, timeout=18)
            assert (shown["crate"], shown["roll"]) == (crate, roll), shown
        claim = await host_claim(shared, fixture, engine, worker, identity, character, pawn, checkpoint,
                                 stem=stem, roll=roll)
        assert worker.party[native_loot.STATE_KEY][crate]["runtime_visit"] == identity["visit"], crate
        destroyed = await fixture.action(197, "destroy")
        assert destroyed == b"runtime-crate-destroyed", destroyed
        await wait_for(lambda: crate in worker.last_game.get(native_loot.RUNTIME_ENDED, {})
                       and crate not in worker.party.get(native_loot.STATE_KEY, {}),
                       "the host's exact native runtime crate retirement", timeout=8)
        runtime.write_json(shared / f"b-{stem}-retired.json", {**identity, "crate": crate})
        finished = await wait_message(shared, f"a-{stem}-proof.json", identity)
    finally:
        if not cabinet:
            destroyed = await fixture.action(197, "destroy")
            restored = await fixture.action(197, f"restore|{pawn}")
            assert destroyed in (b"runtime-crate-destroyed", b"runtime-crate-already-absent"), destroyed
            assert restored in (b"runtime-crate-restored", b"runtime-crate-not-staged"), restored
    assert finished["verified"] and finished["stale_report_refused"] and finished["roll"] == roll, finished
    if cabinet:
        assert all(small_cabinet_doors_open(finished["doors"][phase]) for phase in ("open", "restored")), finished
        assert finished["fixture_roll_setup"] == guest_setup, finished
        assert (finished["inventory_guid"], finished["inventory_sha256"]) == (
            claim["inventory_guid"], claim["inventory_sha256"]), (finished, claim)
    assert_checkpoint_unchanged(engine, checkpoint, revision, initial)
    runtime.write_json(shared / f"b-{stem}-proof.json", {
        **identity, "verified": True, "roll": roll, "checkpoint_unchanged": True,
        "retired": True, "stale_report_refused": True, "guest": finished,
        "claim_operation": claim["claim"]["operation_id"], "pid": engine.pid,
        **({"same_roll_after_hide": True, "level": level} if level else {}),
        **({"doors": doors, "fixture_roll_setup": setup, "inventory_guid": claim["inventory_guid"],
            "inventory_sha256": claim["inventory_sha256"]} if cabinet else {}),
    })

TRUNK_TARGETS = ("StaticMeshActor_488", "StaticMeshActor_1937",
                 "Loot_Car_01_BP_C_1", "Loot_Car_01_BP_C_3", "Loot_Car_01_BP_C_5")
TRUNK_STEM = "stock-host-trunk"


async def stock_trunk_view(fixture, leaf, *, vehicle=True):
    raw = (await fixture.action(9, f"trunk-view|{leaf}")).decode("ascii").split("\t")
    assert len(raw) == 8 and raw[0] == "stock-trunk-view", raw
    _, crate, locked, looted, collision, *angles = raw
    assert crate.endswith(f":PersistentLevel.{leaf}") and (not vehicle or native_loot.resident_vehicle(crate, CROSSROADS)), raw
    assert locked in {"0", "1"} and looted in {"0", "1"} and collision in {"0", "1", "2", "3"}, raw
    rotation = list(map(float, angles))
    assert all(map(math.isfinite, rotation)), raw
    return {"crate": crate, "locked": locked == "1", "looted": looted == "1",
            "collision": int(collision), "rotation": rotation}


async def prove_stock_container(shared, fixture, worker, profile, identity, side, leaf, opener, *, host_guest_pawn=None):
    stem = f"stock-container-{leaf}"
    before_files = fingerprint(profile)
    if leaf.startswith("LootLocker_Small_BP_C_"):
        assert await fixture.action(9, f"trunk-prepare-unlocked|{leaf}") == b"stock-locker-staged-unlocked"
    before = await stock_trunk_view(fixture, leaf, vehicle=False)
    crate = before["crate"]
    assert not before["looted"] and not before["locked"] and before["collision"] in {1, 3}, before
    runtime.write_json(shared / f"{side}-{stem}-ready.json", {**identity, "crate": crate})
    peer = "a" if side == "b" else "b"
    ready = await wait_message(shared, f"{peer}-{stem}-ready.json", identity)
    assert ready["crate"] == crate, (crate, ready)
    stage_attempted = staged = False
    try:
        if side == "b":
            stage_attempted = True
            assert host_guest_pawn is not None
            raw = (await fixture.action(9, f"trunk-stage|{leaf}|{host_guest_pawn}")).decode("ascii").split("\t")
            assert len(raw) == 7 and raw[0] == "stock-trunk-staged", raw
            staged = True
            runtime.write_json(shared / f"b-{stem}-stage.json", {**identity, "position": list(map(float, raw[1:4]))})
            await wait_message(shared, f"a-{stem}-staged.json", identity)
        else:
            stage = await wait_message(shared, f"b-{stem}-stage.json", identity)
            await await_stock_guest_prop_approach(worker, stage["position"], identity=identity, label=leaf)
            runtime.write_json(shared / f"a-{stem}-staged.json", identity)

        if side == opener:
            commands = ([f"trunk-press|{leaf}|{turn}" for turn in (0, 45, -45, 90, -90, 135, -135, 180)] if side == "b"
                        else [f"trunk-guest-press|{leaf}"] * 8)
            for command in commands:
                raw = await fixture.action(9, command)
                if raw == PRESSED:
                    break
                assert raw in {b"door_fixture_stock_focus_missed_exact_knob", b"door_fixture_guest_not_at_knob",
                               b"door_fixture_stock_input_not_ready", b"door_fixture_guest_input_not_ready",
                               b"door_fixture_stock_input_busy", b"door_fixture_stock_interact_held"} or raw.startswith(
                                   b"crate_fixture_stock_approach_not_found:"), raw
                await asyncio.sleep(.08)
            else:
                raise AssertionError(f"Stock Interact could not focus {crate}, last result {raw!r}")

        def received():
            state = worker.party if side == "b" else worker.gameplay
            roll = state.get(native_loot.STATE_KEY, {}).get(crate)
            if not roll:
                return None
            assert (roll["crate"], roll["map"], roll["opener"]) == (
                crate, CROSSROADS, "host" if opener == "b" else identity["character"]), roll
            if side == "a":
                expected = {native_world_loot.crate_identity(roll["id"], row["guid"]): row["class_path"]
                            for row in roll["items"]}
                items = worker.last_game.get(native_world_loot.KEY, {})
                if any(items.get(key, {}).get("class_path") != value for key, value in expected.items()):
                    return None
            return native_loot.public_roll(roll)

        roll = await wait_for(received, f"the shared stock roll for {leaf}", timeout=14)
        async with asyncio.timeout(8):
            while True:
                after = await stock_trunk_view(fixture, leaf, vehicle=False)
                if after["looted"] and after["collision"] == 0 and any(
                    abs((end - start + 180) % 360 - 180) > 65 for start, end in zip(before["rotation"], after["rotation"])
                ):
                    break
                await asyncio.sleep(.075)
        assert fingerprint(profile) == before_files
        runtime.write_json(shared / f"{side}-{stem}-proof.json", {
            **identity, "before": before, "after": after, "roll": roll, "save_files_unchanged": True,
        })
        observed = await wait_message(shared, f"{peer}-{stem}-proof.json", identity)
        assert observed["roll"] == roll, (roll, observed)
    finally:
        if stage_attempted:
            restored = await fixture.action(9, "trunk-restore")
            assert not staged or restored.startswith(b"stock-trunk-restored\t"), restored


async def stock_trunk_opened(fixture, leaf, roll):
    observed = None
    try:
        async with asyncio.timeout(10):
            while True:
                observed = await stock_trunk_view(fixture, leaf)
                pitch, yaw, angle = observed["rotation"]
                if (observed["crate"] == roll["crate"] and observed["looted"] and not observed["locked"]
                        and observed["collision"] == 0 and abs(pitch) < .05 and abs(yaw) < .05
                        and abs(angle - roll["lid_roll"]) < .05):
                    return observed
                await asyncio.sleep(.075)
    except TimeoutError as error:
        raise AssertionError(f"The exact stock trunk lid and trigger did not settle: {observed!r}") from error


async def guest_host_trunk(shared, fixture, client, identity):
    visit = identity["session"], identity["visit"], CROSSROADS, identity["pawn"]
    assert client.stock_interaction_scope() == visit
    before_files = fingerprint(client.bridge.process.profile)
    ready = await wait_message(shared, f"b-{TRUNK_STEM}-ready.json", identity, timeout=15)
    original = await stock_trunk_view(fixture, ready["leaf"])
    assert original["crate"] == ready["stock"]["crate"] and not original["looted"], (original, ready)
    runtime.write_json(shared / f"a-{TRUNK_STEM}-ready.json", {**identity, "stock": original})
    stage = await wait_message(shared, f"b-{TRUNK_STEM}-stage.json", identity, timeout=15)
    await await_stock_guest_prop_approach(client, stage["position"], identity=identity,
                                          label="the guest's exact stock trunk approach")
    runtime.write_json(shared / f"a-{TRUNK_STEM}-staged.json", identity)
    result = await wait_message(shared, f"b-{TRUNK_STEM}-opened.json", identity, timeout=30)
    roll = result["roll"]
    assert (roll["opener"], roll["crate"]) == ("host", original["crate"]), roll
    expected = {native_world_loot.crate_identity(roll["id"], row["guid"]): row["class_path"] for row in roll["items"]}

    def projected():
        current = client.gameplay.get(native_loot.STATE_KEY, {}).get(roll["crate"])
        items = client.last_game.get(native_world_loot.KEY, {})
        if client.stock_interaction_scope() != visit or current != roll or not expected.keys() <= items.keys():
            return None
        visible = {item: items[item] for item in expected}
        assert all((row["id"], row["map"], row["pawn"], row["class_path"]) ==
                   (key, CROSSROADS, identity["pawn"], expected[key]) for key, row in visible.items()), visible
        return {"items": visible}

    actual = await wait_for(projected, "the authoritative trunk roll and all matching guest loot replicas", timeout=12)
    stock = await stock_trunk_opened(fixture, ready["leaf"], roll)
    assert fingerprint(client.bridge.process.profile) == before_files and client.stock_interaction_scope() == visit
    proof = {**identity, "leaf": ready["leaf"], "before": original, "after": stock, "roll": roll,
             "projected": actual["items"], "save_files_unchanged": True}
    runtime.write_json(shared / f"a-{TRUNK_STEM}-observed.json", proof)
    restored = await wait_message(shared, f"b-{TRUNK_STEM}-restored.json", identity, timeout=14)
    await await_stock_guest_prop_approach(client, stage["original"], identity=identity, tolerance=35.,
                                          label="the guest's original stock trunk position")
    assert math.dist(restored["guest"], stage["original"]) < 35 and fingerprint(client.bridge.process.profile) == before_files
    runtime.write_json(shared / f"a-{TRUNK_STEM}-proof.json", {**proof, "verified": True, "restored": restored["guest"]})


async def host_stock_trunk(shared, fixture, engine, host, identity, pawn, checkpoint):
    baseline = checkpoint(engine)["revision"]
    files = fingerprint(engine.profile, engine.session_directory)
    started = time.time()
    options = {}
    for leaf in TRUNK_TARGETS:
        stock = await stock_trunk_view(fixture, leaf)
        options[leaf] = stock
        if not stock["looted"] and not stock["locked"] and stock["collision"] in {1, 3}:
            break
    else:
        raise AssertionError(f"No ready, unlocked authored Crossroads trunk in the bounded sample: {options!r}")
    crate = stock["crate"]
    assert crate not in host.party.get(native_loot.STATE_KEY, {})
    runtime.write_json(shared / f"b-{TRUNK_STEM}-ready.json", {**identity, "leaf": leaf, "stock": stock, "candidates": options})
    guest = await wait_message(shared, f"a-{TRUNK_STEM}-ready.json", identity, timeout=12)
    assert guest["stock"]["crate"] == crate and not guest["stock"]["looted"]
    attempts = []
    failure = None
    restored = None
    try:
        staged = (await fixture.action(9, f"trunk-stage|{leaf}|{pawn}")).decode("ascii").split("\t")
        assert len(staged) == 7 and staged[0] == "stock-trunk-staged", staged
        stage = {**identity, "position": list(map(float, staged[1:4])), "original": list(map(float, staged[4:]))}
        runtime.write_json(shared / f"b-{TRUNK_STEM}-stage.json", stage)
        await wait_message(shared, f"a-{TRUNK_STEM}-staged.json", identity, timeout=10)
        for turn in (0, 45, -45, 90, -90, 135, -135, 180):
            raw = await fixture.action(9, f"trunk-press|{leaf}|{turn}")
            attempts.append([turn, raw.decode("ascii", errors="replace")])
            if raw == PRESSED:
                break
            # An unverified accepted dispatch must never be tried from a second approach.
            assert raw in {b"door_fixture_stock_focus_missed_exact_knob", b"door_fixture_guest_not_at_knob",
                           b"door_fixture_stock_input_not_ready"} or raw.startswith(
                               b"crate_fixture_stock_approach_not_found:"), attempts
        else:
            raise AssertionError(f"No exact stock host F focus on {crate}: {attempts!r}")
        runtime.write_json(shared / f"b-{TRUNK_STEM}-input.json", {
            **identity, "leaf": leaf, "crate": crate, "attempts": attempts, "stock_press": raw.decode("ascii")})

        def stock_event():
            for row in worker_events(host.control, since=started):
                if (row.get("crate") == crate and row.get("input_source") == "resident_stock_input"
                        and row["event"] in {"native_stock_crate_interaction", "native_stock_crate_interaction_rejected"}):
                    assert row["event"] == "native_stock_crate_interaction", row
                    return row
            return None

        event = await wait_for(stock_event, "the authoritative host stock trunk F roll", timeout=15)
        roll = host.party[native_loot.STATE_KEY][crate]
        public = native_loot.public_roll(roll)
        assert (roll["id"], roll["opener"], roll["map"]) == (event["operation_id"], "host", CROSSROADS)
        assert roll["escrow"]["pending"] and "lid_roll" in public
        lid_evidence, = [row for row in worker_events(host.control, since=started)
                         if row["event"] == "native_loot_roll_accepted" and row.get("id") == roll["id"]]
        assert (lid_evidence.get("crate"), lid_evidence.get("lid_roll")) == (crate, public["lid_roll"]), lid_evidence
        assert lid_evidence.get("lid_source") in {"stock_move_target", "settled_readback"}, lid_evidence
        actual = await stock_trunk_opened(fixture, leaf, public)
        runtime.write_json(shared / f"b-{TRUNK_STEM}-opened.json", {**identity, "roll": public, "stock": actual})
        peer = await wait_message(shared, f"a-{TRUNK_STEM}-observed.json", identity, timeout=24)
        assert peer["roll"] == public and peer["after"]["crate"] == crate and peer["save_files_unchanged"]
    except BaseException as error:
        failure = error
        raise
    finally:
        if host.zone_epoch == identity["visit"] and host.last_game.get("map") == CROSSROADS:
            try:
                raw_restore = (await fixture.action(9, "trunk-restore")).decode("ascii").split("\t")
                assert len(raw_restore) == 7 and raw_restore[0] == "stock-trunk-restored", raw_restore
                restored = {"host": list(map(float, raw_restore[1:4])), "guest": list(map(float, raw_restore[4:]))}
                runtime.write_json(shared / f"b-{TRUNK_STEM}-restored.json", {**identity, **restored})
            except (AssertionError, OSError, RuntimeError, TimeoutError, ValueError) as error:
                if failure is None:
                    raise
                failure.add_note(f"Original trunk test party positions did not restore: {error!r}")
    guest = await wait_message(shared, f"a-{TRUNK_STEM}-proof.json", identity, timeout=16)
    assert guest["verified"] and guest["roll"] == public and restored
    mirror = assert_checkpoint_unchanged(engine, checkpoint, baseline, files)
    runtime.write_json(shared / f"b-{TRUNK_STEM}-proof.json", {
        **identity, "verified": True, "host_pid": engine.pid, "leaf": leaf, "stock_press": PRESSED.decode("ascii"),
        "event": event, "lid_evidence": lid_evidence, "before": stock, "after": actual,
        "roll": public, "restored": restored, "checkpoint_revision": baseline, "checkpoint_unchanged": True, "prior_checkpoint_mirror": mirror,
    })

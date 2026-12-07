"""Verify the pinned Crossroads hinge through genuine stock Interact wrappers."""

import asyncio
import contextlib
import math
import os
import time
import traceback
import uuid
from unittest.mock import patch

from tools.silverfish import native_guest_drop, native_loot, native_resident_inventory_drop, native_stock_door, native_world_loot, runtime
from tools.silverfish import native_guest_drop_record as drop_record
from tools.silverfish.content_paths import item_class_name, named_actor
from tools.silverfish.travel import CROSSROADS, OBSERVATORY

from ._native_resident_host_detached_save_fixture import message, wait_for, worker_events


FLAG = "SILVERFISH_COOP_NATIVE_STOCK_DOOR_PROOF"
STREAM_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_STREAMED_DOOR_PROOF"
RUNTIME_CRATE_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_RUNTIME_CRATE_PROOF"
ACTOR = (
    "Door_Metal_01_Window_BP_C "
    f"{CROSSROADS}.CrossRoads_P:PersistentLevel.Door_Metal_01_Window_BP_C_1"
)
HOST_COMPLETE = "b-stock-door-host-proof.json"
WORLDS = (True, False)
APPROACH = b"stock_door_approach_positioned"
STREAM_APPROACH_FAILED = b"door_fixture_stream_approach_failed"
PRESSED = b"stock_interact_pressed"
INITIALLY_OPEN = b"stock_door_initially_open"
ALREADY_CLOSED = b"stock_door_baseline_already_closed"
RETRY = {
    b"door_fixture_guest_input_not_ready",
    b"door_fixture_stock_input_not_ready",
    b"door_fixture_stock_hook_unavailable",
    b"door_fixture_stock_scope_changed",
    b"door_fixture_stock_input_busy",
    b"door_fixture_stock_interact_held",
    b"door_fixture_guest_not_at_knob",
    b"door_fixture_stock_focus_missed_exact_knob",
    b"zone_fixture_pause_lease_unavailable",
}


def same_visit(row, identity):
    return (row.get("session"), row.get("visit"), row.get("map")) == (
        identity["session"], identity["visit"], CROSSROADS)


async def run_optional(shared, identity, side, run, *, name="door", area=CROSSROADS, timeout=57, requires=None):
    """Record an independent result, then let both seats resume the zone proof."""
    other = {"a": "b", "b": "a"}[side]
    path = shared / f"{side}-stock-{name}-outcome.json"
    peer_path = shared / f"{other}-stock-{name}-outcome.json"

    def matches(row):
        return (row.get("session"), row.get("visit"), row.get("map")) == (
            identity["session"], identity["visit"], area)

    if requires:
        prior = [shared / f"{seat}-stock-{requires}-outcome.json" for seat in ("a", "b")]
        receipts = [runtime.read_json(path, limit=16_384) for path in prior if path.is_file()]
        if len(receipts) != len(prior) or not all(matches(row) and row.get("verified") is True for row in receipts):
            run.close()
            runtime.write_json(path, {**identity, "verified": False, "blocked_by": requires})
            await message(peer_path, matches, timeout=12)
            return

    own = asyncio.create_task(run)
    peer = asyncio.create_task(message(peer_path, lambda row: matches(row) and not row["verified"], timeout=timeout + 8))
    try:
        async with asyncio.timeout(timeout):
            done, _ = await asyncio.wait((own, peer), return_when=asyncio.FIRST_COMPLETED)
            if own in done:
                own.result()
                outcome = {"verified": True}
            else:
                outcome = {"verified": False, "stopped_after_peer_failure": other}
    except Exception as error:
        outcome = {"verified": False, "error": repr(error),
                   "traceback": "".join(traceback.format_exception(error))[-4000:]}
    finally:
        for task in (own, peer):
            if not task.done():
                task.cancel()
        await asyncio.gather(own, peer, return_exceptions=True)
    runtime.write_json(path, {**identity, **outcome})
    await message(peer_path, matches, timeout=12)


def status_door(worker, opens, newer_than=None, *, actor=ACTOR):
    value = worker.last_game.get(native_stock_door.KEY, {}).get(actor, {})
    if (worker.last_game.get("map") == CROSSROADS and value.get("open") is opens
            and value.get("locked") is False and value.get("broken") is False
            and (newer_than is None or value.get(native_stock_door.OBSERVED, 0) > newer_than)):
        return value
    return None


async def sample(fixture, opens):
    return hinge_sample(await fixture.action(7), opens)


def hinge_sample(result, opens):
    tag, *values = result.decode("ascii").split("\t")
    assert tag == "door" and len(values) == 9, result
    assert values[:2] == (["1", "0"] if opens else ["0", "1"]), result
    assert values[2] in {"1", "3", "5"}, result
    rotation = [float(value) for value in values[3:6]]
    knob = [float(value) for value in values[6:9]]
    assert all(math.isfinite(value) for value in (*rotation, *knob)), result
    return {"open": opens, "ray_hits_panel": not opens, "collision": int(values[2]), "rotation": rotation,
            "knob": knob}


def same_hinge(left, right):
    assert (left["open"], left["ray_hits_panel"], left["collision"]) == (
        right["open"], right["ray_hits_panel"], right["collision"]), (left, right)
    assert math.dist(left["rotation"], right["rotation"]) < 1.5, (left, right)
    assert math.dist(left["knob"], right["knob"]) < 5, (left, right)


async def slide_sample(fixture, opens):
    result = b""
    try:
        async with asyncio.timeout(9):
            while True:
                result = await fixture.action(7)
                fields = result.split(b"\t")
                if len(fields) == 13 and fields[:3] == [b"door", b"1" if opens else b"0", b"0" if opens else b"1"]:
                    pose = hinge_sample(b"\t".join(fields[:10]), opens)
                    pose["panel"] = tuple(map(float, fields[10:]))
                    assert all(math.isfinite(value) for value in pose["panel"]), result
                    return pose
                await asyncio.sleep(.07)
    except TimeoutError as error:
        raise AssertionError(f"Observatory sliding door did not settle open={opens}. Last readback was {result!r}") from error


async def observe_slider_in_motion(fixture, origin):
    latest = b""
    try:
        async with asyncio.timeout(6):
            while True:
                latest = await fixture.action(7)
                fields = latest.split(b"\t")
                if len(fields) == 13 and fields[0] == b"door":
                    panel = tuple(map(float, fields[10:]))
                    if 5 < math.dist(origin, panel) < 150:
                        return panel
                await asyncio.sleep(.02)
    except TimeoutError as error:
        raise AssertionError(f"Guest slider never showed an intermediate panel position. Last readback was {latest!r}") from error


async def observatory_slider(shared, fixture, identity, *, host_roster=None):
    side, other = ("b", "a") if host_roster else ("a", "b")

    def record(label, **values):
        runtime.write_json(shared / f"{side}-observatory-slide-{label}.json", {**identity, **values})

    async def read(label):
        return await message(shared / f"{other}-observatory-slide-{label}.json",
                             lambda row: all(row.get(key) == identity[key] for key in ("session", "visit", "map")), timeout=13)

    async def agree(label, state, baseline):
        measured = await slide_sample(fixture, state)
        record(label, pose=measured)
        remote = (await read(label))["pose"]
        same_hinge(measured, remote)
        assert math.dist(measured["panel"], remote["panel"]) < 5, (measured, remote)
        if baseline is not None:
            distance = math.dist(measured["panel"], baseline["panel"])
            assert abs(distance - (155 if state else 0)) < 5, (distance, measured, baseline)
        return measured

    baseline = await agree("closed", False, None)
    previous = baseline
    try:
        for actor in ("b", "a"):
            for state in (True, False):
                step = f"{actor}-{int(state)}"
                result = "door_fixture_position_unavailable"
                for approach in (5, 8):
                    stage = f"{step}-stage-{approach}"
                    if host_roster:
                        reply = await fixture.action(approach, host_roster[actor])
                        ready = reply == APPROACH
                        record(stage, ready=ready, reply=reply.decode("utf-8"))
                    else:
                        ready = (await read(stage))["ready"]
                    if not ready:
                        continue
                    press = f"{stage}-pressed"
                    if side == actor:
                        for _ in range(12):
                            reply = await fixture.action(6)
                            if reply not in RETRY:
                                break
                            await asyncio.sleep(.1)
                        result = reply.decode("utf-8")
                        record(press, reply=result)
                    else:
                        result = (await read(press))["reply"]
                    if result == PRESSED.decode("ascii"):
                        break
                assert result == PRESSED.decode("ascii"), (step, result)
                if side == "a" and actor == "b":
                    record(f"{step}-motion", panel=await observe_slider_in_motion(fixture, previous["panel"]))
                previous = await agree(step, state, baseline)
    finally:
        if host_roster:
            restored = await fixture.action(7, "restore")
            assert restored == b"door_fixture_stream_restored", restored


async def first_preview(fixture, before, opens, started):
    latest = b""
    deadline = time.monotonic() + .7
    while time.monotonic() < deadline:
        latest = await fixture.action(7, "preview")
        hinge, _, raw = latest.partition(b"\n")
        unchanged = hinge_sample(hinge, before["open"])
        same_hinge(before, unchanged)
        if raw.startswith(b"preview\t"):
            _, sequence, direction, cue, hidden, visual, *values = raw.split(b"\t")
            assert direction == (b"1" if opens else b"0") and (cue, hidden, visual) == (b"1", b"1", b"1"), latest
            rotation = [float(value) for value in values]
            if math.dist(rotation, before["rotation"]) > .5:
                return {"sequence": int(sequence), "before_request": True, "rotation": rotation,
                        "real_hinge": unchanged, "cue_dispatched": True,
                        "elapsed_ms": round((time.monotonic() - started) * 1000, 1)}
        await asyncio.sleep(.014)
    raise AssertionError(f"Guest preview did not move before the host request: {latest!r}")


async def guest(shared, fixture, client, identity, *, actor=ACTOR, trial="door"):
    matches = lambda row: same_visit(row, identity)
    baseline = await message(shared / f"b-stock-{trial}-baseline.json", matches, timeout=26)
    if baseline["normalized"]:
        await wait_for(lambda: status_door(client, False, actor=actor),
                       "the stock guest hinge after the baseline close", timeout=9)
    before = await sample(fixture, False)
    same_hinge(before, baseline["hinge"])
    runtime.write_json(shared / f"a-stock-{trial}-baseline.json", {**identity, "hinge": before})
    original = client.apply_stock_interaction
    release = None
    queued = None

    async def delay_door(scope, operation, target):
        if native_stock_door.target_actor(target) == actor and release is not None:
            queued.set()
            await release.wait()
        return await original(scope, operation, target)

    client.apply_stock_interaction = delay_door
    try:
        for index, opens in enumerate(WORLDS, 1):
            release, queued = asyncio.Event(), asyncio.Event()
            result = b""
            for side in (1, 2):
                stage = await message(shared / f"b-stock-{trial}-stage-{index}-{side}.json", matches, timeout=14)
                if stage.get("approached") is False:
                    assert trial == "door-stream" and stage["result"] == STREAM_APPROACH_FAILED.decode("ascii"), stage
                    result = STREAM_APPROACH_FAILED
                    continue
                for _ in range(15):
                    started = time.monotonic()
                    result = await fixture.action(6)
                    if result not in RETRY:
                        break
                    await asyncio.sleep(.1)
                assert result == PRESSED or result in RETRY, result
                runtime.write_json(shared / f"a-stock-{trial}-press-{index}-{side}.json",
                                   {**identity, "result": result.decode("ascii")})
                if result == PRESSED:
                    break
            assert result == PRESSED, result
            try:
                preview = await first_preview(fixture, before, opens, started)
                await asyncio.wait_for(queued.wait(), 1.)
            finally:
                release.set()
            host = await message(shared / f"b-stock-{trial}-settled-{index}.json", matches, timeout=12)
            projected = await wait_for(lambda: status_door(client, opens, actor=actor),
                                       "the stock guest hinge projection", timeout=9)
            settled, _, retired = (await fixture.action(7, "preview")).partition(b"\n")
            hinge = hinge_sample(settled, opens)
            same_hinge(hinge, host["hinge"])
            assert retired.startswith(b"door_preview_fixture_absent:"), retired
            runtime.write_json(shared / f"a-stock-{trial}-settled-{index}.json",
                               {**identity, "hinge": hinge, "projected": projected, "preview": preview})
            before = hinge
    finally:
        if release is not None:
            release.set()
        client.apply_stock_interaction = original
    return identity


async def host(shared, fixture, engine, host, identity, character, pawn, checkpoint, *, actor=ACTOR, trial="door"):
    matches = lambda row: same_visit(row, identity)
    baseline_revision = checkpoint(engine)["revision"]
    initial = await fixture.action(7)
    normalized = initial == INITIALLY_OPEN
    if normalized:
        prior_version = host.last_game.get(native_stock_door.KEY, {}).get(actor, {}).get(native_stock_door.OBSERVED, 0)
        host_pawn = host.last_game["pawns"]["local"]["name"]
        pressed = await press_host_hinge(fixture, host_pawn, close_baseline=True, streamed=trial == "door-stream")
        await wait_for(lambda: status_door(host, False, prior_version if pressed else None, actor=actor),
                       "the stock host hinge after the baseline close", timeout=8)
        before = await sample(fixture, False)
    else:
        before = hinge_sample(initial, False)
    runtime.write_json(shared / f"b-stock-{trial}-baseline.json", {**identity, "hinge": before, "normalized": normalized})
    guest = await message(shared / f"a-stock-{trial}-baseline.json", matches, timeout=12)
    same_hinge(before, guest["hinge"])
    version = host.last_game.get(native_stock_door.KEY, {}).get(actor, {}).get(native_stock_door.OBSERVED, 0)
    operations = []
    prior = {row["id"] for row in host.party["receipts"].get(character, ())}
    for index, opens in enumerate(WORLDS, 1):
        press = None
        for side, action in ((1, 5), (2, 8)):
            result = await fixture.action(action, pawn)
            stage = shared / f"b-stock-{trial}-stage-{index}-{side}.json"
            if trial == "door-stream" and result == STREAM_APPROACH_FAILED:
                runtime.write_json(stage, {**identity, "approached": False, "result": result.decode("ascii")})
                continue
            assert result == APPROACH, result
            runtime.write_json(stage, identity)
            press = await message(shared / f"a-stock-{trial}-press-{index}-{side}.json", matches, timeout=14)
            if press["result"] == PRESSED.decode():
                break
        assert press and press["result"] == PRESSED.decode(), (result, press)
        row = await wait_for(lambda: status_door(host, opens, version, actor=actor),
                             "the authoritative settled hinge", timeout=8)
        version = row[native_stock_door.OBSERVED]

        def accepted_operation():
            found = [receipt for receipt in host.party["receipts"].get(character, ())
                     if receipt["id"] not in prior
                     and receipt.get("result", {}).get(native_stock_door.RESULT) == {"actor": actor, "open": opens}]
            assert len(found) <= 1, found
            return found[0] if found else None

        receipt = await wait_for(accepted_operation, "the authenticated stock Interact door delta", timeout=4)
        delta = receipt["result"][native_stock_door.DELTA]
        assert delta["map"] == CROSSROADS and delta["epoch"] == identity["visit"]
        assert delta["doors"][actor]["open"] is opens
        prior.add(receipt["id"])
        hinge = await sample(fixture, opens)
        assert hinge["collision"] == before["collision"]
        runtime.write_json(shared / f"b-stock-{trial}-settled-{index}.json", {**identity, "hinge": hinge})
        projected = await message(shared / f"a-stock-{trial}-settled-{index}.json", matches, timeout=13)
        same_hinge(hinge, projected["hinge"])
        operations.append({"id": receipt["id"], "version": version, "host": hinge, "guest": projected["hinge"],
                           "preview": projected["preview"]})
    assert math.dist(before["knob"], operations[0]["host"]["knob"]) > 30, operations
    same_hinge(before, operations[1]["host"])
    assert checkpoint(engine)["revision"] == baseline_revision
    runtime.write_json(shared / f"b-stock-{trial}-proof.json",
                       {**identity, "pid": engine.pid, "actor": actor, "baseline": before,
                        "baseline_normalized": normalized, "operations": operations, "verified": True})


def guest_presses_verified(shared, identity):
    for side in ("a", "b"):
        result = runtime.read_json(shared / f"{side}-stock-door-outcome.json")
        if not same_visit(result, identity) or result.get("verified") is not True:
            return False
    return True


async def observe_host_local(shared, fixture, client, identity):
    matches = lambda row: same_visit(row, identity)
    for index, opens in enumerate(WORLDS, 1):
        settled = await message(shared / f"b-stock-door-host-settled-{index}.json", matches, timeout=12)
        version = settled["version"]

        def published_outcome():
            frame = client.gameplay.get(native_stock_door.KEY, {})
            row = frame.get("doors", {}).get(ACTOR, {})
            if ((frame.get("map"), frame.get("epoch")) == (CROSSROADS, identity["visit"])
                    and row.get(native_stock_door.OBSERVED) == version and row.get("open") is opens):
                return row
            return None

        await wait_for(published_outcome, "the host-local hinge in the shared world frame", timeout=9)
        await wait_for(lambda: status_door(client, opens), "the projected host-local hinge", timeout=9)
        hinge = await sample(fixture, opens)
        same_hinge(hinge, settled["hinge"])
        runtime.write_json(shared / f"a-stock-door-host-settled-{index}.json",
                           {**identity, "version": version, "hinge": hinge})


async def press_host_hinge(fixture, pawn, *, close_baseline=False, streamed=False):
    result = b""
    for action in (8, 5):
        approached = await fixture.action(action, pawn)
        if streamed and approached == b"door_fixture_stock_teleport_failed":
            result = approached
            continue
        assert approached == APPROACH, approached
        for _ in range(15):
            result = await fixture.action(6, "close-baseline" if close_baseline else "")
            if close_baseline and result == ALREADY_CLOSED:
                return False
            if result == PRESSED:
                return True
            assert result in RETRY, result
            await asyncio.sleep(.1)
    raise AssertionError(result)


async def press_host_local(shared, fixture, engine, host, identity, character, checkpoint):
    matches = lambda row: same_visit(row, identity)
    before = await sample(fixture, False)
    pawn = host.last_game["pawns"]["local"]["name"]
    baseline_revision = checkpoint(engine)["revision"]
    version = host.last_game[native_stock_door.KEY][ACTOR][native_stock_door.OBSERVED]

    def guest_receipts():
        return {receipt["id"] for receipt in host.party["receipts"].get(character, ())
                if receipt.get("result", {}).get(native_stock_door.RESULT, {}).get("actor") == ACTOR}

    prior = guest_receipts()
    operations = []
    for index, opens in enumerate(WORLDS, 1):
        await press_host_hinge(fixture, pawn)
        row = await wait_for(lambda: status_door(host, opens, version), "the host-local settled hinge", timeout=8)
        version = row[native_stock_door.OBSERVED]
        hinge = await sample(fixture, opens)
        assert hinge["collision"] == before["collision"]
        runtime.write_json(shared / f"b-stock-door-host-settled-{index}.json",
                           {**identity, "version": version, "hinge": hinge})
        projected = await message(shared / f"a-stock-door-host-settled-{index}.json", matches, timeout=15)
        assert projected["version"] == version, projected
        same_hinge(hinge, projected["hinge"])
        operations.append({"version": version, "host": hinge, "guest": projected["hinge"]})
    assert guest_receipts() == prior
    assert math.dist(before["knob"], operations[0]["host"]["knob"]) > 30, operations
    same_hinge(before, operations[1]["host"])
    assert checkpoint(engine)["revision"] == baseline_revision
    runtime.write_json(shared / HOST_COMPLETE, {**identity, "pid": engine.pid, "actor": ACTOR,
                                               "host_pawn": pawn, "baseline": before, "operations": operations,
                                               "verified": True})


class StreamedDoorFixture:
    def __init__(self, fixture):
        self.fixture = fixture

    async def action(self, action, argument=""):
        if action in (5, 8):
            verb = f"approach|{argument}"
        elif action == 6:
            verb = argument or "press"
        else:
            verb = argument or "read"
        return await self.fixture.action(action, f"stream-{verb}")

    async def wait_level(self, target):
        last = b""
        try:
            async with asyncio.timeout(12):
                while True:
                    last = await self.action(7, "loaded")
                    if last.partition(b"\t")[0] == target:
                        return last
                    assert last in {b"streamed-door-waiting", b"streamed-door-hidden", b"streamed-door-unloaded",
                                    b"zone_fixture_pause_lease_unavailable"} or last.startswith(
                                        b"streamed-door-visible\t"), last
                    await asyncio.sleep(.08)
        except TimeoutError as error:
            raise AssertionError(f"Expected {target!r} for the stock streamed level, observed {last!r}") from error

    async def visible_actor(self):
        _, name = (await self.wait_level(b"streamed-door-visible")).split(b"\t", 1)
        actor = native_stock_door.STREAM_PREFIX + name.decode("ascii")
        assert native_stock_door.matches_area(actor, CROSSROADS) and actor.endswith(".Door_Bars_01_BP_C_1"), actor
        return actor

    async def request_level(self, verb, expected):
        async with asyncio.timeout(6):
            while (reply := await self.action(7, verb)) == b"zone_fixture_pause_lease_unavailable":
                await asyncio.sleep(.08)
        assert reply == expected, (verb, reply)


async def prepare_streamed_door(shared, fixture, identity, side):
    await fixture.request_level("load", b"streamed-door-loading")
    actor = await fixture.visible_actor()
    runtime.write_json(shared / f"{side}-stock-door-stream-loaded.json", {**identity, "actor": actor})
    other = "a" if side == "b" else "b"
    exact = await message(shared / f"{other}-stock-door-stream-loaded.json", lambda row: same_visit(row, identity),
                          timeout=12)
    assert exact["actor"] == actor, exact
    return actor


async def streamed_runtime_crate(shared, controller, stream, worker, identity, actor, *, host=None):
    if os.environ.get(RUNTIME_CRATE_FLAG) != "1":
        return
    from . import _native_stock_crate_live_fixture as crates

    level = actor.split(" ", 1)[1].rsplit(".", 1)[0]
    for cabinet, name in ((False, "streamed-runtime-crate"), (True, "streamed-runtime-small-cabinet")):
        side = "b" if host else "a"
        ground_args = {"host_pawn": host[2]} if host else {"client": worker}
        if cabinet:
            before = await crates.cabinet_ground_before(shared, controller, identity, side, **ground_args)
        if host:
            engine, character, pawn, checkpoint = host
            run = crates.host_runtime(shared, controller, engine, worker, identity, character, pawn, checkpoint,
                                      level=level, cabinet=cabinet)
        else:
            run = crates.guest_runtime(shared, controller, worker, identity, stream=stream, level=level, cabinet=cabinet)
        try:
            if cabinet and host:
                runtime.write_json(shared / f"b-{crates.CABINET_GROUND_STEM}-armed.json", {**identity, **before})
            await crates.run_optional(shared, identity, side, run, name=name, area=CROSSROADS)
        finally:
            if cabinet:
                # A peer failure cancels the optional scenario, but never the requested pose restoration.
                await crates.cabinet_ground_after(shared, controller, identity, side, before, **ground_args)


async def require_streamed_cabinet_ground(shared, identity):
    if os.environ.get(RUNTIME_CRATE_FLAG) == "1":
        from . import _native_stock_crate_live_fixture as crates

        await crates.require_cabinet_ground(shared, identity)


async def streamed_drop_fixture_action(controller, action):
    async with asyncio.timeout(6):
        while (reply := await controller.action(197, action)) == b"zone_fixture_pause_lease_unavailable":
            await asyncio.sleep(.08)
    return reply


async def stage_streamed_drop(shared, controller, worker, identity, door):
    reply = await streamed_drop_fixture_action(controller, "stream-drop-seed")
    tag, _, item_actor = reply.decode("ascii").partition("\t")
    assert tag == "streamed-drop-staged", reply
    assert item_actor.rsplit(".", 1)[0].split(" ", 1)[1] == door.rsplit(".", 1)[0].split(" ", 1)[1], reply

    def dropped_item():
        return next((event for event in worker_events(worker.control)
                     if event.get("event") == "native_resident_inventory_drop_published"
                     and event.get("actor") == item_actor), None)

    result = await wait_for(dropped_item, "adoption of the streamed stock item", timeout=12)
    item_id = native_world_loot.player_drop_identity(result["drop_id"])
    observed = {}

    def original_projected():
        frame = worker.last_game
        original = frame.get(native_world_loot.KEY, {}).get(item_id, {}).get("actor")
        error = frame.get(native_world_loot.ERROR_KEY, {}).get(item_id, {}).get("reason")
        observation = (original, error, item_id in worker.world_loot.items, worker.world_loot.last_error)
        if observation not in observed:
            observed[observation] = frame.get("sequence")
        return original == item_actor

    try:
        await wait_for(original_projected, "the original streamed stock item on the host", timeout=12)
    except AssertionError:
        runtime.write_json(shared / "b-streamed-drop-projection-timeout.json", {
            **identity, "id": item_id, "actor": item_actor, "samples": [
                {"actor": actor, "reason": reason, "included": included, "frame_error": frame_error, "sequence": sequence}
                for (actor, reason, included, frame_error), sequence in observed.items()
            ],
        })
        raise
    drop = {"id": item_id, "drop_id": result["drop_id"], "actor": item_actor, "guid": result["guid"],
            "class_path": result["class_path"]}
    runtime.write_json(shared / "b-streamed-drop-staged.json", {**identity, **drop})
    await message(shared / "a-streamed-drop-observed.json",
                  lambda row: same_visit(row, identity) and row.get("id") == item_id, timeout=12)
    return drop


def stage_completed_drop_history(worker):
    ledger = worker.party.setdefault(drop_record.STATE, {})
    assert len(ledger) < drop_record.MAX_DROPS
    prior = set(ledger)
    history = {}
    for _ in range(drop_record.MAX_DROPS - len(ledger)):
        drop_id = uuid.uuid4().hex
        history[drop_id] = {
            "owner": "host", "guid": uuid.uuid4().hex.upper(), "class_path": drop_record.ITEM,
            "quantity": 1, "map": OBSERVATORY, "location": [0, 0, 0],
            "claim_id": uuid.uuid4().hex, "claimed_by": "host",
        }
    candidate = {**worker.party, drop_record.STATE: {**history, **ledger}}
    drop_record.active_frames(candidate, worker.party["players"])
    worker.party[drop_record.STATE] = candidate[drop_record.STATE]
    recent = {entry["id"] for entries in worker.party["receipts"].values() for entry in entries}
    reclaimable = {key for key, row in candidate[drop_record.STATE].items()
                   if row["claim_id"] and key not in recent and row["claim_id"] not in recent}
    return prior, set(history), reclaimable


async def claim_recovered_streamed_drop(shared, controller, engine, worker, identity, drop):
    collected = await streamed_drop_fixture_action(controller, "stream-drop-collect")
    assert collected == b"streamed-drop-collection-requested", collected
    item_class = item_class_name(drop["class_path"])
    assert item_class, drop

    def restored():
        row = worker.last_game.get(native_world_loot.KEY, {}).get(drop["id"], {})
        if named_actor(CROSSROADS, row.get("actor"), item_class) and row.get("class_path") == drop["class_path"]:
            return row["actor"]
        return None

    replacement = await wait_for(restored, "the same streamed reward restored in the persistent level", timeout=20)
    target = f"{identity['visit']}@{drop['drop_id']}"
    operation = uuid.uuid4().hex
    native_command = engine.bridge.command
    submissions = 0

    async def overlap_reconciliation(command, *args, **kwargs):
        nonlocal submissions
        if (command == native_resident_inventory_drop.COMMAND and args[:2] == ("claim", "host")
                and args[3] == drop["drop_id"] and args[6] == operation):
            submissions += 1
            if submissions == 1:
                await worker.resident_drops.reconcile(worker, engine.bridge)
        return await native_command(command, *args, **kwargs)

    with patch.object(engine.bridge, "command", overlap_reconciliation):
        result = await worker.resident_drops.perform(worker, engine.bridge, "host",
                                                      native_resident_inventory_drop.CLAIM, target, operation)
    assert submissions == 1, submissions
    assert result[native_guest_drop.RESULT]["inventory_guid"] == drop["guid"], result
    assert await worker.resident_drops.perform(worker, engine.bridge, "host", native_resident_inventory_drop.CLAIM,
                                               target, operation) == result
    await wait_for(lambda: drop["id"] not in worker.last_game.get(native_world_loot.KEY, {}),
                   "the restored drop retired on the host", timeout=10)
    runtime.write_json(shared / "b-streamed-drop-claimed.json", {**identity, **drop, "restored": replacement})
    await message(shared / "a-streamed-drop-retired.json",
                  lambda row: same_visit(row, identity) and row.get("id") == drop["id"], timeout=12)
    return {**drop, "restored": replacement, "replayed_claim": True, "claim_submissions": submissions}


class StreamedPlacedCrateFixture:
    def __init__(self, controller):
        self.controller = controller

    async def action(self, action, argument=""):
        if action in (9, 10, 11, 12, 187):
            argument = "placed-stream|" + argument
        return await self.controller.action(action, argument)


async def streamed_placed_crate(shared, controller, worker, identity, door, *, host=None):
    if (os.environ.get("SILVERFISH_COOP_NATIVE_STOCK_SCRIPTED_TRAVEL_PROOF") != "1"
            or os.environ.get("SILVERFISH_COOP_NATIVE_STOCK_CRATE_PROOF") != "1"):
        return None
    from . import _native_stock_crate_live_fixture as crates

    level = door.split(" ", 1)[1].rsplit(".", 1)[0]
    crate = f"LootCrate_Small_BP_C {crates.DISCOVERED_CRATE_CLASS} {CROSSROADS}|{level}.LootCrate_Small_BP_C_0"
    fixture = StreamedPlacedCrateFixture(controller)
    name = "streamed-placed-crate"
    if host:
        engine, character, pawn, checkpoint = host
        run = crates.host(shared, fixture, engine, worker, identity, character, pawn, checkpoint, crate=crate, name=name)
        side = "b"
    else:
        run = crates.guest(shared, fixture, worker, identity, crate=crate, name=name)
        side = "a"
    await crates.run_optional(shared, identity, side, run, name=name, area=CROSSROADS)
    adopted = await message(shared / "b-stock-streamed-placed-crate-outcome.json",
                            lambda row: same_visit(row, identity), timeout=14)
    return crate if adopted["verified"] else None


async def guest_streamed(shared, controller, client, identity):
    fixture = StreamedDoorFixture(controller)
    matches = lambda row: same_visit(row, identity)
    unloaded = False
    try:
        actor = await prepare_streamed_door(shared, fixture, identity, "a")
        await guest(shared, fixture, client, identity, actor=actor, trial="door-stream")
        crate = await streamed_placed_crate(shared, controller, client, identity, actor)
        ready = await message(shared / "b-stock-door-stream-hide-ready.json", matches, timeout=12)
        exact_scope = identity["session"], identity["visit"], CROSSROADS, identity["pawn"]

        def away_from_gate():
            if client.stock_interaction_scope() != exact_scope:
                return None
            location = client.last_game.get("pawns", {}).get("local", {}).get("location")
            if (location and len(location) == 3 and all(map(math.isfinite, location))
                    and math.dist(location, ready["knob"]) > 1000):
                return location
            return None

        restored_location = await wait_for(away_from_gate, "the guest back on Crossroads ground before hiding", timeout=6)
        await fixture.request_level("hide", b"streamed-door-hide-queued")
        await fixture.wait_level(b"streamed-door-hidden")
        await wait_for(lambda: actor not in client.last_game.get(native_stock_door.KEY, {}),
                       "retirement of the hidden guest hinge")
        assert await fixture.action(7) == b"door_fixture_placed_actor_absent"
        if crate:
            await wait_for(lambda: crate not in client.last_game.get("native_loot_crates", {}),
                           "retirement of the hidden authored crate")
        runtime.write_json(shared / "a-stock-door-stream-hidden.json", {**identity, "guest_location": restored_location})
        opened = await message(shared / "b-stock-door-stream-hidden-open.json", matches, timeout=15)
        assert await fixture.action(7) == b"door_fixture_placed_actor_absent"
        await fixture.request_level("show", b"streamed-door-show-queued")
        assert await fixture.visible_actor() == actor
        await wait_for(lambda: status_door(client, True, actor=actor), "streamed hinge catch-up on show", timeout=9)
        restored = await sample(fixture, True)
        same_hinge(restored, opened["hinge"])
        if crate:
            await wait_for(lambda: client.last_game.get("native_loot_crates", {}).get(crate, {}).get("state") == "exhausted",
                           "the same opened authored crate after stream show")
        runtime.write_json(shared / "a-stock-door-stream-reshown.json", {**identity, "hinge": restored})
        await message(shared / "b-stock-door-stream-restore.json", matches, timeout=12)
        await streamed_runtime_crate(shared, controller, fixture, client, identity, actor)
        drop = None
        if os.environ.get(RUNTIME_CRATE_FLAG) == "1":
            drop = await message(shared / "b-streamed-drop-staged.json", matches, timeout=26)
            await wait_for(lambda: drop["id"] in client.last_game.get(native_world_loot.KEY, {}),
                           "the guest's projection of the streamed stock reward", timeout=10)
            runtime.write_json(shared / "a-streamed-drop-observed.json", {**identity, "id": drop["id"]})
        await fixture.request_level("unload", b"streamed-door-unload-queued")
        await fixture.wait_level(b"streamed-door-unloaded")
        unloaded = True
        await message(shared / "b-stock-door-stream-unloaded.json", matches, timeout=12)
        try:
            await client.gameplay_action(native_stock_door.ACTION, uuid.uuid4().hex, f"{actor}|closed")
        except ValueError as error:
            assert str(error) == "stock_door_scope_unavailable", error
        else:
            raise AssertionError("The unloaded stream accepted an obsolete door interaction")
        assert await fixture.action(7) == b"door_fixture_placed_actor_absent"
        if drop:
            claimed = await message(shared / "b-streamed-drop-claimed.json", matches, timeout=38)
            assert (claimed["id"], claimed["guid"]) == (drop["id"], drop["guid"]), claimed
            await wait_for(lambda: drop["id"] not in client.last_game.get(native_world_loot.KEY, {}),
                           "the guest retiring the recovered reward after the host claims it", timeout=10)
            runtime.write_json(shared / "a-streamed-drop-retired.json", {**identity, "id": drop["id"]})
        runtime.write_json(shared / "a-stock-door-stream-lifecycle.json",
                           {**identity, "actor": actor, "catch_up": restored, "stale_refused": True, "verified": True})
    finally:
        if not unloaded:
            with contextlib.suppress(AssertionError, RuntimeError, TimeoutError):
                await fixture.request_level("unload", b"streamed-door-unload-queued")
                await fixture.wait_level(b"streamed-door-unloaded")


async def host_streamed(shared, controller, engine, worker, identity, character, pawn, checkpoint):
    fixture = StreamedDoorFixture(controller)
    matches = lambda row: same_visit(row, identity)
    revision = checkpoint(engine)["revision"]
    cleaned = False
    staged_history = set()
    try:
        actor = await prepare_streamed_door(shared, fixture, identity, "b")
        await host(shared, fixture, engine, worker, identity, character, pawn, checkpoint, actor=actor, trial="door-stream")
        crate = await streamed_placed_crate(shared, controller, worker, identity, actor,
                                           host=(engine, character, pawn, checkpoint))
        closed_hinge = await sample(fixture, False)
        await fixture.request_level("restore", b"door_fixture_stream_restored")
        runtime.write_json(shared / "b-stock-door-stream-hide-ready.json", {**identity, "knob": closed_hinge["knob"]})
        await message(shared / "a-stock-door-stream-hidden.json", matches, timeout=12)
        closed = status_door(worker, False, actor=actor)
        assert closed
        await press_host_hinge(fixture, worker.last_game["pawns"]["local"]["name"], streamed=True)
        opened = await wait_for(lambda: status_door(worker, True, closed[native_stock_door.OBSERVED], actor=actor),
                                "the host's stock opening while the guest stream is hidden", timeout=9)
        runtime.write_json(shared / "b-stock-door-stream-hidden-open.json",
                           {**identity, "version": opened[native_stock_door.OBSERVED], "hinge": await sample(fixture, True)})
        await message(shared / "a-stock-door-stream-reshown.json", matches, timeout=15)
        await fixture.request_level("restore", b"door_fixture_stream_restored")
        runtime.write_json(shared / "b-stock-door-stream-restore.json", identity)
        await streamed_runtime_crate(shared, controller, fixture, worker, identity, actor,
                                     host=(engine, character, pawn, checkpoint))
        drop = None
        if os.environ.get(RUNTIME_CRATE_FLAG) == "1":
            prior_drop_ids, staged_history, reclaimable = stage_completed_drop_history(worker)
            drop = await stage_streamed_drop(shared, controller, worker, identity, actor)
            before = prior_drop_ids | staged_history
            after = set(worker.party[drop_record.STATE])
            removed = before - after
            assert after - before == {drop["drop_id"]}, (after - before, drop["drop_id"])
            assert len(removed) == 1 and removed <= reclaimable, (removed, reclaimable)
            drop["reclaimed_history_test"] = {"ledger_size_before": len(before), "history_rows_replaced": 1,
                                              "prior_rows_preserved": len(prior_drop_ids & after)}
        await fixture.request_level("unload", b"streamed-door-unload-queued")
        await fixture.wait_level(b"streamed-door-unloaded")
        cleaned = True
        retained = await wait_for(lambda: status_door(worker, True, actor=actor),
                                  "the confirmed pose retained for the unloaded host hinge")
        assert retained == opened, (retained, opened)
        runtime.write_json(shared / "b-stock-door-stream-unloaded.json", identity)
        if crate:
            await wait_for(lambda: crate not in worker.last_game.get("native_loot_crates", {}),
                           "retirement of the unloaded host crate")
            assert (roll := worker.party[native_loot.STATE_KEY].get(crate)) and not roll.get("runtime_visit"), roll
        if drop:
            drop = await claim_recovered_streamed_drop(shared, controller, engine, worker, identity, drop)
        final = await message(shared / "a-stock-door-stream-lifecycle.json", matches, timeout=15)
        assert final["verified"] and final["stale_refused"] and final["actor"] == actor, final
        assert checkpoint(engine)["revision"] == revision
        runtime.write_json(shared / "b-stock-door-stream-lifecycle.json",
                           {**identity, "actor": actor, "checkpoint_unchanged": True, "verified": True,
                            **({"streamed_drop": drop} if drop else {})})
    finally:
        if staged_history:
            ledger = worker.party[drop_record.STATE]
            for drop_id in staged_history:
                ledger.pop(drop_id, None)
        if not cleaned:
            with contextlib.suppress(AssertionError, RuntimeError, TimeoutError):
                await fixture.request_level("restore", b"door_fixture_stream_restored")
                await fixture.request_level("unload", b"streamed-door-unload-queued")
                await fixture.wait_level(b"streamed-door-unloaded")

"""Verify the pinned Crossroads hinge through genuine stock Interact wrappers."""

import asyncio
import math
import time
import traceback

from tools.silverfish import native_stock_door, runtime
from tools.silverfish.travel import CROSSROADS

from ._native_resident_host_detached_save_fixture import message, wait_for


FLAG = "SILVERFISH_COOP_NATIVE_STOCK_DOOR_PROOF"
ACTOR = (
    "Door_Metal_01_Window_BP_C "
    f"{CROSSROADS}.CrossRoads_P:PersistentLevel.Door_Metal_01_Window_BP_C_1"
)
COMPLETE = "b-stock-door-proof.json"
HOST_COMPLETE = "b-stock-door-host-proof.json"
WORLDS = (True, False)
APPROACH = b"stock_door_approach_positioned"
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


async def run_optional(shared, identity, side, run, *, name="door", area=CROSSROADS, timeout=57):
    """Record an independent result, then let both seats resume the zone proof."""
    other = {"a": "b", "b": "a"}[side]
    path = shared / f"{side}-stock-{name}-outcome.json"
    peer_path = shared / f"{other}-stock-{name}-outcome.json"

    def matches(row):
        return (row.get("session"), row.get("visit"), row.get("map")) == (
            identity["session"], identity["visit"], area)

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


def status_door(worker, opens, newer_than=None):
    value = worker.last_game.get(native_stock_door.KEY, {}).get(ACTOR, {})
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


async def guest(shared, fixture, client, identity):
    matches = lambda row: same_visit(row, identity)
    baseline = await message(shared / "b-stock-door-baseline.json", matches, timeout=26)
    if baseline["normalized"]:
        await wait_for(lambda: status_door(client, False), "the stock guest hinge after the baseline close", timeout=9)
    before = await sample(fixture, False)
    same_hinge(before, baseline["hinge"])
    runtime.write_json(shared / "a-stock-door-baseline.json", {**identity, "hinge": before})
    original = client.apply_stock_interaction
    release = None
    queued = None

    async def delay_door(scope, operation, target):
        if native_stock_door.target_actor(target) == ACTOR and release is not None:
            queued.set()
            await release.wait()
        return await original(scope, operation, target)

    client.apply_stock_interaction = delay_door
    try:
        for index, opens in enumerate(WORLDS, 1):
            release, queued = asyncio.Event(), asyncio.Event()
            for side in (1, 2):
                await message(shared / f"b-stock-door-stage-{index}-{side}.json", matches, timeout=14)
                for _ in range(15):
                    started = time.monotonic()
                    result = await fixture.action(6)
                    if result not in RETRY:
                        break
                    await asyncio.sleep(.1)
                assert result == PRESSED or result in RETRY, result
                runtime.write_json(shared / f"a-stock-door-press-{index}-{side}.json",
                                   {**identity, "result": result.decode("ascii")})
                if result == PRESSED:
                    break
            assert result == PRESSED, result
            try:
                preview = await first_preview(fixture, before, opens, started)
                await asyncio.wait_for(queued.wait(), 1.)
            finally:
                release.set()
            host = await message(shared / f"b-stock-door-settled-{index}.json", matches, timeout=12)
            projected = await wait_for(lambda: status_door(client, opens), "the stock guest hinge projection", timeout=9)
            settled, _, retired = (await fixture.action(7, "preview")).partition(b"\n")
            hinge = hinge_sample(settled, opens)
            same_hinge(hinge, host["hinge"])
            assert retired.startswith(b"door_preview_fixture_absent:"), retired
            runtime.write_json(shared / f"a-stock-door-settled-{index}.json",
                               {**identity, "hinge": hinge, "projected": projected, "preview": preview})
            before = hinge
    finally:
        if release is not None:
            release.set()
        client.apply_stock_interaction = original
    return identity


async def host(shared, fixture, engine, host, identity, character, pawn, checkpoint):
    matches = lambda row: same_visit(row, identity)
    baseline_revision = checkpoint(engine)["revision"]
    initial = await fixture.action(7)
    normalized = initial == INITIALLY_OPEN
    if normalized:
        prior_version = host.last_game.get(native_stock_door.KEY, {}).get(ACTOR, {}).get(native_stock_door.OBSERVED, 0)
        host_pawn = host.last_game["pawns"]["local"]["name"]
        pressed = await press_host_hinge(fixture, host_pawn, close_baseline=True)
        await wait_for(lambda: status_door(host, False, prior_version if pressed else None),
                       "the stock host hinge after the baseline close", timeout=8)
        before = await sample(fixture, False)
    else:
        before = hinge_sample(initial, False)
    runtime.write_json(shared / "b-stock-door-baseline.json", {**identity, "hinge": before, "normalized": normalized})
    guest = await message(shared / "a-stock-door-baseline.json", matches, timeout=12)
    same_hinge(before, guest["hinge"])
    version = host.last_game.get(native_stock_door.KEY, {}).get(ACTOR, {}).get(native_stock_door.OBSERVED, 0)
    operations = []
    prior = {row["id"] for row in host.party["receipts"].get(character, ())}
    for index, opens in enumerate(WORLDS, 1):
        for side, action in ((1, 5), (2, 8)):
            result = await fixture.action(action, pawn)
            assert result == APPROACH, result
            runtime.write_json(shared / f"b-stock-door-stage-{index}-{side}.json", identity)
            press = await message(shared / f"a-stock-door-press-{index}-{side}.json", matches, timeout=14)
            if press["result"] == PRESSED.decode():
                break
        assert press["result"] == PRESSED.decode(), press
        row = await wait_for(lambda: status_door(host, opens, version), "the authoritative settled hinge", timeout=8)
        version = row[native_stock_door.OBSERVED]

        def accepted_operation():
            found = [receipt for receipt in host.party["receipts"].get(character, ())
                     if receipt["id"] not in prior
                     and receipt.get("result", {}).get(native_stock_door.RESULT) == {"actor": ACTOR, "open": opens}]
            assert len(found) <= 1, found
            return found[0] if found else None

        receipt = await wait_for(accepted_operation, "the authenticated stock Interact door delta", timeout=4)
        delta = receipt["result"][native_stock_door.DELTA]
        assert delta["map"] == CROSSROADS and delta["epoch"] == identity["visit"]
        assert delta["doors"][ACTOR]["open"] is opens
        prior.add(receipt["id"])
        hinge = await sample(fixture, opens)
        assert hinge["collision"] == before["collision"]
        runtime.write_json(shared / f"b-stock-door-settled-{index}.json", {**identity, "hinge": hinge})
        projected = await message(shared / f"a-stock-door-settled-{index}.json", matches, timeout=13)
        same_hinge(hinge, projected["hinge"])
        operations.append({"id": receipt["id"], "version": version, "host": hinge, "guest": projected["hinge"],
                           "preview": projected["preview"]})
    assert math.dist(before["knob"], operations[0]["host"]["knob"]) > 30, operations
    same_hinge(before, operations[1]["host"])
    assert checkpoint(engine)["revision"] == baseline_revision
    runtime.write_json(shared / COMPLETE, {**identity, "pid": engine.pid, "actor": ACTOR, "baseline": before,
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


async def press_host_hinge(fixture, pawn, *, close_baseline=False):
    for action in (8, 5):
        approached = await fixture.action(action, pawn)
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

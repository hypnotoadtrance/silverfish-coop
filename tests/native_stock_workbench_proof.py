"""Use the authored Observatory workbench on the existing isolated co-op pair."""

import asyncio
import uuid

from tools.silverfish import runtime
from tools.silverfish.native_gold import valid_guid
from tools.silverfish.travel import OBSERVATORY

from ._native_resident_host_detached_save_fixture import fingerprint, message
from ._native_stock_guest_prop_proof_fixture import await_stock_guest_prop_approach


def _write(shared, stage, identity, **body):
    runtime.write_json(shared / f"stock-workbench-{stage}.json", {**identity, **body})


async def _read(shared, stage, identity, *, timeout=14):
    return await message(shared / f"stock-workbench-{stage}.json",
                         lambda row: all(row.get(key) == identity[key] for key in ("session", "visit", "map")),
                         timeout=timeout)


async def _action(fixture, action, argument, *, timeout=8):
    deadline = asyncio.get_running_loop().time() + timeout
    while True:
        raw = await fixture.action(action, argument)
        if (raw not in {b"zone_fixture_pause_lease_unavailable", b"door_fixture_guest_input_not_ready",
                        b"door_fixture_stock_input_not_ready"}
                and not raw.startswith(b"stock_workbench_waiting_")):
            return raw.decode("utf-8").split("\t")
        if asyncio.get_running_loop().time() >= deadline:
            raise AssertionError(f"Workbench action {action} stalled at {raw!r}")
        await asyncio.sleep(.075)


def _rows(fields):
    boards, scrap = fields
    assert boards in {"0", "1"}, fields
    rows = {}
    if scrap != "-":
        for entry in scrap.split(","):
            guid, units = entry.split(":")
            assert valid_guid(guid) and guid not in rows and units.isdigit() and int(units) > 0, fields
            rows[guid] = int(units)
    return {"board": int(boards), "scrap": rows}


async def prove_host_stock_workbench(shared, fixture, engine, identity, pawn, checkpoint):
    from ._native_stock_zone_travel_fixture import package_save_fingerprint

    assert identity["map"] == OBSERVATORY
    revision = checkpoint(engine)["revision"]
    saved = package_save_fingerprint(engine)
    payment = uuid.uuid4().hex.upper()
    argument = f"{pawn}|{payment}"
    for lane in range(4):
        tag, x, y, z, *raw = await _action(fixture, 180, argument)
        assert tag == "stock-workbench-staged", (tag, raw)
        baseline = _rows(raw)
        assert baseline["board"] == 1, baseline
        _write(shared, f"b-stage-{lane}", identity, payment=payment, approach=list(map(float, (x, y, z))),
               baseline=baseline)
        pressed = await _read(shared, f"a-pressed-{lane}", identity)
        assert pressed["payment"] == payment, pressed
        if pressed["stock_interact"]:
            break
    else:
        raise AssertionError("Stock Interact could not focus the Observatory Crafting Bench")
    guest = await _read(shared, "a-confirmed", identity)
    assert guest["payment"] == payment and guest["before"] == baseline, guest
    tag, *raw = await _action(fixture, 183, argument)
    assert tag == "stock-workbench-mirror", (tag, raw)
    mirror = _rows(raw)
    assert mirror == guest["after"], (mirror, guest)
    assert checkpoint(engine)["revision"] == revision and package_save_fingerprint(engine) == saved
    _write(shared, "b-proof", identity, verified=True, payment=payment, mirror=mirror, checkpoint_unchanged=True)


async def prove_guest_stock_workbench(shared, fixture, client, identity):
    assert identity["map"] == OBSERVATORY
    saved = fingerprint(client.bridge.process.profile)
    payment = None
    failed = False
    try:
        for lane in range(4):
            stage = await _read(shared, f"b-stage-{lane}", identity)
            assert valid_guid(stage["payment"]) and payment in (None, stage["payment"]), stage
            payment = stage["payment"]
            await await_stock_guest_prop_approach(client, stage["approach"])
            reply, = await _action(fixture, 181, payment)
            pressed = reply == "stock-workbench-interact"
            assert pressed or reply in {"door_fixture_guest_not_at_knob", "door_fixture_stock_focus_missed_exact_knob"}, reply
            _write(shared, f"a-pressed-{lane}", identity, payment=payment, stock_interact=pressed, stock_result=reply)
            if pressed:
                break
        else:
            raise AssertionError("The guest could not focus the stock Crafting Bench")
        tag, *raw = await _action(fixture, 182, payment)
        assert tag == "stock-workbench-confirmed", (tag, raw)
        before, after = _rows(raw[:2]), _rows(raw[2:])
        assert before == stage["baseline"] and after["board"] == 0, (before, after, stage)
        changed = {guid: units - before["scrap"].get(guid, 0) for guid, units in after["scrap"].items()
                   if units != before["scrap"].get(guid)}
        assert before["scrap"].keys() <= after["scrap"].keys() and list(changed.values()) == [1], (before, after)
        reward, = changed
        _write(shared, "a-confirmed", identity, payment=payment, reward=reward, before=before, after=after)
        witness = await _read(shared, "b-proof", identity)
        assert witness["payment"] == payment and witness["mirror"] == after, witness
    except BaseException:
        failed = True
        raise
    finally:
        if payment:
            try:
                assert await _action(fixture, 183, payment) == ["stock-workbench-closed"]
            except (AssertionError, RuntimeError, TimeoutError, OSError):
                if not failed:
                    raise
    assert fingerprint(client.bridge.process.profile) == saved
    _write(shared, "a-proof", identity, verified=True, payment=payment, reward=reward, after=after,
           stock_interact=True, stock_confirm=True, guest_files_unchanged=True)

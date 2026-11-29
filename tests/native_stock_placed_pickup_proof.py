"""Exercise placed pickup through stock F and the stock Nearby panel in one native pair."""

import asyncio

from tools.silverfish import native_loose_pickup, native_resident_placed_pickup, runtime
from tools.silverfish.native_gold import valid_guid
from tools.silverfish.travel import OBSERVATORY

from ._native_resident_host_detached_save_fixture import fingerprint, message, wait_for, worker_events
from ._native_stock_door_live_fixture import run_optional


STOCK_PLACED_PICKUP_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_PLACED_PICKUP_PROOF"
METHODS = (("f", 111, "stock-placed-fired"), ("nearby", 112, "stock-placed-nearby"))
APPROACH_ATTEMPTS = 4
APPROACH_MISS = {
    111: frozenset({
        b"stock_placed_waiting_interact\tdoor_fixture_guest_not_at_knob",
        b"stock_placed_waiting_interact\tdoor_fixture_stock_focus_missed_exact_knob",
    }),
    112: frozenset({b"stock_placed_waiting_nearby_card"}),
}
UNVERIFIED_INTERACT = frozenset({
    b"stock_placed_waiting_interact\tdoor_fixture_exact_press_not_recorded",
    b"stock_placed_waiting_interact\tdoor_fixture_input_owner_changed",
})


class ApproachMiss(AssertionError):
    """An exact stock precondition prevented any pickup input from being dispatched."""


def _input_condition(raw):
    tag, _, detail = raw.partition(b"\t")
    return tag + b"\t" + detail.partition(b"\t")[0] if tag == b"stock_placed_waiting_interact" else tag


def _matches(identity, row):
    return all(row.get(key) == identity[key] for key in ("session", "visit", "map", "character", "scope", "pawn"))


def _write(shared, name, identity, **fields):
    runtime.write_json(shared / f"{name}.json", {**identity, **fields})


async def _read(shared, name, identity, *, timeout=16):
    return await message(shared / f"{name}.json", lambda row: _matches(identity, row), timeout=timeout)


async def _action(fixture, action, argument, tag, columns, *, timeout=9, approach_misses=()):
    clock = asyncio.get_running_loop().time
    deadline = clock() + timeout
    while True:
        raw = await fixture.action(action, argument)
        condition = _input_condition(raw)
        assert condition not in UNVERIFIED_INTERACT, (action, argument, raw)
        if raw != b"zone_fixture_pause_lease_unavailable" and not raw.startswith(b"stock_placed_waiting_"):
            row = raw.decode("utf-8").split("\t")
            assert len(row) == columns and row[0] == tag, (action, argument, row)
            return row[1:]
        if clock() >= deadline:
            if condition in approach_misses:
                raise ApproachMiss(raw.decode("ascii"))
            raise AssertionError(f"Placed pickup fixture action {action} stalled with {raw!r}")
        await asyncio.sleep(.075)


async def _view(fixture, source, class_path, pawn="local"):
    observed, observed_class, visible, items = await _action(
        fixture, 113, f"{source}|{pawn}", "stock-placed-view", 5,
    )
    assert (observed, observed_class) == (source, class_path) and visible in {"0", "1"}, (
        observed, observed_class, visible,
    )
    rows = {}
    if items != "-":
        for value in items.split(","):
            guid, amount = value.split(":", 1)
            units = int(amount)
            assert valid_guid(guid) and guid not in rows and str(units) == amount, items
            rows[guid] = units
    return {"visible": visible == "1", "items": rows}


async def _retired(fixture, source, class_path, pawn="local", *, settlement=None):
    observed = None
    try:
        async with asyncio.timeout(9):
            while True:
                observed = await _view(fixture, source, class_path, pawn)
                if not observed["visible"] and (settlement is None or observed["items"] == settlement):
                    return observed
                await asyncio.sleep(.1)
    except TimeoutError as error:
        raise AssertionError(f"Placed pickup {source} did not settle on {pawn}: {observed!r}") from error


def _delta(before, after, guid, outcome):
    assert valid_guid(guid) and guid in after, (before, after, guid, outcome)
    if outcome == "claimed":
        assert guid not in before and after == {**before, guid: after[guid]}, (before, after, guid)
        return {"before": None, "after": after[guid]}
    assert outcome == "merged" and guid in before and before[guid] < after[guid], (before, after, guid, outcome)
    assert after == {**before, guid: after[guid]}, (before, after, guid)
    return {"before": before[guid], "after": after[guid]}


def _current_guest(client, identity):
    return (client.host_session, client.zone_epoch, client.last_game.get("map"), client.last_game.get("save_scope"),
            client.last_game.get("state"), client.last_game.get("pawns", {}).get("local", {}).get("name")) == (
        identity["session"], identity["visit"], identity["map"], identity["scope"], "connected", identity["pawn"],
    )


async def _close_nearby(fixture, source, class_path):
    result = await _action(fixture, 112, f"{source}|close", "stock-placed-nearby-closed", 3)
    assert result == [source, class_path], result


async def _guest_case(shared, fixture, client, identity, method, action, event):
    assert _current_guest(client, identity)
    before_files = fingerprint(client.bridge.process.profile)
    part = f"stock-placed-pickup-{method}"
    target = None
    misses = []
    failure = None
    try:
        for attempt in range(1, APPROACH_ATTEMPTS + 1):
            staged = await _read(shared, f"b-{part}-stage-{attempt}", identity)
            source, class_path = staged["source"], staged["class_path"]
            native_resident_placed_pickup.target(identity["visit"], source, class_path)
            assert staged["attempt"] == attempt and (target is None or target == (source, class_path)), staged
            target = source, class_path
            local = await _view(fixture, source, class_path)
            assert _current_guest(client, identity) and local == staged["guest_before"] and local["visible"], (local, staged)
            try:
                press = await _action(fixture, action, source, event, 3, timeout=2.5,
                                      approach_misses=APPROACH_MISS[action])
                assert press == [source, class_path], press
            except ApproachMiss as error:
                misses.append(str(error))
                if action == 112:
                    await _close_nearby(fixture, source, class_path)
                assert fingerprint(client.bridge.process.profile) == before_files
                _write(shared, f"a-{part}-input-{attempt}", identity, attempt=attempt, source=source,
                       class_path=class_path, pressed=False, reason=misses[-1])
                continue
            _write(shared, f"a-{part}-input-{attempt}", identity, attempt=attempt, source=source,
                   class_path=class_path, pressed=True)
            break
        else:
            raise ApproachMiss(f"{method} could not reach stock pickup input after {len(misses)} approaches: {misses}")

        host = await _read(shared, f"b-{part}-settled", identity)
        assert (host["source"], host["class_path"], host["attempt"]) == (source, class_path, attempt), host
        receipt = host["receipt"]
        assert (receipt["actor"], receipt["class_path"], receipt["owner"], receipt["epoch"]) == (
            source, class_path, identity["character"], identity["visit"],
        ), receipt

        def projection():
            rows = [row for row in worker_events(client.control)
                    if row.get("operation_id") == receipt["operation_id"]]
            error = next((row for row in rows if row["event"] in {
                "interaction_rejected", "native_resident_placed_pickup_reply_unmatched",
            }), None)
            assert error is None, error
            return next((row for row in rows if row["event"] == "native_pickup_inventory_applied"), None)

        applied = await wait_for(projection, f"the guest's exact typed placed pickup {method} row", timeout=10)
        guid, outcome = receipt["guid"], receipt["status"]
        assert applied["guid"] == guid and applied["outcome"] == ("merged" if outcome == "merged" else "added"), applied
        assert applied["item_bytes"] > 0, applied
        stock = await _retired(fixture, source, class_path, settlement=host["guest_after"]["items"])
        change = _delta(local["items"], stock["items"], guid, outcome)
        assert change == host["change"] and _current_guest(client, identity), (change, host)
    except BaseException as error:
        failure = error
        raise
    finally:
        if action == 112 and target is not None:
            try:
                await _close_nearby(fixture, *target)
            except (AssertionError, OSError, RuntimeError, ValueError) as cleanup:
                if failure is None:
                    raise
                failure.add_note(f"Stock Nearby cleanup failed: {cleanup!r}")
    assert fingerprint(client.bridge.process.profile) == before_files, "Placed pickup changed the guest's save files"
    _write(shared, f"a-{part}-observed", identity, verified=True, source=source, class_path=class_path,
           approaches=attempt, viewpoint_misses=misses, local_before=local, local_after=stock,
           typed_projection=applied, change=change)


def _current_host(host, identity):
    return (host.last_game.get("state"), host.last_game.get("map"), host.zone_epoch) == (
        "hosting", identity["map"], identity["visit"],
    )


async def _host_case(shared, fixture, engine, host, identity, character, pawn, checkpoint, method, action, sources):
    assert _current_host(host, identity)
    revision = checkpoint(engine)["revision"]
    before_files = fingerprint(engine.profile, engine.session_directory)
    part = f"stock-placed-pickup-{method}"
    target = None
    original_views = None
    misses = []
    for attempt in range(1, APPROACH_ATTEMPTS + 1):
        source, class_path = await _action(fixture, 110, f"{method}|{pawn}", "stock-placed-staged", 3)
        native_resident_placed_pickup.target(identity["visit"], source, class_path)
        if target is None:
            assert source not in sources, (source, sources)
            sources.add(source)
            target = source, class_path
        assert target == (source, class_path) and _current_host(host, identity), target
        local = await _view(fixture, source, class_path)
        guest = await _view(fixture, source, class_path, pawn)
        assert local["visible"] and guest["visible"], (local, guest)
        if original_views is None:
            original_views = local, guest
        assert original_views == (local, guest), (original_views, local, guest)
        _write(shared, f"b-{part}-stage-{attempt}", identity, attempt=attempt, source=source, class_path=class_path,
               guest_before=guest, host_before=local)
        pressed = await _read(shared, f"a-{part}-input-{attempt}", identity)
        assert (pressed["attempt"], pressed["source"], pressed["class_path"]) == (attempt, source, class_path), pressed
        if pressed["pressed"] is True:
            break
        assert pressed["pressed"] is False and _input_condition(pressed["reason"].encode("ascii")) in APPROACH_MISS[action], pressed
        misses.append(pressed["reason"])
        assert checkpoint(engine)["revision"] == revision
        assert fingerprint(engine.profile, engine.session_directory) == before_files
    else:
        raise ApproachMiss(f"{method} could not reach stock pickup input after {len(misses)} approaches: {misses}")

    def settlement():
        claims = [row for row in worker_events(host.control)
                  if row["event"] == "native_resident_placed_pickup_claimed" and row.get("actor") == source
                  and row.get("epoch") == identity["visit"]]
        assert len(claims) <= 1, claims
        return claims[0] if claims else None

    receipt = await wait_for(settlement, f"the single native placed pickup {method} receipt", timeout=15)
    assert (receipt["map"], receipt["class_path"], receipt["owner"]) == (OBSERVATORY, class_path, character), receipt
    assert receipt["mode"] in (0, 2), receipt
    fields = host.party[native_loose_pickup.STATE][source]
    assert all(fields[key] == receipt[key] for key in ("actor", "class_path", "map", "epoch", "owner", "mode", "guid")), (
        fields, receipt,
    )
    local_after = await _retired(fixture, source, class_path)
    guest_after = await _retired(fixture, source, class_path, pawn)
    assert local_after["items"] == local["items"], (local, local_after)
    change = _delta(guest["items"], guest_after["items"], receipt["guid"], receipt["status"])
    assert checkpoint(engine)["revision"] == revision
    assert fingerprint(engine.profile, engine.session_directory) == before_files, "Placed pickup wrote a host save"
    _write(shared, f"b-{part}-settled", identity, attempt=attempt, source=source, class_path=class_path,
           receipt=receipt, guest_after=guest_after, change=change)
    projected = await _read(shared, f"a-{part}-observed", identity)
    assert projected["verified"] is True and projected["local_after"] == guest_after, projected
    assert projected["typed_projection"]["operation_id"] == receipt["operation_id"], projected
    assert _current_host(host, identity), host.last_game
    assert checkpoint(engine)["revision"] == revision and fingerprint(engine.profile, engine.session_directory) == before_files
    _write(shared, f"b-{part}-observed", identity, verified=True, source=source, class_path=class_path,
           approaches=attempt, viewpoint_misses=misses, host_before=local, host_after=local_after,
           guest_before=guest, guest_after=guest_after, receipt=receipt, change=change)


async def _case_result(shared, identity, side, method, run):
    name = f"placed-pickup-{method}"
    await run_optional(shared, identity, side, run, name=name, area=OBSERVATORY, timeout=33)
    outcome = await _read(shared, f"{side}-stock-{name}-outcome", identity)
    proof = await _read(shared, f"{side}-stock-{name}-observed", identity) if outcome["verified"] else outcome
    return {key: value for key, value in proof.items() if key not in identity}


def _finish(shared, identity, side, cases, **guards):
    count = sum(result["verified"] is True for result in cases.values())
    complete = count == len(METHODS) and all(guards.values())
    _write(shared, f"{side}-stock-placed-pickup-proof", identity, verified=complete, cases=cases,
           verified_count=count, attempted_count=len(cases), **guards)
    if not complete:
        raise AssertionError(f"Placed pickup verified {count}/{len(METHODS)} methods with {guards}")


async def prove_guest_placed_pickup(shared, fixture, client, identity):
    assert identity["map"] == OBSERVATORY and _current_guest(client, identity)
    before_files = fingerprint(client.bridge.process.profile)
    cases = {}
    for method, action, event in METHODS:
        cases[method] = await _case_result(
            shared, identity, "a", method, _guest_case(shared, fixture, client, identity, method, action, event),
        )
    _finish(shared, identity, "a", cases, guest_files_unchanged=fingerprint(client.bridge.process.profile) == before_files)


async def prove_host_placed_pickup(shared, fixture, engine, host, identity, character, pawn, checkpoint):
    assert identity["map"] == OBSERVATORY and host.resident_native_host and identity["character"] == character
    revision = checkpoint(engine)["revision"]
    before_files = fingerprint(engine.profile, engine.session_directory)
    sources = set()
    cases = {}
    for method, action, _ in METHODS:
        try:
            cases[method] = await _case_result(
                shared, identity, "b", method,
                _host_case(shared, fixture, engine, host, identity, character, pawn, checkpoint, method, action, sources),
            )
        finally:
            if method == "nearby" and _current_host(host, identity):
                await _action(fixture, 110, f"nearby-restore|{pawn}", "stock-placed-board-restored", 1, timeout=3)
    _finish(shared, identity, "b", cases,
            host_files_unchanged=fingerprint(engine.profile, engine.session_directory) == before_files,
            checkpoint_unchanged=checkpoint(engine)["revision"] == revision)

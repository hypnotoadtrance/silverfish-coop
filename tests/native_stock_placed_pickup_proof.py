"""Exercise placed pickup through stock F and the stock Nearby panel in one native pair."""

import asyncio
import math
import time
import uuid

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


async def _view(fixture, source, class_path, pawn="local", *, argument=None):
    observed, observed_class, visible, items = await _action(
        fixture, 113, argument or f"{source}|{pawn}", "stock-placed-view", 5,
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


async def _timed_action(fixture, verb, *, control=False):
    prefix = "timed-control-" if control else "timed-"
    report = "observed" if verb == "observe" else verb
    return await _action(fixture, 113, prefix + verb, "stock-placed-timed-" + report,
                         4 if verb == "observe" else 1, timeout=14)


async def prove_host_streamed_timed(shared, fixture, engine, host, identity, checkpoint, *, claim=False):
    files = fingerprint(engine.profile, engine.session_directory)
    revision = checkpoint(engine)["revision"]
    await _timed_action(fixture, "load")
    await _timed_action(fixture, "activate")
    source, class_path, visible = await _timed_action(fixture, "observe")
    assert visible == "true", source
    state = host.resident_placed_pickups
    try:
        await wait_for(lambda: state._stock_respawns.get(source) == (class_path, True),
                       "the host's initial timed pickup availability", timeout=12)
    except AssertionError as error:
        error.add_note(repr((source, class_path, state._stock_revision, state._stock_respawns.get(source),
                             host.last_game.get(native_resident_placed_pickup.RESPAWN_REVISION))))
        raise
    sample = state._stock_revision
    _write(shared, "b-timed-pickup-in-room", identity, source=source, class_path=class_path)
    await _read(shared, "a-timed-pickup-in-room", identity, timeout=25)

    await _timed_action(fixture, "unload")
    await _timed_action(fixture, "unloaded")
    await _timed_action(fixture, "load", control=True)
    await _timed_action(fixture, "activate", control=True)
    control, control_class, visible = await _timed_action(fixture, "observe", control=True)
    assert control != source and visible == "true", (control, source)
    await wait_for(lambda: state._stock_revision > sample and state._stock_respawns.get(control) == (control_class, True),
                   "the refreshed census from the separate room", timeout=12)
    assert state._stock_respawns.get(source) == (class_path, True), state._stock_respawns.get(source)
    assert source not in state.frame(host)["items"]
    _write(shared, "b-timed-pickup-host-unloaded", identity, source=source, control=control,
           stock_revision=state._stock_revision, observed_at=time.monotonic())
    guest = await _read(shared, "a-timed-pickup-host-unloaded", identity, timeout=20)
    assert guest["source"] == source and guest["visible"] and guest["verified"]
    if claim:
        pressed = await _read(shared, "a-timed-pickup-claimed", identity, timeout=42)
        records = [event for event in worker_events(host.control)
                   if event.get("event") == "native_resident_placed_pickup_claimed" and event.get("actor") == source]
        receipt, = records
        assert (receipt["class_path"], receipt["owner"], receipt["mode"], receipt["operation_id"], receipt["guid"]) == (
            class_path, identity["character"], 1, pressed["operation"], pressed["guid"]), receipt
        await _timed_action(fixture, "unloaded")
        assert state.frame(host)["items"].get(source) == class_path
        await _timed_action(fixture, "reload")
        await _timed_action(fixture, "activate")
        assert await _timed_action(fixture, "observe") == [source, class_path, "false"]
        assert await _timed_action(fixture, "observe", control=True) == [control, control_class, "true"]
        _write(shared, "b-timed-pickup-claim-verified", identity, source=source, guid=receipt["guid"],
               operation=receipt["operation_id"], verified=True, hidden_on_host_reload=True)
    assert fingerprint(engine.profile, engine.session_directory) == files and checkpoint(engine)["revision"] == revision


async def prove_guest_streamed_timed(shared, fixture, client, identity, *, claim=False):
    files = fingerprint(client.bridge.process.profile)
    await _timed_action(fixture, "load")
    await _timed_action(fixture, "activate")
    expected = await _read(shared, "b-timed-pickup-in-room", identity, timeout=25)
    baseline = [expected["source"], expected["class_path"], "true"]
    assert await _timed_action(fixture, "observe") == baseline
    _write(shared, "a-timed-pickup-in-room", identity, source=baseline[0])
    changed = await _read(shared, "b-timed-pickup-host-unloaded", identity, timeout=30)

    def published():
        key = native_resident_placed_pickup.FRAME
        frame = client.gameplay_snapshots.read_only_section(key, client.gameplay.get(key))
        if frame and frame.get("epoch") == identity["visit"] and client.gameplay_seen >= changed["observed_at"]:
            return frame
        return None

    # Observe a new snapshot in the same visit before checking the local stock actor.
    frame = await wait_for(published, "a post-unload stock snapshot", timeout=10)
    assert baseline[0] not in frame["items"]
    assert await _timed_action(fixture, "observe") == baseline
    assert fingerprint(client.bridge.process.profile) == files
    _write(shared, "a-timed-pickup-host-unloaded", identity, source=baseline[0], visible=True, verified=True)
    if not claim:
        return

    source, class_path, _ = baseline
    before = await _view(fixture, source, class_path, argument="timed-view")
    assert before["visible"]
    for _ in range(APPROACH_ATTEMPTS):
        await _timed_action(fixture, "approach")
        try:
            assert await _action(fixture, 113, "timed-press", "stock-placed-fired", 3,
                                 timeout=2, approach_misses=APPROACH_MISS[111]) == [source, class_path]
        except ApproachMiss:
            continue
        break
    else:
        raise ApproachMiss("The guest did not reach the timed pickup with stock Interact")

    revealed = {}

    async def check_backpack():
        deadline = asyncio.get_running_loop().time() + 14
        while asyncio.get_running_loop().time() < deadline:
            current = await _view(fixture, source, class_path, argument="timed-view")
            revealed.update(current)
            if not current["visible"] and sum(current["items"].values()) == sum(before["items"].values()) + 3:
                return current
            await asyncio.sleep(.12)
        raise AssertionError(f"The unloaded timed pickup never reached the stock backpack: {before!r} -> {revealed!r}")

    after = await check_backpack()
    guid, = (item for item, units in after["items"].items() if units - before["items"].get(item, 0) == 3)
    applied = await wait_for(lambda: next((event for event in worker_events(client.control)
        if event.get("event") == "native_pickup_inventory_applied" and event.get("guid") == guid), None),
        "the retained pickup receipt entering the guest's backpack", timeout=8)
    operation = applied["operation_id"]
    target = native_resident_placed_pickup.target(identity["visit"], source, class_path)
    replay = await client.gameplay_action(native_resident_placed_pickup.ACTION, operation, target)
    assert replay[native_loose_pickup.PROOF]["guid"] == guid
    try:
        await client.gameplay_action(native_resident_placed_pickup.ACTION, uuid.uuid4().hex, target)
    except ValueError as error:
        assert str(error) == "native_placed_pickup_already_claimed", error
    else:
        raise AssertionError("A second operation collected the same unloaded timed pickup")
    assert await _view(fixture, source, class_path, argument="timed-view") == after
    assert fingerprint(client.bridge.process.profile) == files
    _write(shared, "a-timed-pickup-claimed", identity, source=source, guid=guid, operation=operation,
           units=3, verified=True, replayed_once=True)
    result = await _read(shared, "b-timed-pickup-claim-verified", identity, timeout=28)
    assert result["guid"] == guid and result["hidden_on_host_reload"]


QUEST_SOURCE = (f"{OBSERVATORY}|/Game/Classes/Maps/Maps_SafeZones/"
                "CoopQuestSublevel.Shop_Smuggler_P:PersistentLevel.Case_HandOff_01_C_1")
QUEST_CLASS = "/Game/Classes/Items/Key_Items/Case_HandOff_01.Case_HandOff_01_C"


async def _quest_action(fixture, verb):
    return await _action(fixture, 113, f"quest-{verb}", f"stock-placed-quest-{verb}", 1, timeout=12)


async def _quest_position(fixture, *, target=None, hidden=None):
    deadline = asyncio.get_running_loop().time() + 12
    while True:
        hidden_flag, collision, mode, *axes = await _action(
            fixture, 113, "quest-observe", "stock-placed-quest-observed", 7,
        )
        position = list(map(float, axes))
        matches_pose = target is None or math.dist(position, target) < .05
        matches_state = hidden is None or (hidden_flag, collision) == (
            ("true", "false") if hidden else ("false", "true")
        )
        if matches_pose and matches_state and (hidden is None or mode in {"0", "2"}):
            return position
        assert asyncio.get_running_loop().time() < deadline, (position, target, hidden_flag, collision, mode)
        await asyncio.sleep(.12)


async def prove_host_streamed_quest(shared, fixture, engine, host, identity, checkpoint):
    revision = checkpoint(engine)["revision"]
    files = fingerprint(engine.profile, engine.session_directory)
    await _quest_action(fixture, "load")
    try:
        await _quest_position(fixture)
        await _read(shared, "a-quest-ready", identity, timeout=20)
        await _quest_action(fixture, "activate")

        def census():
            return host.last_game.get(native_loose_pickup.QUEST_SOURCES)

        def row():
            return (census() or {}).get(QUEST_SOURCE)

        try:
            placed = await wait_for(row, "the streamed pickup for a quest with two objectives", timeout=14)
        except AssertionError as error:
            error.add_note(f"Host quest census {census()!r}")
            raise
        assert (placed["quest"], placed["class_path"]) == ("Clct_HandOff_01", QUEST_CLASS), placed
        _write(shared, "b-quest-projected", identity, position=placed["transform"]["position"])
        await _read(shared, "a-quest-unloaded", identity, timeout=20)
        await _quest_action(fixture, "hide")
        await _quest_action(fixture, "hidden")
        await wait_for(lambda: isinstance(rows := census(), dict) and QUEST_SOURCE not in rows,
                       "the host census withdrawing the streamed pickup", timeout=12)
        _write(shared, "b-quest-withdrawn", identity)
        await _read(shared, "a-quest-cleared", identity, timeout=24)
        await _quest_action(fixture, "show")
        await _quest_position(fixture)
        await _quest_action(fixture, "author")
        for attempt in range(1, APPROACH_ATTEMPTS + 1):
            await _quest_action(fixture, "stage")
            position = await _quest_position(fixture, hidden=False)
            await wait_for(lambda: row() and math.dist(row()["transform"]["position"], position) < .05,
                           "the host staging the exact briefcase", timeout=12)
            _write(shared, f"b-quest-stage-{attempt}", identity, position=position)
            pressed = await _read(shared, f"a-quest-press-{attempt}", identity, timeout=18)
            if pressed["pressed"]:
                break
        else:
            raise ApproachMiss("No safe approach could reach the streamed stock pickup")

        def receipt():
            events = [event for event in worker_events(host.control)
                      if event["event"] == "native_resident_placed_pickup_claimed"
                      and event.get("actor") == QUEST_SOURCE and event.get("epoch") == identity["visit"]]
            assert len(events) <= 1, events
            return events[0] if events else None

        claim = await wait_for(receipt, "the single settled streamed quest pickup", timeout=14)
        assert (claim["owner"], claim["mode"], claim["status"], claim["quest"], claim["class_path"]) == (
            identity["character"], 2, "claimed", "Clct_HandOff_01", QUEST_CLASS,
        ), claim
        await _quest_position(fixture, hidden=True)
        _write(shared, "b-quest-claimed", identity, guid=claim["guid"])
        guest = await _read(shared, "a-quest-verified", identity, timeout=18)
        assert guest["guid"] == claim["guid"] and receipt() == claim
    finally:
        await _quest_action(fixture, "cleanup")
        await _quest_action(fixture, "unload")
    assert checkpoint(engine)["revision"] == revision and fingerprint(engine.profile, engine.session_directory) == files
    _write(shared, "b-stock-streamed-quest-proof", identity, verified=True, guid=claim["guid"], attempts=attempt)


async def prove_guest_streamed_quest(shared, fixture, client, identity):
    files = fingerprint(client.bridge.process.profile)
    await _quest_action(fixture, "load")
    try:
        baseline = await _quest_position(fixture)
        await _quest_action(fixture, "author")
        _write(shared, "a-quest-ready", identity)
        placed = await _read(shared, "b-quest-projected", identity, timeout=20)
        assert math.dist(baseline, placed["position"]) > 100, (baseline, placed)
        await _quest_position(fixture, target=placed["position"], hidden=False)
        view = client.resident_placed_pickup_view
        _, first_projection, lease = await wait_for(
            lambda: view._quest_placements.get(QUEST_SOURCE), "the first streamed quest lease", timeout=3,
        )
        assert type(lease) is int and lease > 0
        clock = asyncio.get_running_loop().time
        deadline = clock() + 3.
        while clock() < deadline:
            hidden, collision, mode, *axes = await _action(
                fixture, 113, "quest-observe", "stock-placed-quest-observed", 7,
            )
            assert (hidden, collision) == ("false", "true") and mode in {"0", "2"}
            assert math.dist(list(map(float, axes)), placed["position"]) < .05
            assert view._quest_placements[QUEST_SOURCE][2] == lease
            await asyncio.sleep(.18)
        assert view._quest_placements[QUEST_SOURCE][1] > first_projection
        await _quest_action(fixture, "unload")
        await _quest_action(fixture, "unloaded")
        _write(shared, "a-quest-unloaded", identity)
        await _read(shared, "b-quest-withdrawn", identity, timeout=18)
        await wait_for(lambda: QUEST_SOURCE not in view._quest_placements,
                       "the acknowledged clear after the guest level unloaded", timeout=12)
        reply = await client.bridge.command(
            native_resident_placed_pickup.VIEW, identity["session"], identity["visit"], identity["scope"],
            OBSERVATORY, identity["pawn"], "-", "-", native_resident_placed_pickup.QUEST_RENEW, str(lease),
            timeout=1., update_status=False,
        )
        assert reply == {"status": "renewed", "leases": []}, reply
        await _quest_action(fixture, "reload")
        await _quest_position(fixture)
        await _quest_action(fixture, "author")
        reloaded = await _quest_position(fixture, hidden=True)
        assert math.dist(reloaded, placed["position"]) > 100, (reloaded, placed)
        before = await _view(fixture, QUEST_SOURCE, QUEST_CLASS, argument="quest-view")
        _write(shared, "a-quest-cleared", identity)

        for attempt in range(1, APPROACH_ATTEMPTS + 1):
            staged = await _read(shared, f"b-quest-stage-{attempt}", identity)
            await _quest_position(fixture, target=staged["position"], hidden=False)
            assert _current_guest(client, identity)
            await _quest_action(fixture, "approach")
            try:
                pressed = await _action(fixture, 113, "quest-press", "stock-placed-fired", 3,
                                        timeout=2.5, approach_misses=APPROACH_MISS[111])
                assert pressed == [QUEST_SOURCE, QUEST_CLASS], pressed
            except ApproachMiss:
                _write(shared, f"a-quest-press-{attempt}", identity, pressed=False)
                continue
            _write(shared, f"a-quest-press-{attempt}", identity, pressed=True)
            break
        else:
            raise ApproachMiss("The guest never reached the stock streamed pickup input")
        claim = await _read(shared, "b-quest-claimed", identity, timeout=20)
        guid = claim["guid"]
        await wait_for(lambda: any(row["event"] == "native_pickup_inventory_applied" and row.get("guid") == guid
                                   for row in worker_events(client.control)),
                       "the quest pickup entering the guest's stock backpack", timeout=12)
        await _quest_position(fixture, hidden=True)
        after = await _view(fixture, QUEST_SOURCE, QUEST_CLASS, argument="quest-view")
        assert not after["visible"], after
        stored_units = _delta(before["items"], after["items"], guid, "claimed")["after"]
        # The stock non-stacking briefcase stores zero ammunition for one item.
        assert max(1, stored_units) == 1, (guid, stored_units)
        assert _current_guest(client, identity) and fingerprint(client.bridge.process.profile) == files
        _write(shared, "a-quest-verified", identity, guid=guid, stored_units=stored_units)
    finally:
        await _quest_action(fixture, "unload")
    _write(shared, "a-stock-streamed-quest-proof", identity, verified=True, guid=guid,
           cleared_unloaded=True, lease_renewed=True, cleared_lease_rejected=True)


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

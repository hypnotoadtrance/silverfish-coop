"""Verify an Observatory stock sleep selection in the running private native pair."""

import asyncio
import math
import uuid

from tools.silverfish import native_blue, native_resident_transport, native_rest, runtime

from ._native_resident_host_detached_save_fixture import fingerprint, message, wait_for, worker_events


STOCK_REST_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_REST_PROOF"
REST_STAGED = "b-stock-rest-staged.json"
GUEST_DENIED = "a-stock-rest-denied.json"
HOST_SELECTED = "b-stock-rest-selected.json"
HOST_REST = "b-stock-rest-committed.json"
GUEST_CLOCK = "a-stock-rest-clock.json"
REST_PROOF = "b-stock-rest-proof.json"
TICKS_PER_SECOND = 10_000_000
HOURS = 1
RETRY = {b"zone_fixture_pause_lease_unavailable", b"stock_rest_waiting_bed_approach",
         b"stock_rest_waiting_guest_clock", b"stock_rest_fixture_stream_loading"}


def _scenario(shared, streamed, spawned):
    if streamed:
        return (lambda name: shared / name.replace("stock-rest", "stock-streamed-rest")), 130
    if spawned:
        return (lambda name: shared / name.replace("stock-rest", "stock-runtime-rest")), 0
    return (lambda name: shared / name), 0


def _same_visit(identity, row):
    return all(row.get(key) == identity[key] for key in ("session", "visit", "map"))


async def _fixture(fixture, action, tag, fields, *arguments):
    reply = None
    try:
        async with asyncio.timeout(8):
            while True:
                reply = await fixture.action(action, *arguments)
                if reply not in RETRY:
                    break
                await asyncio.sleep(.1)
    except TimeoutError as error:
        raise AssertionError(f"Stock rest action {action} stalled with {reply!r}") from error
    data = reply.decode("utf-8").splitlines()[0].split("\t") if reply else []
    assert len(data) == fields and data[0] == tag, (action, reply)
    return data


def _guest_world_clock(reply, visit):
    rows = reply.decode("utf-8").splitlines()
    assert len(rows) == 2, reply
    tag, raw = rows[0].split("\t")
    assert tag == "stock-rest-clock" and int(raw) >= 0, reply
    fields = rows[1].split("\t")
    assert fields[:3] == ["native-world-view", "applied", native_rest.OBSERVATORY] and fields[4] == visit, reply
    projection = runtime._parse_world_view(fields, "connected")
    assert projection["save_unchanged"] is True, projection
    seconds = projection["game_seconds"]
    minutes = int(seconds) // 60
    assert seconds >= 0 and projection["clock_text"] == f"{minutes // 60 % 24}:{minutes % 60:02}", projection
    return {"seconds": seconds, "clock_text": projection["clock_text"], "sequence": projection["sequence"],
            "raw_saved_ticks": int(raw)}


def _projected_clock(worker, visit, after):
    view = worker.last_game.get("native_world_view", {})
    if ((view.get("mode"), view.get("map"), view.get("epoch"), view.get("save_unchanged")) ==
            ("applied", native_rest.OBSERVATORY, visit, True) and view.get("game_seconds", -1) >= after - .25):
        return view
    return None


async def prove_guest_stock_rest(shared, fixture, identity, client, *, streamed=False, spawned=False):
    assert identity["map"] == native_rest.OBSERVATORY
    before = fingerprint(client.bridge.process.profile)
    path, action_offset = _scenario(shared, streamed, spawned)
    args = ("runtime",) if spawned else ()
    actor = native_rest.ACTOR
    if streamed:
        _, actor = await _fixture(fixture, 218, "stock-rest-stream-loaded", 2)
        runtime.write_json(path("a-stock-rest-loaded.json"), {**identity, "actor": actor})
    if spawned:
        _, actor = await _fixture(fixture, 84, "stock-rest-runtime-loaded", 2, *args)
        runtime.write_json(path("a-stock-rest-loaded.json"), {**identity, "actor": actor})
    staged = await message(path(REST_STAGED), lambda row: _same_visit(identity, row), timeout=18)
    if not spawned:
        assert staged["actor"] == actor, staged
    scope = staged["proof"]
    matches = lambda row: _same_visit(identity, row) and row.get("proof") == scope
    denied = await _fixture(fixture, 85 + action_offset, "stock-rest-guest-denied", 4, *args)
    assert int(denied[1]) == int(denied[2]) and denied[3] != actor, denied
    runtime.write_json(path(GUEST_DENIED), {
        **identity, "proof": scope, "pre_rest_ticks": int(denied[1]), "stock_screen_denied": True,
        "additional_bed_denied": denied[3],
    })
    committed = await message(path(HOST_REST), matches, timeout=15)
    after = committed["after"]
    await wait_for(lambda: _projected_clock(client, identity["visit"], after),
                   "the new stock rest time in the active guest projection", timeout=10)
    projected = _guest_world_clock(await fixture.action(87 + action_offset, *args), identity["visit"])
    assert projected["seconds"] >= after - .25, (projected, committed)
    assert fingerprint(client.bridge.process.profile) == before, "Guest rest wrote to the private save files"
    runtime.write_json(path(GUEST_CLOCK), {
        **identity, "proof": scope, "verified": True, "clock": projected, "guest_files_unchanged": True,
    })


async def prove_host_stock_rest(shared, fixture, identity, guest_pawn, checkpoint, engine, host, *,
                                streamed=False, spawned=False):
    assert identity["map"] == native_rest.OBSERVATORY and host.resident_native_host
    baseline = checkpoint(engine)
    before_revision = baseline["revision"]
    proof_id = uuid.uuid4().hex
    path, action_offset = _scenario(shared, streamed, spawned)
    args = ("runtime",) if spawned else ()
    actor, bed = native_rest.ACTOR, native_rest.BED
    if streamed:
        _, actor = await _fixture(fixture, 218, "stock-rest-stream-loaded", 2)
        remote = await message(path("a-stock-rest-loaded.json"), lambda row: _same_visit(identity, row), timeout=12)
        assert remote["actor"] == actor and "/CoopRestSublevel." in actor, remote
        _, bed, _ = native_blue.bed_actor(identity["map"], actor)
        assert bed.startswith("/") and bed == actor.partition(" ")[2]
    if spawned:
        _, actor = await _fixture(fixture, 84, "stock-rest-runtime-loaded", 2, *args)
        await message(path("a-stock-rest-loaded.json"), lambda row: _same_visit(identity, row), timeout=12)
        bed = "start:PlayerStart_4"
    staged = await _fixture(fixture, 84 + action_offset, "stock-rest-staged", 3,
                            f"runtime|{guest_pawn}" if spawned else guest_pawn)
    assert int(staged[1]) > 0 and staged[2] == actor, staged
    expected_pawn = host.last_game["pawns"]["local"]["name"]
    assert checkpoint(engine)["revision"] == before_revision
    prior_events = worker_events(host.control)
    prior_revisions = {row.get("revision") for row in prior_events if row["event"] == "native_rest_checkpoint"}
    prior_denials = {row.get("operation_id") for row in prior_events if row["event"] == "native_rest_input_denied"}
    runtime.write_json(path(REST_STAGED), {**identity, "proof": proof_id, "actor": actor})
    matches = lambda row: _same_visit(identity, row) and row.get("proof") == proof_id

    denied = await message(path(GUEST_DENIED), matches, timeout=12)
    assert denied["stock_screen_denied"] is True and denied["additional_bed_denied"] != actor
    assert checkpoint(engine)["revision"] == before_revision
    selected = await _fixture(fixture, 86 + action_offset, "stock-rest-confirmed", 7, *args)
    _, hours, before, after, decision, selected_actor, host_pawn = selected
    assert int(hours) == HOURS and int(before) == int(after) >= int(staged[1]), selected
    assert (decision, selected_actor, host_pawn) == ("selected", actor, expected_pawn), selected
    runtime.write_json(path(HOST_SELECTED), {
        **identity, "proof": proof_id, "hours": int(hours), "native_decision": decision,
        "stock_ticks_before": int(before), "stock_ticks_after": int(after), "actor": actor, "host_pawn": host_pawn,
    })

    def completed():
        events = worker_events(host.control)
        denials = [row for row in events if row["event"] == "native_rest_input_denied"
                   and row.get("operation_id") not in prior_denials]
        assert not denials, ("The host worker refused the selected stock rest", denials)
        return [row for row in events if row["event"] == "native_rest_checkpoint"
                and row.get("revision") not in prior_revisions]

    rows = await wait_for(completed, "one normal checkpoint from the stock SleepScreen", timeout=12)
    assert len(rows) == 1, rows
    rest = rows[0]
    ready = [row for row in worker_events(host.control)[len(prior_events):]
             if row["event"] == "native_departure_reports_checked" and row.get("kind") == "rest"
             and row.get("epoch") == identity["visit"]]
    assert len(ready) == 1 and ready[0]["awaiting"] == 0 and ready[0]["time_unix"] <= rest["time_unix"], (ready, rest)
    assert (rest["map"], rest["actor"], rest["bed"], rest["hours"], rest["revision"]) == (
        identity["map"], actor, bed, HOURS, before_revision + 1), rest
    assert math.isclose(rest["after"] - rest["before"], HOURS * 3600, rel_tol=0, abs_tol=.25), rest
    assert rest["before"] >= int(selected[2]) / TICKS_PER_SECOND - .25, rest

    saved = checkpoint(engine)
    saved_party = saved["world"]["party"]
    receipts = [entry["result"].get("native_rest") for entry in saved_party["receipts"]["host"]
                if entry["id"] == rest["operation_id"]]
    assert saved["revision"] == before_revision + 1 and len(receipts) == 1 and receipts[0] is not None, saved
    assert (receipts[0]["bed"], receipts[0]["hours"], receipts[0]["before"], receipts[0]["after"]) == (
        bed, HOURS, rest["before"], rest["after"]), receipts
    assert saved_party["checkpoint"] == {"map": identity["map"], "location": rest["location"]}, saved
    runtime.write_json(path(HOST_REST), {
        **identity, "proof": proof_id, "before": rest["before"], "after": rest["after"],
        "revision": saved["revision"], "bed": rest["bed"],
    })
    guest = await message(path(GUEST_CLOCK), matches, timeout=12)
    assert guest["guest_files_unchanged"] is True and len(completed()) == 1 and checkpoint(engine)["revision"] == saved["revision"]
    raw = (await fixture.action(87 + action_offset, *args)).decode("utf-8").splitlines()
    assert len(raw) == (4 if streamed or spawned else 2) and raw[1].split("\t") == [
        "stock-rest-route", identity["map"], bed,
    ], raw
    if streamed:
        assert raw[2].split("\t") == ["stock-rest-entrance", "SavePoint_BP_C_1-Observitory_P-"], raw
        assert raw[3].split("\t") == ["stock-rest-anchor", "arrow", actor], raw
    if spawned:
        assert raw[2].split("\t") == ["stock-rest-entrance", "PlayerStart_4"], raw
        start = f"PlayerStart {identity['map']}.Observitory_P:PersistentLevel.PlayerStart_4"
        assert raw[3].split("\t") == ["stock-rest-anchor", "fallback_start", start], raw
    if streamed or spawned:
        _, route = await native_resident_transport.saved_rest(host, engine.bridge)
        assert (route["destination"], route["bed"]) == (identity["map"], bed), route
    tag, ticks = raw[0].split("\t")
    assert tag == "stock-rest-clock", raw
    current = int(ticks) / TICKS_PER_SECOND
    assert rest["after"] - .25 <= guest["clock"]["seconds"] <= current + .25, (guest, rest, current)
    runtime.write_json(path(REST_PROOF), {
        **identity, "proof": proof_id, "verified": True, "bed": rest["bed"], "hours": HOURS,
        "initial_revision": before_revision, "revision": saved["revision"], "host_before": rest["before"],
        "host_after": rest["after"], "host_current": current, "guest_clock": guest["clock"],
        "guest_denial": denied["stock_screen_denied"], "guest_files_unchanged": True,
        "additional_bed_denied": denied["additional_bed_denied"], "checkpoint_ready": ready[0],
        "stock_respawn_package": identity["map"], "actor": actor,
        "native_recovery_and_warp_anchor_checked": streamed or spawned,
    })

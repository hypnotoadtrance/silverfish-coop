"""Exercise stock lethal hits, teammate Interact, and the stock wipe chooser in the private pair."""

import asyncio
import math
from pathlib import Path
import uuid

from tools.silverfish import (
    native_guest_drop_record, native_host_save, native_kill_volume, native_loot, native_resident_party,
    native_resident_wipe, native_rest,
    runtime, steam_cloud,
)
from tools.silverfish.authored_loot import runtime_crate
from tools.silverfish.travel import CROSSROADS, OBSERVATORY

from ._native_resident_host_detached_save_fixture import character_state, fingerprint, message, wait_for, worker_events


WIPE_FLAG = "SILVERFISH_COOP_NATIVE_PARTY_WIPE_PROOF"
WIPE_CASES = ("preserve", "extract")
TRAVEL_SEAT_FIELDS = ("pid", "character", "session", "visit", "map", "scope", "pawn")


def _matches(expected, row):
    return all(row.get(key) == expected[key] for key in ("session", "visit", "map"))


def _write(shared, name, identity, **fields):
    runtime.write_json(shared / f"{name}.json", {**identity, **fields})


async def _read(shared, name, identity, timeout=14):
    return await message(shared / f"{name}.json", lambda row: _matches(identity, row), timeout=timeout)


async def _hold_guest_wipe_arrival(shared, client, identity, names, wipe_id):
    worker = client.resident_wipe
    send = worker._send

    async def report(client, key, action, sequence, guids):
        if action != native_resident_wipe.ARRIVED or key[-1] != wipe_id:
            return await send(client, key, action, sequence, guids)
        assert worker.recovered and worker.closed
        _write(shared, f"a-{names}-arrival-held", identity, wipe=wipe_id)
        release = await _read(shared, f"b-{names}-arrival-released", identity, timeout=16)
        assert release["wipe"] == wipe_id

    worker._send = report
    try:
        return await _read(shared, f"b-{names}-recovered", identity, timeout=20)
    finally:
        del worker._send


async def _verify_wipe_lease_expiry(shared, host, bridge, identity, names, character, wipe_id, recovered):
    held = await _read(shared, f"a-{names}-arrival-held", identity, timeout=14)
    assert held["wipe"] == wipe_id
    worker = host.resident_wipe
    draft = worker.draft
    assert draft.identifier == wipe_id and draft.can_commit and worker.recovery is not None
    receipt = await worker.command(bridge, draft.visit, "host", draft.members["host"].pawn,
                                   wipe_id, "retire", character)
    assert receipt == worker.recovery
    assert character in host.roles().values() and character not in worker.arrived
    before = worker.retry_at
    await wait_for(lambda: worker.retry_at > before, "wipe barrier with the guest lease reserved", timeout=4)
    assert host.party["wipe"]["id"] == wipe_id and worker.draft is draft

    # Reproduce lease expiry while keeping both game processes and their pawns
    # available to verify the applied stock recovery and run the next case.
    roles = host.roles
    host.roles = lambda: {role: owner for role, owner in roles().items() if owner != character}
    try:
        receipt = await wait_for(recovered, "same-map wipe after the guest lease expires", timeout=6)
        assert character not in worker.arrived
    finally:
        del host.roles
    _write(shared, f"b-{names}-arrival-released", identity, wipe=wipe_id)
    return receipt


async def party_wipe_blocked(shared, identity):
    guest, host = await asyncio.gather(*(_read(shared, f"{seat}-stock-party-outcome", identity) for seat in ("a", "b")))
    if guest["verified"] and host["verified"]:
        return None

    def standing(seat):
        try:
            witness = runtime.read_json(shared / f"{seat}-stock-party-standing.json", limit=16_384)
        except (OSError, ValueError):
            return False
        posture = witness.get("posture", {})
        return (_matches(identity, witness) and posture.get("dead") is False and posture.get("jump", 0) > 0
                and posture.get("health", 0) > 1 and posture.get("downed_gate") is False)

    resumed = {"guest": standing("a"), "host_mirror": standing("b")}
    if all(resumed.values()):
        return None
    return {"verified": False, "blocked_by": "party", "reason": "The preceding teammate revive did not verify standing on both seats",
            "standing": resumed, "party_outcomes": {
                seat: {key: outcome[key] for key in ("verified", "error", "stopped_after_peer_failure") if key in outcome}
                for seat, outcome in (("guest", guest), ("host", host))
            }}


async def _action(fixture, action, pawn):
    async with asyncio.timeout(8):
        while (answer := await fixture.action(action, pawn)) == b"zone_fixture_pause_lease_unavailable":
            await asyncio.sleep(.1)
    return answer.decode("utf-8").split("\t")


async def _revive_hold(fixture, action, pawn, *, duration=5.4):
    started = await _action(fixture, action, pawn)
    assert started == ["stock-party-revive-interact", pawn], started
    try:
        status = None
        try:
            async with asyncio.timeout(2):
                while (status := await _action(fixture, action, "observe-revive")) != [
                        "stock-party-revive-status", "holding"]:
                    await asyncio.sleep(.1)
        except TimeoutError as error:
            raise AssertionError(f"Stock Enhanced Input did not start the revive hold. Last state was {status!r}") from error
        deadline = asyncio.get_running_loop().time() + duration
        while True:
            status = await _action(fixture, action, "observe-revive")
            if status == ["stock-party-revive-status", "completed"]:
                assert duration >= 5., status
                break
            assert status == ["stock-party-revive-status", "holding"], status
            if (remaining := deadline - asyncio.get_running_loop().time()) <= 0:
                assert duration < 5., status
                break
            await asyncio.sleep(min(.2, remaining))
    finally:
        released = await _action(fixture, action, "release-revive")
        assert released == ["stock-party-revive-released"], released


async def _await_marker(fixture, target, visible):
    expected = ["stock-party-marker-visible" if visible else "stock-party-marker-absent"]
    last = None
    try:
        async with asyncio.timeout(6):
            while (last := await _action(fixture, 103, f"marker|{target}")) != expected:
                await asyncio.sleep(.1)
    except TimeoutError as error:
        raise AssertionError(f"Casualty marker did not become {expected[0]!r}. Last state was {last!r}") from error


def _host_casualty_player(client):
    current = native_resident_party.GuestRecovery.current(client)
    if current is None:
        return None
    _, rows = current
    player = native_resident_party.GuestRecovery.observers(client, rows).get("host")
    return (player,) if player is not None else None


async def _posture(fixture, pawn, *, action=102):
    row = await _action(fixture, action, pawn)
    assert len(row) == 8 and row[0] == "stock-party-posture", row
    _, name, health, dead, crouched, blocked, jump, gate = row
    assert all(bit in {"0", "1"} for bit in (dead, crouched, blocked, gate)) and math.isfinite(float(health)), row
    return dict(name=name, health=float(health), dead=dead == "1", crouched=crouched == "1",
                blocked=blocked == "1", jump=int(jump), downed_gate=gate == "1")


async def _await_posture(fixture, pawn, condition, *, action=102, timeout=10):
    last = None
    try:
        async with asyncio.timeout(timeout):
            while True:
                last = await _posture(fixture, pawn, action=action)
                if condition(last):
                    return last
                await asyncio.sleep(.1)
    except TimeoutError as error:
        raise AssertionError(f"Stock party posture did not settle: {last!r}") from error


def _downed_posture(row, baseline):
    return (row["name"] == baseline["name"] and not row["dead"] and row["crouched"]
            and row["downed_gate"] and row["jump"] == 0)


def _down(row, baseline, *, mirror=False):
    return _downed_posture(row, baseline) and (not mirror or row["blocked"]) and row["health"] <= 1.001


def _standing(row, baseline, health, *, mirror=False):
    return (row["name"] == baseline["name"] and not row["dead"] and row["jump"] == baseline["jump"]
            and not row["downed_gate"] and (not mirror or row["blocked"] == baseline["blocked"])
            and health - .01 <= row["health"] <= health + 3)


def _ready_for_party_trial(row, pawn):
    return (row["name"] == pawn and not row["dead"] and not row["downed_gate"]
            and row["health"] > 1 and row["jump"] > 0)


async def prove_guest_party(shared, fixture, client, identity):
    before = fingerprint(client.bridge.process.profile)
    baseline = await _posture(fixture, "local")
    assert baseline["name"] == identity["pawn"] and not baseline["dead"], baseline
    _write(shared, "a-stock-party-arrival", identity, posture=baseline)
    if baseline["downed_gate"]:
        await _read(shared, "b-stock-party-arrival-revived", identity, timeout=24)
        baseline = await _await_posture(fixture, "local", lambda row: _ready_for_party_trial(row, identity["pawn"]))
    assert _ready_for_party_trial(baseline, identity["pawn"]), baseline
    try:
        fired = runtime.read_json(shared / "b-stock-shot-proof.json", limit=16_384)
    except (OSError, ValueError):
        fired = {}
    prior_guid = fired.get("guid") if _matches(identity, fired) and fired.get("verified") else None
    requested = f"loaded|{prior_guid}" if prior_guid else "loaded"
    async with asyncio.timeout(10):
        while (loaded := await _action(fixture, 109, requested)) == ["stock_party_primary_waiting_sidearm"]:
            await asyncio.sleep(.1)
    assert len(loaded) == 4 and loaded[0] == "stock-party-primary-loaded", loaded
    _, guid, rounds, actor = loaded
    assert int(rounds) > 0, rounds
    _write(shared, "a-stock-party-initial", identity, posture=baseline)
    await _read(shared, "b-stock-party-downed", identity)
    downed = await _await_posture(fixture, "local", lambda row: _down(row, baseline))
    blocked = await _wipe_action(fixture, 109, guid, "stock-party-primary-blocked", 5)
    assert blocked == [guid, rounds, rounds, actor], blocked
    _write(shared, "a-stock-party-downed", identity, posture=downed, fire={"guid": guid, "rounds": int(rounds), "blocked": True})
    revive = await _read(shared, "b-stock-party-standing", identity)
    standing = await _await_posture(fixture, "local", lambda row: _standing(row, baseline, revive["health"]))
    _write(shared, "a-stock-party-standing", identity, posture=standing)
    if prior_guid == guid:
        control = "earlier stock shot"
    else:
        fired = await _wipe_action(fixture, 109, f"control|{guid}", "stock-party-primary-control", 5)
        assert fired == [guid, rounds, str(int(rounds) - 1), actor], fired
        control = "stock shot after revival"
    _write(shared, "a-stock-party-reverse-ready", identity)
    await _read(shared, "b-stock-party-reverse-downed", identity)
    (player,) = await wait_for(lambda: _host_casualty_player(client), "the host casualty's replicated player ID")
    target = f"player|{player}"
    await _await_marker(fixture, target, True)
    await _revive_hold(fixture, 103, target)
    await _read(shared, "b-stock-party-reverse-standing", identity)
    await _await_marker(fixture, target, False)
    assert fingerprint(client.bridge.process.profile) == before
    _write(shared, "a-stock-party-proof", identity, verified=True, before=baseline, downed=downed,
           standing=standing, fire={"guid": guid, "rounds_while_downed": int(rounds), "control": control},
           guest_files_unchanged=True, host_marker_visible_and_cleared=True)


async def prove_host_party(shared, fixture, engine, host, identity, character, pawn, checkpoint):
    committed = checkpoint(engine)
    before = fingerprint(engine.profile, engine.session_directory)
    arrival = await _read(shared, "a-stock-party-arrival", identity)
    await wait_for(lambda: host.resident_party.visit, "the native party death scope")
    if arrival["posture"]["downed_gate"]:
        # The scripted travel route can leave the guest downed before this
        # independent trial. Reestablish its standing baseline by stock Interact.
        await _await_posture(fixture, pawn, lambda row: _down(row, {"name": pawn}, mirror=True))
        await _await_marker(fixture, pawn, True)
        await _revive_hold(fixture, 103, pawn)
        restored = await _await_posture(fixture, pawn, lambda row: _ready_for_party_trial(row, pawn))
        _write(shared, "b-stock-party-arrival-revived", identity, posture=restored)
    await _read(shared, "a-stock-party-initial", identity)
    receiver = host.native_recipients()[character]
    maximum = host.last_game["pawns"][receiver["alias"]]["max_health"]
    baseline = await _posture(fixture, pawn)
    local = await _posture(fixture, "local")
    assert not baseline["dead"] and baseline["health"] > 0 and baseline["jump"] > 0, baseline
    prior = {row["operation_id"] for row in worker_events(host.control)
             if row.get("event") == "gameplay_action" and row.get("operation_id")}

    def receipts(effect, who=character):
        return [row for row in worker_events(host.control) if row.get("event") == "gameplay_action"
                and row.get("operation_id") not in prior and row.get("effect") == effect and row.get("target") == who]

    fired = await _action(fixture, 101, pawn)
    assert len(fired) == 5 and fired[:2] == ["stock-party-fatal-fired", pawn] and fired[4] == "0", fired
    await wait_for(lambda: receipts("downed"), "exact native fatal-hit receipt")
    downed = await _await_posture(fixture, pawn, lambda row: _down(row, baseline, mirror=True))
    _write(shared, "b-stock-party-downed", identity, posture=downed)
    await _read(shared, "a-stock-party-downed", identity)
    await _await_marker(fixture, pawn, True)
    await _revive_hold(fixture, 103, pawn, duration=.2)
    await asyncio.sleep(.35)
    assert not receipts("revive") and (await _posture(fixture, pawn))["downed_gate"]
    await _revive_hold(fixture, 103, pawn)
    acknowledgments = await wait_for(lambda: receipts("revive"), "the stock teammate Interact revive", timeout=10)
    health = max(1., float(maximum) * .10)
    assert len(acknowledgments) == 1 and math.isclose(acknowledgments[0]["health"], health), acknowledgments
    standing = await _await_posture(fixture, pawn, lambda row: _standing(row, baseline, health, mirror=True))
    _write(shared, "b-stock-party-standing", identity, posture=standing, health=health)
    await _await_marker(fixture, pawn, False)
    await _read(shared, "a-stock-party-reverse-ready", identity)
    after = await _posture(fixture, "local")
    assert after["name"] == local["name"] and not after["dead"] and after["health"] >= local["health"] - .01, after
    assert len(receipts("downed")) == 1 and len(receipts("revive")) == 1

    assert await _action(fixture, 101, "local") == ["stock-party-host-fatal"]
    host_fatal = await wait_for(lambda: receipts("downed", "host"), "the native host's fatal-hit receipt")
    host_state = host.party["players"]["host"]
    assert len(host_fatal) == 1 and host_state["downed"] and host_state["health"] == 0, (host_fatal, host_state)
    host_downed = await _await_posture(fixture, "local", lambda row: _downed_posture(row, local))
    _write(shared, "b-stock-party-reverse-downed", identity, posture=host_downed)
    host_health = max(1., float(host.last_game["pawns"]["local"]["max_health"]) * .10)
    try:
        reverse = await wait_for(lambda: receipts("revive", "host"), "the guest's stock revive of the host", timeout=16)
    except (AssertionError, TimeoutError, asyncio.CancelledError):
        # Keep later checks independent if the guest's input fails to revive.
        injury = host.resident_party.casualties["host"].serial
        restored = host.resident_party.revive(host, character, uuid.uuid4().hex, host.zone_epoch, "host", injury)
        assert restored["effect"] == "revive", restored
        await _await_posture(fixture, "local", lambda row: _standing(row, local, host_health))
        _write(shared, "b-stock-party-reverse-cleanup", identity, standing=True)
        raise
    assert len(reverse) == 1 and math.isclose(reverse[0]["health"], host_health), reverse
    host_standing = await _await_posture(fixture, "local", lambda row: _standing(row, local, host_health))
    _write(shared, "b-stock-party-reverse-standing", identity, posture=host_standing, health=host_health)
    guest = await _read(shared, "a-stock-party-proof", identity)
    assert guest["verified"] and guest["guest_files_unchanged"] and guest["host_marker_visible_and_cleared"], guest
    _assert_saved_campaign_unchanged(engine, checkpoint, committed, before)
    _write(shared, "b-stock-party-proof", identity, verified=True, host_mirror=pawn, downed=downed,
           standing=standing, host_health_unchanged_during_guest_revive=True, campaign_unchanged=True,
           guest_marker_visible_and_cleared=True, reverse={"downed": host_downed, "standing": host_standing})


def _same_travel_seat(identity, row):
    return all(key in identity and row.get(key) == identity[key] for key in TRAVEL_SEAT_FIELDS)


async def _travel_read(shared, name, identity, *, timeout=14):
    return await message(shared / f"{name}.json", lambda row: _same_travel_seat(identity, row), timeout=timeout)


def _assert_travel_arrival(source, arrived):
    assert all(source[key] == arrived[key] for key in ("pid", "character", "scope", "session"))
    assert (source["map"], arrived["map"]) == (OBSERVATORY, CROSSROADS)
    assert source["visit"] != arrived["visit"] and source["pawn"] != arrived["pawn"]


def _assert_guest_travel_seat(client, identity):
    assert client.bridge.process.pid == identity["pid"]
    assert client.invite["character_id"] == identity["character"]
    assert client.last_game.get("save_scope") == identity["scope"]
    assert client.stock_interaction_scope() == tuple(identity[key] for key in ("session", "visit", "map", "pawn"))


def _assert_host_travel_seat(host, identity, pawn, scope):
    assert host.control.generation == identity["session"] and host.zone_epoch == identity["visit"]
    assert (host.last_game.get("map"), host.last_game.get("save_scope")) == (identity["map"], scope)
    peer = host.native_recipients().get(identity["character"], {})
    assert peer.get("pawn") == pawn and peer.get("connected") is True, peer


def _travel_party_receipts(host, character, prior, effect):
    return [row for row in host.party["receipts"].get("host", []) if row["id"] not in prior
            and (row["result"].get("target"), row["result"].get("effect")) == (character, effect)]


async def prove_guest_downed_travel_source(shared, fixture, client, identity):
    _assert_guest_travel_seat(client, identity)
    before = fingerprint(client.bridge.process.profile)
    baseline = await _posture(fixture, "local")
    assert baseline["name"] == identity["pawn"] and not baseline["dead"] and not baseline["downed_gate"]
    assert baseline["jump"] > 0 and baseline["health"] > 1, baseline
    _write(shared, "a-stock-downed-travel-initial", identity, posture=baseline)
    await _travel_read(shared, "b-stock-downed-travel-source-downed", identity)
    downed = await _await_posture(fixture, "local", lambda row: _down(row, baseline))
    _assert_guest_travel_seat(client, identity)
    assert fingerprint(client.bridge.process.profile) == before
    _write(shared, "a-stock-downed-travel-source-downed", identity, posture=downed)


async def prove_host_downed_travel_source(shared, fixture, engine, host, identity, pawn, checkpoint, scope):
    _assert_host_travel_seat(host, identity, pawn, scope)
    revision = checkpoint(engine)["revision"]
    baseline = await _posture(fixture, pawn)
    local = await _posture(fixture, "local")
    assert baseline["name"] == pawn and not baseline["dead"] and not baseline["downed_gate"], baseline
    assert baseline["jump"] > 0 and baseline["health"] > 1 and not local["downed_gate"], (baseline, local)
    await _travel_read(shared, "a-stock-downed-travel-initial", identity)
    prior = [row["id"] for row in host.party["receipts"].get("host", [])]
    # Record the baseline before the hit so the destination can still attempt a
    # stock revive if the hit settled but one source posture receipt was lost.
    _write(shared, "b-stock-downed-travel-attempt", identity, host_mirror=pawn, baseline=baseline, prior=prior)
    fired = await _action(fixture, 101, f"travel-source|{pawn}")
    assert len(fired) == 5 and fired[:2] == ["stock-party-fatal-fired", pawn] and fired[4] == "0", fired
    character = identity["character"]
    fatal = await wait_for(lambda: _travel_party_receipts(host, character, prior, "downed"),
                           "the exact stock fatal receipt before the ordinary exit", timeout=10)
    assert len(fatal) == 1 and host.party["wipe"] is None, fatal
    downed = await _await_posture(fixture, pawn, lambda row: _down(row, baseline, mirror=True))
    _write(shared, "b-stock-downed-travel-source-downed", identity, posture=downed, fatal=fatal[0]["id"])
    await _travel_read(shared, "a-stock-downed-travel-source-downed", identity)
    _assert_host_travel_seat(host, identity, pawn, scope)
    assert checkpoint(engine)["revision"] == revision


async def prove_guest_downed_travel_arrival(shared, fixture, client, source, identity):
    _assert_travel_arrival(source, identity)
    _assert_guest_travel_seat(client, identity)
    initial = await _travel_read(shared, "a-stock-downed-travel-initial", source, timeout=3)
    baseline = {**initial["posture"], "name": identity["pawn"]}
    stamp = await _travel_read(shared, "b-stock-downed-travel-arrival", identity, timeout=18)
    before = fingerprint(client.bridge.process.profile)
    try:
        downed = await _await_posture(fixture, "local", lambda row: _down(row, baseline), action=176)
    except (AssertionError, RuntimeError, TimeoutError):
        # Let the host finish its stock revive even when the guest readback fails.
        downed = None
    _write(shared, "a-stock-downed-travel-arrival", identity, posture=downed)
    standing = await _travel_read(shared, "b-stock-downed-travel-standing", identity)
    after = await _await_posture(fixture, "local", lambda row: _standing(row, baseline, standing["health"]), action=176)
    previous = await _travel_read(shared, "a-stock-downed-travel-source-downed", source, timeout=3)
    _assert_guest_travel_seat(client, identity)
    assert downed is not None and fingerprint(client.bridge.process.profile) == before, downed
    _write(shared, "a-stock-downed-travel-proof", identity, verified=True, source_visit=source["visit"],
           before=previous["posture"], downed=downed, standing=after, fatal=stamp["fatal"], guest_files_unchanged=True)


async def prove_host_downed_travel_arrival(shared, fixture, engine, host, source, identity, pawn, checkpoint, scope):
    _assert_travel_arrival(source, identity)
    _assert_host_travel_seat(host, identity, pawn, scope)
    attempt = await _travel_read(shared, "b-stock-downed-travel-attempt", source, timeout=3)
    assert attempt["host_mirror"] != pawn
    baseline = {**attempt["baseline"], "name": pawn}
    prior, character = attempt["prior"], identity["character"]
    committed = checkpoint(engine)
    before = fingerprint(engine.profile, engine.session_directory)
    fatal = _travel_party_receipts(host, character, prior, "downed")
    assert fatal and host.party["players"][character]["downed"] is True, fatal
    assert host.party["wipe"] is None
    downed = await _await_posture(fixture, pawn, lambda row: _down(row, baseline, mirror=True), action=176)

    def carry_receipt():
        return next((row for row in worker_events(host.control)
                     if (row.get("event"), row.get("character"), row.get("map"), row.get("pawn")) ==
                     ("native_resident_party_carried", character, CROSSROADS, pawn)), None)

    try:
        carried = await wait_for(carry_receipt, "the production carry into the destination pawn", timeout=3)
    except AssertionError:
        carried = None
    _write(shared, "b-stock-downed-travel-arrival", identity, posture=downed, carry=carried, fatal=fatal[0]["id"])
    guest = await _travel_read(shared, "a-stock-downed-travel-arrival", identity, timeout=18)
    peer = host.native_recipients()[character]
    maximum = host.last_game["pawns"][peer["alias"]]["max_health"]
    await _revive_hold(fixture, 177, pawn)
    revived = await wait_for(lambda: _travel_party_receipts(host, character, prior, "revive"),
                             "the stock teammate Interact after reattachment", timeout=10)
    health = max(1., float(maximum) * .10)
    assert len(revived) == 1 and math.isclose(revived[0]["result"]["health"], health), revived
    standing = await _await_posture(fixture, pawn, lambda row: _standing(row, baseline, health, mirror=True), action=176)
    _write(shared, "b-stock-downed-travel-standing", identity, posture=standing, health=health)
    previous = await _travel_read(shared, "b-stock-downed-travel-source-downed", source, timeout=3)
    witness = await _travel_read(shared, "a-stock-downed-travel-proof", identity)
    _assert_host_travel_seat(host, identity, pawn, scope)
    assert guest["posture"] is not None and witness["verified"] and witness["fatal"] == previous["fatal"] == fatal[0]["id"]
    assert carried and len(fatal) == 1 and _travel_party_receipts(host, character, prior, "downed") == fatal, fatal
    assert _travel_party_receipts(host, character, prior, "revive") == revived and host.party["wipe"] is None
    _assert_saved_campaign_unchanged(engine, checkpoint, committed, before)
    _write(shared, "b-stock-downed-travel-proof", identity, verified=True, source_visit=source["visit"],
           before=previous["posture"], downed=downed, standing=standing, carry=carried,
           fatal=fatal[0]["id"], revive=revived[0]["id"], campaign_unchanged=True)


def _standing_before_trial(row, pawn):
    return row["name"] == pawn and not row["dead"] and row["health"] > 1 and row["jump"] > 0 and not row["downed_gate"]


async def prepare_standing_guest(shared, fixture, host, identity, character, pawn, stage, *, actions=(102, 103)):
    posture, revive = actions
    local = await _posture(fixture, "local", action=posture)
    assert _standing_before_trial(local, host.last_game["pawns"]["local"]["name"]), local
    before = await _posture(fixture, pawn, action=posture)
    current, healed = before, None
    # A previous world trial can leave the guest downed from ambient damage.
    # Restore that prerequisite through stock Interact, leaving the earlier trial's result intact.
    if before["downed_gate"]:
        assert before["name"] == pawn and not before["dead"], before
        await wait_for(lambda: host.party["players"][character]["downed"], "the admitted guest's downed state", timeout=5)
        assert host.party["wipe"] is None and host.zone_epoch == identity["visit"]
        regroup = await _action(fixture, revive, "regroup|" + pawn)
        assert regroup == ["stock-party-regrouped", pawn], (stage, before, regroup)
        for attempt in range(2):
            # The first press can miss while the moved pawn is still settling.
            if (await _posture(fixture, pawn, action=posture))["downed_gate"]:
                await _revive_hold(fixture, revive, pawn)
            try:
                current = await _await_posture(fixture, pawn, lambda row: _standing_before_trial(row, pawn),
                                               action=posture, timeout=3 if attempt == 0 else 10)
                break
            except AssertionError:
                if attempt == 1 or host.zone_epoch != identity["visit"] or host.party["wipe"] is not None:
                    raise
        healed = current["health"]
    # The native pawn can settle before the worker's party snapshot catches up.
    await wait_for(lambda: host.party["players"][character]["downed"] is False,
                   "the admitted guest's standing state", timeout=6)
    assert _standing_before_trial(current, pawn), current
    assert host.zone_epoch == identity["visit"] and host.party["wipe"] is None
    _write(shared, f"b-stock-{stage}-start-posture", identity, before=before, standing=current, revive_health=healed)
    return current


async def verify_standing_guest(shared, fixture, identity, stage):
    host = await _read(shared, f"b-stock-{stage}-start-posture", identity, timeout=28)
    assert host.get("character") == identity["character"], host
    standing = await _await_posture(fixture, "local", lambda row: _standing_before_trial(row, identity["pawn"]))
    _write(shared, f"a-stock-{stage}-start-posture", identity, standing=standing)


async def prove_guest_crossroads_fall(shared, fixture, client, identity):
    before = fingerprint(client.bridge.process.profile)
    await _read(shared, "b-stock-crossroads-fall-start-posture", identity)
    baseline = await _await_posture(fixture, "local", lambda row: _standing_before_trial(row, identity["pawn"]), action=176)
    _write(shared, "a-stock-crossroads-fall-initial", identity, posture=baseline)
    await _read(shared, "b-stock-crossroads-fall-release", identity)
    observation_error = None
    try:
        downed = await _await_posture(fixture, "local", lambda row: _down(row, baseline), action=176)
    except (AssertionError, TimeoutError) as error:
        # Let the host finish the stock revive even if the guest posture check failed.
        downed = None
        observation_error = repr(error)
    _write(shared, "a-stock-crossroads-fall-downed", identity, posture=downed)
    revived = await _read(shared, "b-stock-crossroads-fall-standing", identity)
    standing = await _await_posture(fixture, "local", lambda row: _standing(row, baseline, revived["health"]), action=176)
    assert observation_error is None, observation_error
    assert client.host_session == identity["session"] and client.zone_epoch == identity["visit"]
    assert client.last_game.get("map") == CROSSROADS and fingerprint(client.bridge.process.profile) == before
    _write(shared, "a-stock-crossroads-fall-proof", identity, verified=True, before=baseline,
           downed=downed, standing=standing, guest_files_unchanged=True)


async def _landing_state(fixture, pawn):
    row = await _action(fixture, 176, f"landing|{pawn}")
    assert len(row) == 5 and row[0] == "stock-party-landing-state", row
    mode, health, recovery, events = row[1:]
    return {"grounded": int(mode) in (1, 2), "health": float(health), "recovery": float(recovery), "events": events}


async def _wait_landing(fixture, pawn, accepts, label, timeout):
    last = None
    try:
        async with asyncio.timeout(timeout):
            while not accepts(last := await _landing_state(fixture, pawn)):
                await asyncio.sleep(.075)
    except TimeoutError as error:
        raise AssertionError(f"{label}. Last vitals: {last!r}") from error
    return last


async def prove_guest_landing(shared, fixture, client, identity):
    before = fingerprint(client.bridge.process.profile)
    baseline = await _landing_state(fixture, "local")
    assert baseline["health"] >= 100, baseline
    _write(shared, "a-stock-landing-ready", identity, before=baseline)
    result = (await _read(shared, "b-stock-landing-applied", identity, timeout=20))["after"]

    def synchronized(row):
        return (row["grounded"] and 0 < row["health"] < baseline["health"]
                and math.isclose(row["health"], result["health"], abs_tol=3)
                and math.isclose(row["recovery"], result["recovery"], abs_tol=1))

    after = await _wait_landing(fixture, "local", synchronized, "Stock landing did not converge", 7)
    assert fingerprint(client.bridge.process.profile) == before
    assert client.host_session == identity["session"] and client.zone_epoch == identity["visit"]
    _write(shared, "a-stock-landing-proof", identity, verified=True, before=baseline, after=after)


async def prove_host_landing(shared, fixture, engine, host, identity, pawn, checkpoint):
    revision = checkpoint(engine)["revision"]
    before = fingerprint(engine.profile, engine.session_directory)
    observer = await _landing_state(fixture, "local")
    await _read(shared, "a-stock-landing-ready", identity)
    async with asyncio.timeout(8):
        while (release := await _action(fixture, 175, f"landing|{pawn}")) == ["stock_party_landing_waiting_grounded"]:
            await asyncio.sleep(.1)
    assert len(release) == 4 and release[0] == "stock-party-landing-released", release
    health, recovery, ground = map(float, release[1:])

    def landed(row):
        return row["grounded"] and 0 < row["health"] < health and "Calc_FallDamage:" in row["events"]

    after = await _wait_landing(fixture, pawn, landed, "Stock landing did not apply on the host", 9)
    _write(shared, "b-stock-landing-applied", identity, before={"health": health, "recovery": recovery},
           floor=ground, after=after)
    guest = await _read(shared, "a-stock-landing-proof", identity)
    assert guest["verified"] is True
    observer_after = await _landing_state(fixture, "local")
    assert observer_after["health"] >= observer["health"] - .01, (observer, observer_after)
    assert checkpoint(engine)["revision"] == revision and fingerprint(engine.profile, engine.session_directory) == before
    assert host.zone_epoch == identity["visit"]
    _write(shared, "b-stock-landing-proof", identity, verified=True, before={"health": health, "recovery": recovery},
           after=after, observer_before=observer, observer_after=observer_after, campaign_unchanged=True)


async def prove_host_crossroads_fall(shared, fixture, engine, host, identity, character, pawn, checkpoint, *, host_scope):
    revision = checkpoint(engine)["revision"]
    before = fingerprint(engine.profile, engine.session_directory)
    baseline = await prepare_standing_guest(shared, fixture, host, identity, character, pawn, "crossroads-fall",
                                            actions=(176, 177))
    await _read(shared, "a-stock-crossroads-fall-initial", identity)
    initial = await wait_for(
        lambda: host.last_game if host.last_game.get(native_kill_volume.KEY, {}).get("state") == "armed" else None,
        "the native Crossroads KillVolume guard")
    assert initial.get("state") == "hosting" and initial.get("map") == CROSSROADS
    assert initial.get("save_scope") == host_scope and host.zone_epoch == identity["visit"]
    recipient = host.native_recipients()[character]
    assert recipient["connected"] is True and recipient["pawn"] == pawn
    maximum = initial["pawns"][recipient["alias"]]["max_health"]
    helper_location = initial["pawns"]["local"]["location"]
    local = await _posture(fixture, "local", action=176)
    assert _standing_before_trial(await _posture(fixture, pawn, action=176), pawn)
    prior = {row["operation_id"] for row in worker_events(host.control)
             if row.get("event") == "gameplay_action" and row.get("operation_id")}
    prior_sequence = initial.get(native_kill_volume.RECOVERED, {}).get(pawn, {}).get("sequence", 0)

    def receipts(effect):
        return [row for row in worker_events(host.control) if row.get("event") == "gameplay_action"
                and row.get("operation_id") not in prior and row.get("effect") == effect and row.get("target") == character]

    release = []
    try:
        async with asyncio.timeout(7):
            while (release := await _action(fixture, 175, pawn))[0] == "stock_party_fall_waiting_standing_floor":
                await asyncio.sleep(.1)
    except TimeoutError as error:
        raise AssertionError(f"The stock Crossroads fall staging did not settle. Last reply {release!r}.") from error
    assert len(release) == 6 and release[:3] == ["stock-party-fall-released", pawn, native_kill_volume.VOLUME], release
    _write(shared, "b-stock-crossroads-fall-release", identity, pawn=pawn, volume=release[2],
           start=list(map(float, release[3:])))
    def recovered_pawn():
        report = host.last_game.get(native_kill_volume.RECOVERED, {}).get(pawn, {})
        return report if report.get("sequence", 0) > prior_sequence else None

    recovered = await wait_for(recovered_pawn, "the exact stock Crossroads overlap and safe relocation", timeout=14)
    downed = await _await_posture(fixture, pawn, lambda row: _down(row, baseline, mirror=True), action=176)
    await _read(shared, "a-stock-crossroads-fall-downed", identity, timeout=12)
    await _revive_hold(fixture, 177, pawn)
    acknowledgments = await wait_for(lambda: receipts("revive"), "the stock Crossroads teammate revive", timeout=10)
    health = max(1., float(maximum) * .10)
    assert len(acknowledgments) == 1 and math.isclose(acknowledgments[0]["health"], health), acknowledgments
    standing = await _await_posture(fixture, pawn, lambda row: _standing(row, baseline, health, mirror=True), action=176)
    _write(shared, "b-stock-crossroads-fall-standing", identity, posture=standing, health=health)
    guest = await _read(shared, "a-stock-crossroads-fall-proof", identity)
    assert guest["verified"] is True and guest["guest_files_unchanged"] is True, guest
    after = await _posture(fixture, "local", action=176)
    assert after["name"] == local["name"] and not after["dead"] and after["health"] >= local["health"] - .01, after
    status = host.last_game[native_kill_volume.KEY]
    assert recovered["placement"] == "teammate" and recovered["native_health_at_down"] == 0, recovered
    assert math.dist(recovered["location"], helper_location) <= 250, recovered
    assert status["overlaps_vetoed"] > initial[native_kill_volume.KEY]["overlaps_vetoed"] and not status["fault"], status
    assert len(receipts("downed")) == 1 and len(receipts("revive")) == 1
    assert host.zone_epoch == identity["visit"] and host.last_game.get("map") == CROSSROADS
    assert host.last_game.get("save_scope") == host_scope
    assert checkpoint(engine)["revision"] == revision and fingerprint(engine.profile, engine.session_directory) == before
    _write(shared, "b-stock-crossroads-fall-proof", identity, verified=True, recovery=recovered,
           overlaps_vetoed=status["overlaps_vetoed"], downed=downed, standing=standing, campaign_unchanged=True)


async def _wipe_action(fixture, action, argument, tag, size):
    raw = await _action(fixture, action, argument)
    assert len(raw) == size and raw[0] == tag, (action, raw)
    return raw[1:]


async def _wipe_screen(fixture, *, selected="-", enabled=True):
    raw = None
    try:
        async with asyncio.timeout(12):
            while True:
                try:
                    answer = await fixture.action(106, "local")
                except AssertionError as error:
                    raise AssertionError(f"{error}. Last fixture reply {raw!r}.") from error
                raw = answer.decode("utf-8").split("\t")
                if raw in (["stock_party_wipe_waiting_screen"], ["zone_fixture_pause_lease_unavailable"]):
                    await asyncio.sleep(.1)
                    continue
                assert len(raw) == 6 and raw[0] == "stock-party-wipe-screen", raw
                _, widget, choice, *controls = raw
                assert widget.startswith("GameOver_RespawnPenalties_Widget_C "), raw
                if choice == selected and controls == [str(int(enabled))] * 3:
                    return {"widget": widget, "selected": choice, "enabled": enabled}
                await asyncio.sleep(.1)
    except TimeoutError as error:
        raise AssertionError(
            f"The stock chooser did not settle to {selected=}, {enabled=}. Last fixture reply {raw!r}."
        ) from error


async def _wipe_state(fixture, pawn):
    fields = await _wipe_action(fixture, 108, pawn, "stock-party-wipe-state", 21)
    (name, hp, regen, maximum, x, y, z, dead, crouched, blocked, jump, aim, held, grip, equipped, selected,
     items, gate, recovery_trace, damage) = fields
    numbers = list(map(float, (hp, regen, maximum, x, y, z)))
    assert all(map(math.isfinite, numbers)) and numbers[2] > 0, fields
    bits = (dead, crouched, blocked, aim, held, grip, gate)
    assert all(bit in {"0", "1"} for bit in bits), fields
    return {"name": name, "health": numbers[0], "regen": numbers[1], "maximum": numbers[2],
            "position": numbers[3:], "dead": dead == "1", "crouched": crouched == "1", "blocked": blocked == "1",
            "jump": int(jump), "aiming": aim == "1", "held_prop": held == "1", "grip": grip == "1",
            "equipped": equipped, "selected": selected, "downed_gate": gate == "1",
            "inventory": items.split(",") if items != "-" else [],
            "recovery_trace": recovery_trace.rstrip(";").split(";") if recovery_trace != "-" else [],
            "recovery_damage": damage.split(";") if damage != "-" else []}


def _wipe_guid_set(state):
    return {row.split(":", 1)[1] for row in state["inventory"]}


async def _bone_action(fixture, verb, bag, expected):
    position = "|".join(map(str, bag["position"]["location"])) if bag else None
    argument = f"{verb}|{position}" if position else verb
    reply = None
    try:
        async with asyncio.timeout(10):
            while True:
                reply = await fixture.action(130, argument)
                if reply == expected:
                    return
                assert (reply in (b"zone_fixture_pause_lease_unavailable", b"stock-party-bone-visible",
                                  b"stock-party-bone-absent", b"stock_party_bone_class_waiting")
                        or reply.startswith(b"stock_party_bone_aim_waiting\t")), (verb, reply)
                await asyncio.sleep(.1)
    except TimeoutError as error:
        raise AssertionError(f"Bone pile {verb} expected {expected!r}, last reply {reply!r}") from error


def _bone_recovered(before, after, bag):
    guids = [row.split(":", 1)[1] for row in after["inventory"]]
    assert len(guids) == len(set(guids)), after
    assert set(guids) == _wipe_guid_set(before) | set(bag["dropped"]), (before, after, bag)


def _wipe_shared_inventory(state):
    backpack, equipment = set(), {}
    for row in state["inventory"]:
        slot, guid = row.split(":", 1)
        if slot.startswith("B"):
            backpack.add(guid)
        else:
            equipment[slot] = guid
    return backpack, equipment, state["selected"]


def _wipe_recovered(state, before, staging, keep):
    assert state["name"] == before["name"] and not state["dead"] and state["maximum"] == before["maximum"], state
    assert state["health"] == state["regen"] == state["maximum"], state
    assert math.dist(state["position"], staging["position"]) <= 260, (state, staging)
    assert state["jump"] == before["jump"] > 0 and not state["downed_gate"], (state, before)
    assert state["crouched"] == before["crouched"], (state, before)
    assert not state["aiming"] and not state["held_prop"] and not state["grip"], state
    if staging["mode"] == "preserve":
        assert (state["inventory"], state["selected"], state["equipped"]) == (
            before["inventory"], before["selected"], before["equipped"],
        ), (state, before)
    else:
        assert state["inventory"] == [f"B0:{keep}"] and state["selected"] == state["equipped"] == "-", state


def _assert_saved_campaign_unchanged(engine, checkpoint, before, before_files):
    committed = checkpoint(engine)
    assert committed == before, ("Committed campaign changed during gameplay", before["revision"], committed["revision"])
    current = fingerprint(engine.profile, engine.session_directory)
    campaign = before["campaign_id"].replace("-", "")
    backup = engine.profile / "Saved" / "SaveGames" / steam_cloud.FOLDER / f"SFCoopBackup-{campaign}.sav"
    backup_key = str(backup)
    added = set(current) - before_files.keys() - {backup_key}
    removed = set(before_files) - current.keys()
    changed = {path for path in (before_files.keys() & current.keys()) - {backup_key}
               if before_files[path] != current[path]}
    assert not (added or removed or changed), {
        label: sorted(Path(path).name for path in paths)
        for label, paths in (("added", added), ("removed", removed), ("changed", changed))
    }

    # The title worker can publish a cloud mirror of an already committed
    # save during gameplay. Require the same checkpoint and stock generations.
    if before_files.get(backup_key) != current.get(backup_key):
        with steam_cloud._open_backup(backup) as archive:
            mirrored, slots, _ = steam_cloud._read_archive(archive, backup, engine.profile)
            assert mirrored == before, (before["revision"], mirrored["revision"])
            assert all(steam_cloud._verified(archive.read(name), frame) for name, frame in slots.items()), slots


async def prove_guest_wipe(shared, fixture, client, identity):
    before_files = fingerprint(client.bridge.process.profile)
    assert client.last_game.get(native_resident_wipe.CAPABILITY) is True, client.last_game.get("diagnostic")
    cases = {}
    for mode in WIPE_CASES:
        names = f"stock-wipe-{mode}"
        staging = await _read(shared, f"b-{names}-staged", identity)
        own = staging["guest_items"]
        assert staging["mode"] == mode and len(own) == 2 and own[0] != own[1], staging
        await _wipe_action(fixture, 104, "|".join(own), "stock-party-wipe-guest-seeded", 1)
        before = await _wipe_state(fixture, "local")
        assert set(own) <= _wipe_guid_set(before), before
        _write(shared, f"a-{names}-seeded", identity, before=before)

        initial = await _wipe_screen(fixture)
        selection = own[0] if mode == "extract" else "-"
        if mode == "extract":
            assert await _wipe_action(fixture, 107, selection, "stock-party-wipe-selected", 2) == [selection]
        host_first = mode == "extract"
        if host_first:
            first = await _read(shared, f"b-{names}-waiting", identity, timeout=18)
            waiting_screen = await _wipe_screen(fixture, selected=selection, enabled=True)
            assert waiting_screen["widget"] == initial["widget"]
        sent = await _wipe_action(fixture, 107, "continue", "stock-party-wipe-continue", 2)
        assert sent == [selection], sent
        if host_first:
            _write(shared, f"a-{names}-waiting", identity, wipe=first["wipe"], selected=selection)

        def acknowledged():
            frame = client.gameplay.get(native_resident_wipe.FRAME, {})
            if ((frame.get("session"), frame.get("epoch"), frame.get("map")) ==
                    (identity["session"], identity["visit"], identity["map"]) and frame.get("awaiting") == 1
                    and frame.get("confirmed") == ([] if selection == "-" else [selection])):
                return frame
            return None

        if not host_first:
            accepted = await wait_for(acknowledged, f"guest's {mode} stock Continue acknowledged", timeout=14)
            waiting = await _wipe_screen(fixture, selected=selection, enabled=False)
            assert waiting["widget"] == initial["widget"], (waiting, initial)
            _write(shared, f"a-{names}-waiting", identity, wipe=accepted["id"],
                   selected=selection, waiting=waiting)
        else:
            accepted = {"id": first["wipe"]}
        if mode == "preserve":
            done = await _hold_guest_wipe_arrival(shared, client, identity, names, accepted["id"])
        else:
            done = await _read(shared, f"b-{names}-recovered", identity, timeout=20)
        assert done["wipe"] == accepted["id"], (done, accepted)
        current = await _wipe_state(fixture, "local")
        _wipe_recovered(current, before, staging, own[0])
        _write(shared, f"a-{names}-continued", identity, verified=True, wipe=done["wipe"],
               selected=selection, after=current)
        bag = done.get("guest_bag")
        if mode == "extract":
            assert own[1] in bag["dropped"], bag

            def published():
                rows = client.gameplay.get("native_backpacks", {})
                expected = {key: bag[key] for key in ("owner_id", "position", "count")}
                return rows.get(bag["id"]) == expected and done["host_bag"]["id"] not in rows

            await wait_for(published, "guest's owner-scoped bone pile", timeout=10)
            await _bone_action(fixture, "visible", done["host_bag"], b"stock-party-bone-absent")
            await _bone_action(fixture, "interact", bag, b"stock-party-bone-interact")
            try:
                await wait_for(lambda: any(
                    row.get("event") == "native_resident_bag_inventory_applied" and row.get("bag") == bag["id"]
                    and row.get("count") == bag["count"] for row in worker_events(client.control)
                ), "exact guest bone pile inventory application", timeout=14)
                await _bone_action(fixture, "visible", bag, b"stock-party-bone-absent")
                _bone_recovered(current, await _wipe_state(fixture, "local"), bag)
            finally:
                await _bone_action(fixture, "restore", None, b"stock-party-bone-restored")
        assert (client.host_session, client.zone_epoch, client.last_game.get("map"), client.last_game.get("state"),
                client.last_game.get("save_scope"), client.last_game.get("server_connection")) == (
                    identity["session"], identity["visit"], identity["map"], "connected", identity["scope"], True,
                ), client.last_game
        assert fingerprint(client.bridge.process.profile) == before_files
        _write(shared, f"a-{names}-proof", identity, verified=True, wipe=done["wipe"],
               before=before, after=current, stock_continue=True, no_guest_save=True, bone_recovered=bool(bag))
        cases[mode] = {"wipe": done["wipe"], "selected": selection, "health": current["health"],
                       "regen": current["regen"], "position": current["position"]}
    _write(shared, "a-stock-wipe-proof", identity, verified=True, cases=cases, stock_continue=True,
           no_guest_save=True)


def _expected_observatory_rest(shared):
    proof_path = shared / "b-stock-streamed-rest-proof.json"
    if proof_path.is_file():
        streamed = runtime.read_json(proof_path)
        assert streamed["verified"] and streamed["bed"].startswith("/"), streamed
        return (f"PlayerStart {OBSERVATORY}.Observitory_P:PersistentLevel.PlayerStart_4",
                "fallback_start", streamed["bed"])
    return native_rest.ACTOR, "arrow", native_rest.BED


async def prove_host_wipe(shared, fixture, engine, host, identity, character, pawn, checkpoint):
    assert identity["map"] == native_rest.OBSERVATORY and host.last_game.get(native_resident_wipe.CAPABILITY) is True
    committed = checkpoint(engine)
    before_files = fingerprint(engine.profile, engine.session_directory)
    scope = host.last_game["save_scope"]
    driver = host.last_game["native_roster"]["driver"]

    def same_world():
        return (host.last_game.get("state"), host.last_game.get("map"), host.last_game.get("save_scope"),
                host.last_game.get("native_roster", {}).get("driver"), host.zone_epoch) == (
                    "hosting", identity["map"], scope, driver, identity["visit"],
                ) and not host.transitioning

    assert same_world()
    rest_actor, _, rest_bed = _expected_observatory_rest(shared)
    cases = {}
    for mode in WIPE_CASES:
        names = f"stock-wipe-{mode}"
        host_items = [uuid.uuid4().hex.upper() for _ in range(2)]
        guest_items = [uuid.uuid4().hex.upper() for _ in range(2)]
        args = "|".join((mode, pawn, *host_items, *guest_items))
        staged = await _wipe_action(fixture, 104, args, "stock-party-wipe-staged", 7)
        actual_mode, actor, bed, *position = staged
        assert (actual_mode, actor, bed) == (mode, rest_actor, rest_bed), staged
        staging = {"mode": mode, "rest": actor, "bed": bed, "position": list(map(float, position)),
                   "host_items": host_items, "guest_items": guest_items}
        assert all(map(math.isfinite, staging["position"]))
        host_before = await _wipe_state(fixture, "local")
        guest_before = await _wipe_state(fixture, pawn)
        assert set(host_items) <= _wipe_guid_set(host_before) and set(guest_items) <= _wipe_guid_set(guest_before)
        assert not ({*host_items} & _wipe_guid_set(guest_before) or {*guest_items} & _wipe_guid_set(host_before))
        _write(shared, f"b-{names}-staged", identity, **staging)
        await _read(shared, f"a-{names}-seeded", identity)

        hit = await _wipe_action(fixture, 101, pawn, "stock-party-fatal-fired", 5)
        assert hit[0] == pawn and hit[-1] == "0", hit
        await _await_posture(fixture, pawn, lambda row: _down(row, guest_before, mirror=True))
        assert not host.party["players"]["host"]["downed"] and host.party["wipe"] is None
        assert await _wipe_action(fixture, 105, "local", "stock-party-wipe-host-fatal", 2) == [host_before["name"]]
        initial = await _wipe_screen(fixture)

        host_first = mode == "extract"
        selection = host_items[0] if host_first else "-"
        if host_first:
            await _wipe_action(fixture, 188, "arm", "stock-party-wipe-collection-queued", 1)
            async with asyncio.timeout(12):
                while True:
                    collected = await fixture.action(188, "read")
                    if collected == b"stock-party-wipe-collected":
                        break
                    assert collected == b"stock_party_wipe_collection_waiting", collected
                    await asyncio.sleep(.1)
            assert await _wipe_screen(fixture) == initial
            assert await _wipe_action(fixture, 107, selection, "stock-party-wipe-selected", 2) == [selection]
            assert await _wipe_action(fixture, 107, "continue", "stock-party-wipe-continue", 2) == [selection]
            draft = await wait_for(
                lambda: (draft if (draft := host.resident_wipe.draft) and "host" in draft.choices else None),
                "host's first stock Continue acknowledged", timeout=14)
            assert draft.choices.keys() == {"host"} and not draft.can_commit
            waiting = await _wipe_screen(fixture, selected=selection, enabled=False)
            assert waiting["widget"] == initial["widget"] and same_world()
            commands = host.resident_wipe
            guest_scope = (engine.bridge, draft.visit, character, pawn, draft.identifier)
            host_scope = (engine.bridge, draft.visit, "host", draft.members["host"].pawn, draft.identifier)
            argument = draft.rules.argument(guest_items[:1], f"SFCoop_{draft.bag_id(character)}")
            plan = await commands.command(*guest_scope, "prepare", argument)
            assert plan.bag and guest_items[1] in plan.dropped
            assert await commands.command(*host_scope, "retire", character) is True
            assert await commands.command(*guest_scope, "capture") == draft.manifests[character]
            replaced = await commands.command(*guest_scope, "prepare", argument)
            assert replaced == plan
            assert (await _wipe_state(fixture, pawn))["inventory"] == guest_before["inventory"]
            _write(shared, f"b-{names}-collected", identity, wipe=draft.identifier, sentinel_released=True)
            _write(shared, f"b-{names}-waiting", identity, wipe=draft.identifier)
        first = await _read(shared, f"a-{names}-waiting", identity, timeout=18)
        if not host_first:
            draft = host.resident_wipe.draft
        expected_limit = 1 if mode == "extract" else None
        expected_choice = tuple(guest_items[:1]) if mode == "extract" else ()
        if not host_first:
            assert draft and draft.identifier == first["wipe"] and draft.members.keys() == {"host", character}
        assert host_first or draft is not None
        if not host_first:
            assert draft.rules.keep_slots == expected_limit and draft.rules.drop_bone_pile == (mode == "extract")
            assert draft.rules.lose_slot_per_death == (mode == "extract")
            assert draft.choices.keys() == {character} and draft.choices[character][1] == expected_choice
            assert not draft.can_commit and host.resident_wipe.recovery is None and not host.party["pending_spawns"] and same_world()
            assert await _wipe_screen(fixture) == initial
            waiting = await _wipe_state(fixture, "local")
            assert _down(waiting, host_before) and waiting["inventory"] == host_before["inventory"]
        _assert_saved_campaign_unchanged(engine, checkpoint, committed, before_files)

        if not host_first:
            # Exercise the retirement receipt against the stock capture without
            # leaving this private pair. Re-enroll the same capture for recovery.
            arguments = (engine.bridge, draft.visit, "host", draft.members["host"].pawn, draft.identifier)
            for _ in range(2):
                assert await host.resident_wipe.command(*arguments, "retire", character) is True
            retired = (engine.bridge, draft.visit, character, pawn, draft.identifier)
            try:
                await host.resident_wipe.command(*retired, "prepare", draft.rules.argument(()))
            except RuntimeError as error:
                assert str(error) == "native_wipe_owner_unavailable"
            else:
                raise AssertionError("A retired native capture could still prepare a partition")
            assert await host.resident_wipe.command(*retired, "capture") == draft.manifests[character]
            assert await _wipe_action(fixture, 107, "continue", "stock-party-wipe-continue", 2) == [selection]

        def recovered():
            if host.party["wipe"] is not None or host.resident_wipe.draft is not None or not same_world():
                return None
            return next((row for row in worker_events(host.control) if row.get("event") == "native_resident_wipe_recovered"
                         and row.get("wipe_id") == first["wipe"]), None)

        if mode == "preserve":
            receipt = await _verify_wipe_lease_expiry(shared, host, engine.bridge, identity, names, character,
                                                     first["wipe"], recovered)
        else:
            receipt = await wait_for(recovered, f"same-map {mode} wipe placement and both Continue receipts", timeout=18)
        assert receipt["map"] == identity["map"] and receipt["confirmed"] == 2, receipt
        local = await _wipe_state(fixture, "local")
        remote = await _wipe_state(fixture, pawn)
        _wipe_recovered(local, host_before, staging, host_items[0])
        _wipe_recovered(remote, guest_before, staging, guest_items[0])
        assert math.dist(local["position"], remote["position"]) >= 90, (local, remote)
        _assert_saved_campaign_unchanged(engine, checkpoint, committed, before_files)
        bags = {}
        if mode == "extract":
            assert await _wipe_action(fixture, 104, "keep-slots", "stock-party-wipe-keep-slots", 2) == ["0"]
            for name, owner, item in (("host_bag", "host", host_items[1]), ("guest_bag", character, guest_items[1])):
                bag_id = draft.bag_id(owner)
                row = host.party["native_backpacks"][bag_id]
                dropped = draft.plans[owner].dropped
                assert row["owner_id"] == owner and row["claimed"] is False and row["count"] == len(dropped), row
                assert item in dropped, (item, dropped)
                bags[name] = {"id": bag_id, "dropped": list(dropped),
                              **{key: row[key] for key in ("owner_id", "position", "count")}}
        _write(shared, f"b-{names}-recovered", identity, wipe=first["wipe"], receipt=receipt, **bags)
        guest = await _read(shared, f"a-{names}-proof", identity, timeout=45 if bags else 14)
        assert guest["verified"] and guest["wipe"] == first["wipe"]
        assert math.dist(remote["position"], guest["after"]["position"]) <= 55, (remote, guest)
        if bags:
            assert guest["bone_recovered"] and host.party["native_backpacks"][bags["guest_bag"]["id"]]["claimed"]
            _bone_recovered(remote, await _wipe_state(fixture, pawn), bags["guest_bag"])
            bag = bags["host_bag"]
            await _bone_action(fixture, "interact", bag, b"stock-party-bone-interact")
            try:
                await wait_for(lambda: host.party["native_backpacks"][bag["id"]]["claimed"],
                               "host's exact stock bone pile claim", timeout=12)
                await _bone_action(fixture, "visible", bag, b"stock-party-bone-absent")
                _bone_recovered(local, await _wipe_state(fixture, "local"), bag)
            finally:
                await _bone_action(fixture, "restore", None, b"stock-party-bone-restored")
        _write(shared, f"b-{names}-proof", identity, verified=True, wipe=first["wipe"],
               guest_first=not host_first, host_waiting=waiting, host=local, guest_authority=remote, rest_actor=actor,
               rest_position=staging["position"], driver_unchanged=True, campaign_unchanged=True,
               bone_recovered=bool(bags), verified_after_collection=mode == "extract",
               guest_lease_expiry=mode == "preserve", native_selection_retirement=mode == "preserve",
               native_prepared_retirement=mode == "extract", native_recovery_replayed=mode == "preserve")
        cases[mode] = {"wipe": first["wipe"], "host_selected": selection, "guest_selected": first["selected"],
                       "rest": actor, "health": [local["health"], remote["health"]],
                       "regen": [local["regen"], remote["regen"]], "guest_first": not host_first}

    await _wipe_action(fixture, 104, "restore", "stock-party-wipe-rules-restored", 1)
    assert same_world()
    _assert_saved_campaign_unchanged(engine, checkpoint, committed, before_files)
    _write(shared, "b-stock-wipe-proof", identity, verified=True, cases=cases, stock_continue=True,
           rules_restored=True, driver_unchanged=True, campaign_unchanged=True)


def _travel_wipe_recovered(state, before, rest_position):
    assert state["name"] != before["name"] and not state["dead"] and not state["downed_gate"], state
    assert state["jump"] == before["jump"] > 0 and not state["aiming"] and not state["held_prop"] and not state["grip"], state
    assert state["maximum"] == before["maximum"] and state["health"] == state["regen"] == state["maximum"], state
    assert state["inventory"] == before["inventory"], (state["inventory"], before["inventory"])
    assert math.dist(state["position"], rest_position) <= 260, (state, rest_position)


async def prove_guest_wipe_travel(shared, fixture, client, identity):
    assert identity["map"] == CROSSROADS
    before_files = fingerprint(client.bridge.process.profile)
    stage = await _read(shared, "b-stock-wipe-travel-staged", identity)
    assert (stage["destination"], stage["bed"]) == (OBSERVATORY, _expected_observatory_rest(shared)[2]), stage
    own = stage["guest_items"]
    assert len(own) == 2 and own[0] != own[1], stage
    # Host posture can settle before the owning guest applies the same revive.
    await _await_posture(fixture, "local", lambda row: _standing_before_trial(row, identity["pawn"]), action=176)
    await _wipe_action(fixture, 104, "|".join(own), "stock-party-wipe-guest-seeded", 1)
    before = await _wipe_state(fixture, "local")
    assert before["name"] == identity["pawn"] and set(own) <= _wipe_guid_set(before), before
    assert not set(stage["host_items"]) & _wipe_guid_set(before), before
    _write(shared, "a-stock-wipe-travel-seeded", identity, before=before)

    await _read(shared, "b-stock-wipe-travel-host-screen", identity, timeout=18)
    guest_wipe = client.resident_wipe

    def mounted():
        offer = guest_wipe.frame(client)
        if offer is None or not guest_wipe.shown or guest_wipe.key != offer[0]:
            return None
        session, visit, area, pawn, scope, wipe = guest_wipe.key
        if (session, visit, area, pawn, scope) == (
                identity["session"], identity["visit"], CROSSROADS, identity["pawn"], identity["scope"]):
            return wipe
        return None

    try:
        offered_wipe = await wait_for(mounted, "the guest worker's scoped stock chooser receipt", timeout=3)
    except AssertionError as error:
        raise AssertionError(
            f"{error}. Captured={guest_wipe.captured}, shown={guest_wipe.shown}, "
            f"scope={guest_wipe.key!r}, last native refusal={guest_wipe.last_error!r}"
        ) from error
    _write(shared, "a-stock-wipe-travel-guest-projected", identity, wipe=offered_wipe)
    initial = await _wipe_screen(fixture)
    assert await _wipe_action(fixture, 107, "continue", "stock-party-wipe-continue", 2) == ["-"]

    def acknowledged():
        frame = client.gameplay.get(native_resident_wipe.FRAME, {})
        if ((frame.get("session"), frame.get("epoch"), frame.get("map")) ==
                (identity["session"], identity["visit"], CROSSROADS)
                and frame.get("id") == offered_wipe and frame.get("confirmed") == []
                and frame.get("limit") is None and frame.get("awaiting") == 1):
            return frame
        return None

    accepted = await wait_for(acknowledged, "the guest's first cross-map Continue", timeout=14)
    waiting = await _wipe_screen(fixture, enabled=False)
    assert waiting["widget"] == initial["widget"], (waiting, initial)
    frozen = await _wipe_state(fixture, "local")
    assert _down(frozen, before) and frozen["inventory"] == before["inventory"] and frozen["selected"] == before["selected"], frozen
    assert fingerprint(client.bridge.process.profile) == before_files
    _write(shared, "a-stock-wipe-travel-waiting", identity, wipe=accepted["id"], waiting=waiting, frozen=frozen)

    arrived = await message(shared / "b-stock-wipe-travel-arrived.json", lambda row: (
        row.get("session"), row.get("source_visit"), row.get("map"), row.get("wipe")
    ) == (identity["session"], identity["visit"], OBSERVATORY, accepted["id"]), timeout=55)
    visit = arrived["visit"]

    def returned():
        frame = client.last_game
        local = frame.get("pawns", {}).get("local", {}).get("name")
        if (visit != identity["visit"] and local and local != identity["pawn"]
                and client.stock_interaction_scope() == (identity["session"], visit, OBSERVATORY, local)
                and frame.get("state") == "connected" and frame.get("server_connection") is True
                and frame.get("save_scope") == identity["scope"] and frame["sequence"] > identity["sequence"]):
            return frame
        return None

    frame = await wait_for(returned, "a fresh native guest visit and private save after the wipe", timeout=16)
    arrived_identity = {**identity, "map": OBSERVATORY, "visit": visit, "sequence": frame["sequence"],
                        "pawn": frame["pawns"]["local"]["name"]}
    fixture.reset_wipe_token()
    after = await _wipe_state(fixture, "local")
    assert after["name"] == arrived_identity["pawn"], after
    _travel_wipe_recovered(after, before, arrived["rest_position"])
    assert math.dist(after["position"], arrived["guest_authority"]["position"]) <= 55, (after, arrived)
    assert fingerprint(client.bridge.process.profile) == before_files
    _write(shared, "a-stock-wipe-travel-proof", arrived_identity, verified=True, source_visit=identity["visit"],
           wipe=accepted["id"], before=before, after=after, guest_first=True, stock_continue=True, no_guest_save=True)
    return arrived_identity


def wipe_travel_pending_escrows(state):
    rows = []
    for ledger in (native_loot.STATE_KEY, native_guest_drop_record.STATE):
        for key, item in state.get(ledger, {}).items():
            escrow = item.get("escrow") or {}
            if (escrow.get("pending") is True and escrow.get("map") == CROSSROADS and escrow.get("slot")
                    and (ledger != native_loot.STATE_KEY or not runtime_crate(key))):
                rows.append({"ledger": ledger, "key": key, "slot": escrow["slot"]})
    return rows


def verify_wipe_travel_escrows(host, revision, pending, destination):
    source = runtime.read_json(host.store.previous_path)
    assert (source["revision"], source["world"]["map"]) == (revision, CROSSROADS), source["revision"]
    records = []
    for witness in pending:
        ledger, key, slot = (witness[field] for field in ("ledger", "key", "slot"))
        persisted = source["world"]["party"][ledger][key]["escrow"]
        assert (persisted["slot"], persisted["map"], persisted.get("pending")) == (slot, CROSSROADS, None), persisted
        native_host_save.verify_record(host.native_profile, persisted)
        assert destination["world"]["party"][ledger][key]["escrow"] == persisted, (witness, persisted)
        assert host.party[ledger][key]["escrow"] == persisted, (witness, persisted)
        records.append({**witness, "source": persisted})
    return records


async def prove_host_wipe_travel(shared, fixture, engine, host, identity, character, pawn, checkpoint):
    source = host.last_game
    assert identity["map"] == source["map"] == CROSSROADS and host.zone_epoch == identity["visit"], source
    assert source.get(native_resident_wipe.CAPABILITY) is True
    rest_actor, rest_placement, rest_bed = _expected_observatory_rest(shared)
    revision = checkpoint(engine)["revision"]
    before_files = fingerprint(engine.profile, engine.session_directory)
    await prepare_standing_guest(shared, fixture, host, identity, character, pawn, "wipe-travel", actions=(176, 177))
    pending_escrows = await wait_for(lambda: wipe_travel_pending_escrows(host.party),
                                     "a real pending Crossroads crate or drop escrow before wipe", timeout=1.5)
    _write(shared, "b-stock-wipe-travel-source-escrows", identity, pending=pending_escrows)
    source_driver = source["native_roster"]["driver"]
    source_scope = source["save_scope"]
    host_items = [uuid.uuid4().hex.upper() for _ in range(2)]
    guest_items = [uuid.uuid4().hex.upper() for _ in range(2)]
    staged = await _wipe_action(fixture, 104, "|".join(("travel", pawn, *host_items, *guest_items)),
                                "stock-party-wipe-travel-staged", 8)
    assert staged == [CROSSROADS, OBSERVATORY, rest_bed, *host_items, *guest_items], staged
    own_before = await _wipe_state(fixture, "local")
    guest_before = await _wipe_state(fixture, pawn)
    assert set(host_items) <= _wipe_guid_set(own_before) and set(guest_items) <= _wipe_guid_set(guest_before)
    assert not (set(host_items) & _wipe_guid_set(guest_before) or set(guest_items) & _wipe_guid_set(own_before))
    _write(shared, "b-stock-wipe-travel-staged", identity, destination=OBSERVATORY, bed=rest_bed,
           host_items=host_items, guest_items=guest_items)
    seeded = await _read(shared, "a-stock-wipe-travel-seeded", identity)
    assert _wipe_shared_inventory(seeded["before"]) == _wipe_shared_inventory(guest_before), (seeded, guest_before)

    _write(shared, "b-stock-wipe-travel-lethal-attempted", identity, guest_pawn=pawn)
    hit = await _wipe_action(fixture, 101, pawn, "stock-party-fatal-fired", 5)
    assert hit[0] == pawn and hit[-1] == "0", hit
    await _await_posture(fixture, pawn, lambda row: _down(row, guest_before, mirror=True))
    assert host.party["wipe"] is None and host.party["players"]["host"]["downed"] is False
    assert await _wipe_action(fixture, 105, "local", "stock-party-wipe-host-fatal", 2) == [own_before["name"]]
    initial = await _wipe_screen(fixture)
    _write(shared, "b-stock-wipe-travel-host-screen", identity, screen=initial)
    waited = await _read(shared, "a-stock-wipe-travel-waiting", identity, timeout=18)
    draft = host.resident_wipe.draft
    travel = host.resident_wipe.travel
    identifier = waited["wipe"]
    assert draft and draft.identifier == identifier and draft.members.keys() == {"host", character}
    assert draft.rules.keep_slots is None and not draft.rules.drop_bone_pile and not draft.rules.lose_slot_per_death
    assert draft.choices.keys() == {character} and draft.choices[character][1] == () and not draft.can_commit
    assert travel and travel.route.bed == rest_bed and travel.route.destination == OBSERVATORY and travel.vitals == {}
    assert travel.source_revision is None and host.party["pending_spawns"] == {} and not host.transitioning
    assert await _wipe_screen(fixture) == initial
    frozen = await _wipe_state(fixture, "local")
    guest_frozen = await _wipe_state(fixture, pawn)
    assert _down(frozen, own_before) and _down(guest_frozen, guest_before, mirror=True)
    assert (frozen["inventory"], guest_frozen["inventory"], frozen["selected"], guest_frozen["selected"]) == (
        own_before["inventory"], guest_before["inventory"], own_before["selected"], guest_before["selected"])
    assert (host.zone_epoch, host.last_game["map"], host.last_game["native_roster"]["driver"]) == (
        identity["visit"], CROSSROADS, source_driver)
    assert checkpoint(engine)["revision"] == revision and fingerprint(engine.profile, engine.session_directory) == before_files

    assert await _wipe_action(fixture, 107, "continue", "stock-party-wipe-continue", 2) == ["-"]

    def recovered():
        if (host.zone_epoch != travel.epoch or host.last_game.get("map") != OBSERVATORY or host.transitioning
                or host.party["wipe"] is not None or host.resident_wipe.draft is not None):
            return None
        return next((row for row in worker_events(host.control)
                     if row.get("event") == "native_resident_wipe_recovered" and row.get("wipe_id") == identifier
                     and row.get("map") == OBSERVATORY and row.get("travelled") is True), None)

    receipt = await wait_for(recovered, "confirmed stock wipe and guest reattachment on the new Observatory visit", timeout=48)
    frame = host.last_game
    destination_driver = frame["native_roster"]["driver"]
    owner = host.native_recipients().get(character, {})
    guest_pawn = owner.get("pawn")
    assert receipt["confirmed"] == 2 and travel.epoch != identity["visit"] and destination_driver != source_driver
    assert frame["state"] == "hosting" and frame["save_scope"] == source_scope and frame["remote_clients"] == 1
    assert frame["sequence"] > source["sequence"] and owner.get("connected") and guest_pawn and guest_pawn != pawn, owner
    arrival = frame[native_resident_wipe.STOCK_ARRIVAL]
    anchor = arrival["anchor"]
    assert (arrival["id"], arrival["map"], anchor[:4]) == (
        identifier, OBSERVATORY, ["rest", rest_actor, rest_placement, rest_bed]), arrival
    position = list(map(float, anchor[4:7]))
    assert all(map(math.isfinite, position)) and anchor[10:13] == ["0", "0", "0"], anchor
    committed = checkpoint(engine)
    guest_save = character_state(committed, character)["native_guest_save"]
    native_host_save.guest_record(host.native_profile, guest_save, character)
    assert committed["world"]["map"] == OBSERVATORY and guest_save["map"] == CROSSROADS
    assert travel.generations == {character: guest_save}, (travel.generations, guest_save)
    rebound = frame["native_guest_save_member_frames"][guest_pawn]
    assert (rebound["state"], rebound["slot"], rebound["pawn"]) == ("restored", guest_save["slot"], guest_pawn), rebound
    departure = next(row for row in worker_events(host.control) if row.get("event") == "zone_travel_ready"
                     and row.get("epoch") == travel.epoch)
    assert (departure["source"], departure["destination"], departure["revision"]) == (
        CROSSROADS, OBSERVATORY, committed["revision"]), departure
    assert committed["revision"] > travel.source_revision > revision, committed["revision"]
    carried_escrows = verify_wipe_travel_escrows(host, travel.source_revision, pending_escrows, committed)

    fixture.reset_wipe_token()
    local = await _wipe_state(fixture, "local")
    remote = await _wipe_state(fixture, guest_pawn)
    assert (local["name"], remote["name"]) == (frame["pawns"]["local"]["name"], guest_pawn)
    _travel_wipe_recovered(local, own_before, position)
    _travel_wipe_recovered(remote, guest_before, position)
    assert math.dist(local["position"], remote["position"]) >= 90, (local, remote)
    destination = {**identity, "map": OBSERVATORY, "visit": travel.epoch}
    _write(shared, "b-stock-wipe-travel-arrived", destination, source_visit=identity["visit"], wipe=identifier,
           rest_position=position, guest_authority=remote)
    guest = await _read(shared, "a-stock-wipe-travel-proof", destination, timeout=22)
    assert guest["verified"] and guest["wipe"] == identifier, guest
    assert _wipe_shared_inventory(guest["after"]) == _wipe_shared_inventory(remote), (guest, remote)
    await _wipe_action(fixture, 104, f"restore-travel|{identifier}", "stock-party-wipe-rules-restored", 1)
    assert checkpoint(engine)["revision"] == committed["revision"]
    _write(shared, "b-stock-wipe-travel-proof", destination, verified=True, source_visit=identity["visit"],
           wipe=identifier, guest_pawn=guest_pawn, guest_save=guest_save, source_driver=source_driver,
           destination_driver=destination_driver, arrival=arrival, departure=departure, receipt=receipt,
           host=local, guest_authority=remote, stock_continue=True, guest_first=True, rules_restored=True,
           carried_escrows=carried_escrows)
    return {**destination, "pawn": guest_pawn, "sequence": frame["sequence"]}

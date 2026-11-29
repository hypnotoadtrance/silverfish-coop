"""Exercise a lethal stock hit and a teammate's stock Interact in the private pair."""

import asyncio
import math

from tools.silverfish import runtime

from ._native_resident_host_detached_save_fixture import fingerprint, message, wait_for, worker_events


def _matches(expected, row):
    return all(row.get(key) == expected[key] for key in ("session", "visit", "map"))


def _write(shared, name, identity, **fields):
    runtime.write_json(shared / f"{name}.json", {**identity, **fields})


async def _read(shared, name, identity, timeout=14):
    return await message(shared / f"{name}.json", lambda row: _matches(identity, row), timeout=timeout)


async def _action(fixture, action, pawn):
    async with asyncio.timeout(8):
        while (answer := await fixture.action(action, pawn)) == b"zone_fixture_pause_lease_unavailable":
            await asyncio.sleep(.1)
    return answer.decode("utf-8").split("\t")


async def _posture(fixture, pawn):
    row = await _action(fixture, 102, pawn)
    assert len(row) == 7 and row[0] == "stock-party-posture", row
    _, name, health, dead, crouched, blocked, jump = row
    assert all(bit in {"0", "1"} for bit in (dead, crouched, blocked)) and math.isfinite(float(health)), row
    return dict(name=name, health=float(health), dead=dead == "1", crouched=crouched == "1",
                blocked=blocked == "1", jump=int(jump))


async def _await_posture(fixture, pawn, condition):
    last = None
    try:
        async with asyncio.timeout(10):
            while True:
                last = await _posture(fixture, pawn)
                if condition(last):
                    return last
                await asyncio.sleep(.1)
    except TimeoutError as error:
        raise AssertionError(f"Stock party posture did not settle: {last!r}") from error


def _down(row, baseline):
    return (row["name"] == baseline["name"] and not row["dead"] and row["crouched"]
            and row["blocked"] and row["jump"] == 0 and row["health"] <= 1.001)


def _standing(row, baseline, health):
    return (row["name"] == baseline["name"] and not row["dead"] and row["jump"] == baseline["jump"]
            and row["blocked"] == baseline["blocked"] and health - .01 <= row["health"] <= health + 3)


async def prove_guest_party(shared, fixture, client, identity):
    before = fingerprint(client.bridge.process.profile)
    baseline = await _posture(fixture, "local")
    assert not baseline["dead"] and baseline["health"] > 0 and baseline["jump"] > 0, baseline
    _write(shared, "a-stock-party-initial", identity, posture=baseline)
    await _read(shared, "b-stock-party-downed", identity)
    downed = await _await_posture(fixture, "local", lambda row: _down(row, baseline))
    _write(shared, "a-stock-party-downed", identity, posture=downed)
    revive = await _read(shared, "b-stock-party-standing", identity)
    standing = await _await_posture(fixture, "local", lambda row: _standing(row, baseline, revive["health"]))
    assert fingerprint(client.bridge.process.profile) == before
    _write(shared, "a-stock-party-proof", identity, verified=True, before=baseline, downed=downed,
           standing=standing, guest_files_unchanged=True)


async def prove_host_party(shared, fixture, engine, host, identity, character, pawn, checkpoint):
    revision = checkpoint(engine)["revision"]
    before = fingerprint(engine.profile, engine.session_directory)
    await _read(shared, "a-stock-party-initial", identity)
    await wait_for(lambda: host.resident_party.visit, "the native party death scope")
    receiver = host.native_recipients()[character]
    maximum = host.last_game["pawns"][receiver["alias"]]["max_health"]
    baseline = await _posture(fixture, pawn)
    local = await _posture(fixture, "local")
    assert not baseline["dead"] and baseline["health"] > 0 and baseline["jump"] > 0, baseline
    prior = {row["operation_id"] for row in worker_events(host.control)
             if row.get("event") == "gameplay_action" and row.get("operation_id")}

    def receipts(effect):
        return [row for row in worker_events(host.control) if row.get("event") == "gameplay_action"
                and row.get("operation_id") not in prior and row.get("effect") == effect and row.get("target") == character]

    fired = await _action(fixture, 101, pawn)
    assert len(fired) == 5 and fired[:2] == ["stock-party-fatal-fired", pawn] and fired[4] == "0", fired
    await wait_for(lambda: receipts("downed"), "exact native fatal-hit receipt")
    downed = await _await_posture(fixture, pawn, lambda row: _down(row, baseline))
    _write(shared, "b-stock-party-downed", identity, posture=downed)
    await _read(shared, "a-stock-party-downed", identity)
    interacted = await _action(fixture, 103, pawn)
    assert interacted == ["stock-party-revive-interact", pawn], interacted
    acknowledgments = await wait_for(lambda: receipts("revive"), "the stock teammate Interact revive", timeout=10)
    health = max(1., float(maximum) * .10)
    assert len(acknowledgments) == 1 and math.isclose(acknowledgments[0]["health"], health), acknowledgments
    standing = await _await_posture(fixture, pawn, lambda row: _standing(row, baseline, health))
    _write(shared, "b-stock-party-standing", identity, posture=standing, health=health)
    guest = await _read(shared, "a-stock-party-proof", identity)
    assert guest["verified"] is True and guest["guest_files_unchanged"] is True
    after = await _posture(fixture, "local")
    assert after["name"] == local["name"] and not after["dead"] and after["health"] >= local["health"] - .01, after
    assert len(receipts("downed")) == 1 and len(receipts("revive")) == 1
    assert checkpoint(engine)["revision"] == revision and fingerprint(engine.profile, engine.session_directory) == before
    _write(shared, "b-stock-party-proof", identity, verified=True, host_mirror=pawn, downed=downed,
           standing=standing, host_health_unchanged=True, campaign_unchanged=True)

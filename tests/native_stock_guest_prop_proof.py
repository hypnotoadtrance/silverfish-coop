"""Exercise a guest's stock placed typewriter through the ordinary paired runtime."""

import asyncio
import math
import time

from tools.silverfish import native_prop_carry, party, runtime
from tools.silverfish.travel import CROSSROADS

from ._native_resident_host_detached_save_fixture import fingerprint, message, wait_for, worker_events


STOCK_GUEST_PROP_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_GUEST_PROP_PROOF"
ACTOR = f"{CROSSROADS}.CrossRoads_P:PersistentLevel.Prop_TypeWriter_C_3"
FULL_ACTOR = f"Prop_TypeWriter_C {ACTOR}"
ATTEMPTS = 3
RELEASE_REQUEST = "b-stock-guest-prop-release-request"
HOLD_REQUEST = "b-stock-guest-prop-hold-request"
HOLD_WINDOW_NS = 3_000_000_000
HOLD_PAIR_GAP_NS = 150_000_000
HOLD_BODY_DISTANCE_CM = 65
HOLD_TARGET_DISTANCE_CM = 1
HOLD_TARGET_ANGLE_DEG = 1
MAX_HOLD_SAMPLES = 32
MAX_RELEASE_SAMPLES = 96
RELEASE_WINDOW_NS = 6_000_000_000
RELEASE_SETTLED_TAIL_NS = 650_000_000
RELEASE_LATEST_PAIR_NS = 300_000_000


def _matches(identity, row):
    return all(row.get(key) == identity[key] for key in ("session", "visit", "map"))


def _write(shared, name, identity, **fields):
    runtime.write_json(shared / f"{name}.json", {**identity, **fields})


async def _read(shared, name, identity, *, timeout=9):
    return await message(shared / f"{name}.json", lambda row: _matches(identity, row), timeout=timeout)


async def _read_guest_prop_samples(shared, identity, phase, limit, *, timeout=9):
    path = shared / f"a-stock-guest-prop-{phase}-samples.json"

    def read():
        try:
            # Allow 1 KiB per bounded pose plus 4 KiB for visit metadata.
            row = runtime.read_json(path, limit=(limit + 4) * 1024)
        except (FileNotFoundError, PermissionError):
            return None
        if not _matches(identity, row):
            return None
        samples = row.get("samples")
        if not isinstance(samples, list) or len(samples) > limit:
            raise ValueError(f"Invalid stock typewriter {phase} sample count")
        return row

    return await wait_for(read, path.name, timeout=timeout)


async def _read_host_grip(shared, name, identity):
    observed = asyncio.create_task(_read(shared, name, identity))
    release = asyncio.create_task(_read(shared, RELEASE_REQUEST, identity))
    try:
        done, _ = await asyncio.wait((observed, release), return_when=asyncio.FIRST_COMPLETED)
        if release in done and release.exception() is None:
            request = release.result()
            raise AssertionError(f"The host requested stock typewriter release: {request['reason']}")
        return await observed
    finally:
        for task in (observed, release):
            task.cancel()
        await asyncio.gather(observed, release, return_exceptions=True)


async def _fixture(fixture, action, pawn="local"):
    async with asyncio.timeout(8):
        while (raw := await fixture.action(action, pawn)) == b"zone_fixture_pause_lease_unavailable":
            await asyncio.sleep(.1)
    return raw.decode("utf-8")


def _numbers(fields):
    numbers = tuple(float(value) for value in fields)
    assert all(math.isfinite(value) for value in numbers), fields
    return numbers


async def stage_stock_guest_prop(fixture, pawn):
    stage = (await _fixture(fixture, 97, pawn)).split("\t")
    assert len(stage) == 5 and stage[:2] == ["stock-guest-prop-staged", ACTOR], stage
    return _numbers(stage[2:])


async def restore_stock_guest_prop(fixture, pawn):
    return await _fixture(fixture, 100, pawn)


async def _restore_after_release(fixture, pawn):
    try:
        async with asyncio.timeout(10):
            while (restored := await restore_stock_guest_prop(fixture, pawn)) == "stock_guest_prop_fixture_stage_body_busy":
                await asyncio.sleep(.10)
            return restored
    except TimeoutError as error:
        raise AssertionError("The authoritative stock typewriter grip did not clear before restoration") from error


async def await_stock_guest_prop_approach(client, position, *, identity=None, tolerance=65,
                                         label="the guest's stock typewriter approach"):
    latest = None

    def approached():
        nonlocal latest
        frame = client.last_game
        pawn = frame.get("pawns", {}).get("local", {})
        if identity is not None and (client.host_session, client.zone_epoch, frame.get("map"), pawn.get("name")) != (
                identity["session"], identity["visit"], identity["map"], identity["pawn"]):
            return None
        latest = pawn.get("location")
        if (not isinstance(latest, (list, tuple)) or len(latest) != 3
                or any(type(axis) not in (float, int) or not math.isfinite(axis) for axis in latest)):
            return None
        return latest if math.dist(latest, position) < tolerance else None

    try:
        return await wait_for(approached, label, timeout=6)
    except AssertionError as error:
        raise AssertionError(f"Timed out waiting for {label} at {position!r}, last readback {latest!r}") from error


async def _body(fixture, pawn):
    report = await _fixture(fixture, 96, pawn)
    row = report.split("\t")
    assert (len(row) in (17, 23, 28) and row[:2] == ["stock-guest-prop-sample", ACTOR]
            and row[13] in {"guest", "other", "-"}
            and all(row[i] in {"0", "1"} for i in (11, 12, 14, 15)) and row[16] in {"0", "1", "2", "3"}), report
    if row[16] == "0":
        # A placed body can remain a local map actor until the stock channel opens.
        assert pawn == "local" and row[14:16] == ["0", "0"], report
    values = _numbers(row[2:11])
    network = None
    if len(row) == 28:
        assert row[17] == "network" and all(flag in {"0", "1"} for flag in row[24:26]), report
        pose = _numbers(row[18:24])
        network = {"location": pose[:3], "rotation": pose[3:],
                   "sleeping": row[24] == "1", "physics": row[25] == "1",
                   "dormancy": int(row[26]), "awake": int(row[27])}
    return {
        "actor": row[1], "position": values[:3], "rotation": values[3:6], "velocity": values[6:9],
        "held": row[11] == "1", "guest_grip": row[12] == "1", "holder": row[13],
        "replicated": row[14] == "1", "movement": row[15] == "1", "role": int(row[16]),
        "handle_target": _numbers(row[17:]) if len(row) == 23 else None,
        "network": network,
    }


def _free(pose):
    return not pose["held"] and not pose["guest_grip"] and pose["holder"] == "-"


def _held(pose):
    return pose["held"] and pose["guest_grip"] and pose["holder"] == "guest"


async def _observe(fixture, pawn, accept, label, *, timeout=7):
    seen = None
    try:
        async with asyncio.timeout(timeout):
            while True:
                seen = await _body(fixture, pawn)
                if accept(seen):
                    return seen
                await asyncio.sleep(.10)
    except TimeoutError as error:
        raise AssertionError(f"Guest typewriter {label} timed out with body readback {seen!r}") from error


def _body_converged(local, remote, *, distance=HOLD_BODY_DISTANCE_CM):
    return math.dist(local["position"], remote["position"]) <= distance


async def _observe_stable(fixture, pawn, accept, label):
    previous = None

    def stable(current):
        nonlocal previous
        matches = math.hypot(*current["velocity"]) < 12 and accept(current)
        settled = matches and previous is not None and _body_converged(previous, current, distance=4)
        previous = current if matches else None
        return settled

    return await _observe(fixture, pawn, stable, label)


def _released_body(pose, *, host):
    # A body held near a surface can settle almost where it was released.
    return (_free(pose) and pose["role"] == (3 if host else 1) and pose["movement"]
            and (not host or pose["replicated"]) and math.hypot(*pose["velocity"]) < 12)


async def _observe_release(fixture, pawn, shared, identity, side, receipt, end_ns):
    """Retain each seat's exact released body samples before either fixture restores its staging."""
    host = side == "b"
    samples, previous = [], None
    try:
        # A quiet pair of samples can precede another fall. Observe both seats
        # until the same deadline before choosing a contemporaneous final pose.
        async with asyncio.timeout(max(0., (end_ns - time.monotonic_ns()) / 1e9)):
            while len(samples) < MAX_RELEASE_SAMPLES:
                began = time.monotonic_ns()
                pose = await _body(fixture, pawn)
                ended = time.monotonic_ns()
                qualifies = _released_body(pose, host=host)
                settled = qualifies and previous is not None and _body_converged(previous, pose, distance=4)
                samples.append({"began_ns": began, "ended_ns": ended, "pose": pose, "settled": settled})
                previous = pose if qualifies else None
                await asyncio.sleep(.10)
    except TimeoutError:
        pass
    finally:
        _write(shared, f"{side}-stock-guest-prop-release-samples", identity, lease=receipt["lease"],
               release_sequence=receipt["sequence"], actor=receipt["actor"], end_ns=end_ns, samples=samples)
    return samples


def _stock_target(client, serial=None, moved_from=None):
    grip = client.last_game.get(native_prop_carry.TARGET, {})
    pose = grip.get("pose", ())
    if (grip.get("actor") == FULL_ACTOR and type(grip.get("grab")) is int and grip["grab"] > 0
            and (serial is None or grip["grab"] == serial) and len(pose) == 6 and all(map(math.isfinite, pose))
            and (moved_from is None or math.dist(pose[:3], moved_from) > 20)):
        return grip
    return None


async def _hold_samples(fixture, pawn, start_ns, lease_state):
    # Both isolated game processes use the same Windows monotonic clock.
    await asyncio.sleep(max(0, (start_ns - time.monotonic_ns()) / 1e9))
    deadline = start_ns + HOLD_WINDOW_NS
    samples, previous = [], None
    try:
        async with asyncio.timeout(max(0, (deadline - time.monotonic_ns()) / 1e9)):
            while len(samples) < MAX_HOLD_SAMPLES:
                began = time.monotonic_ns()
                pose = await _body(fixture, pawn)
                ended = time.monotonic_ns()
                wire = lease_state()
                matches = (wire is not None and _held(pose) and math.hypot(*pose["velocity"]) < 12
                           and (pose["role"] == 1 if pawn == "local" else
                                pose["role"] == 3 and pose["replicated"] and pose["movement"]))
                settled = matches and previous is not None and _body_converged(previous, pose, distance=4)
                samples.append({"began_ns": began, "ended_ns": ended, "pose": pose, "wire": wire,
                                "settled": settled})
                previous = pose if matches else None
                await asyncio.sleep(.10)
    except TimeoutError:
        pass
    return samples


def _paired_body_samples(host_samples, guest_samples):
    def timed(samples):
        return [(index, (row["began_ns"] + row["ended_ns"]) // 2, row["pose"])
                for index, row in enumerate(samples) if row["settled"]
                and row["ended_ns"] - row["began_ns"] <= HOLD_PAIR_GAP_NS]

    local = timed(guest_samples)
    pairs, after = [], -1
    for host, host_ns, host_pose in timed(host_samples):
        candidates = [(guest, guest_ns, guest_pose) for guest, guest_ns, guest_pose in local if guest > after]
        if not candidates:
            break
        guest, guest_ns, guest_pose = min(candidates, key=lambda row: abs(host_ns - row[1]))
        if abs(host_ns - guest_ns) > HOLD_PAIR_GAP_NS:
            continue
        host_target, guest_target = host_pose["handle_target"], guest_pose["handle_target"]
        pairs.append({"host": host, "guest": guest, "host_ns": host_ns, "guest_ns": guest_ns,
                      "body_gap_cm": math.dist(host_pose["position"], guest_pose["position"]),
                      "target_gap_cm": (math.dist(host_target[:3], guest_target[:3])
                                        if host_target and guest_target else None)})
        after = guest
    return pairs


def _settled_release_pair(host_samples, guest_samples, pairs, end_ns):
    recent = [pair for pair in pairs
              if min(pair["host_ns"], pair["guest_ns"]) >= end_ns - RELEASE_SETTLED_TAIL_NS]
    assert len(recent) >= 3, ("No sustained contemporaneous typewriter release readings", recent)
    final = recent[-1]
    assert min(final["host_ns"], final["guest_ns"]) >= end_ns - RELEASE_LATEST_PAIR_NS, final
    assert all(pair["body_gap_cm"] <= 35 for pair in recent), ("Released typewriter bodies diverged", recent)
    for name, samples in (("host", host_samples), ("guest", guest_samples)):
        assert all(row["settled"] for row in samples[recent[0][name]:]), (
            f"The {name} typewriter resumed movement during the final release readings", recent)
    return final


def _guest_pose_from_hold_pair(host_hold, guest_samples):
    pair = host_hold["paired"]
    index = pair["guest"]
    assert type(index) is int and 0 <= index < len(guest_samples), pair
    sample = guest_samples[index]
    began, ended = sample["began_ns"], sample["ended_ns"]
    assert (sample["settled"] and sample["wire"] is not None and 0 <= ended - began <= HOLD_PAIR_GAP_NS
            and pair["guest_ns"] == (began + ended) // 2
            and abs(pair["host_ns"] - pair["guest_ns"]) <= HOLD_PAIR_GAP_NS), (pair, sample)
    local, remote = sample["pose"], host_hold["pose"]
    assert _body_converged(local, remote), ("The paired stock typewriter bodies diverged", pair, local, remote)
    local_target, remote_target = local["handle_target"], remote["handle_target"]
    if local_target is not None and remote_target is not None:
        # Stock target transport rounds each coordinate and angle to a tenth.
        assert (math.dist(local_target[:3], remote_target[:3]) <= HOLD_TARGET_DISTANCE_CM
                and all(abs(math.remainder(left - right, 360)) <= HOLD_TARGET_ANGLE_DEG
                        for left, right in zip(local_target[3:], remote_target[3:], strict=True))), (
                            "The paired stock typewriter handle targets diverged", pair, local_target, remote_target)
    return local


async def prove_guest_stock_prop(shared, fixture, client, identity):
    assert identity["map"] == CROSSROADS
    before = fingerprint(client.bridge.process.profile)
    failure = None
    lease = serial = None
    try:
        for attempt in range(ATTEMPTS):
            staged = await _read(shared, f"b-stock-guest-prop-stage-{attempt}", identity)

            where = await await_stock_guest_prop_approach(client, staged["position"], identity=identity)
            if attempt == 0:
                origin = await _observe_stable(
                    fixture, "local",
                    lambda pose: _free(pose) and pose["role"] == 1 and pose["movement"]
                    and _body_converged(pose, staged["pose"], distance=30),
                    "guest baseline near the host's unheld body")
                _write(shared, "a-stock-guest-prop-initial", identity, pose=origin)
            reply = await _fixture(fixture, 98)
            _write(shared, f"a-stock-guest-prop-attempt-{attempt}", identity, reply=reply, guest_position=where)
            if not reply.startswith("stock_guest_prop_fixture_focus_missed"):
                break
        assert reply == f"stock-guest-prop-grab-dispatched\t{ACTOR}", reply
        grip = await wait_for(lambda: _stock_target(client), "the guest's scoped typewriter target", timeout=7)
        serial = grip["grab"]
        held = await _observe_stable(fixture, "local",
                                     lambda pose: _held(pose) and pose["role"] == 1 and _stock_target(client, serial),
                                     "stable guest replica stock grip")
        grip = _stock_target(client, serial)
        assert grip is not None, "The stock typewriter grip changed before the guest reported its settled body"
        _write(shared, "a-stock-guest-prop-held", identity, pose=held, grip=grip)
        request = await _read_host_grip(shared, HOLD_REQUEST, identity)
        lease = request["lease"]
        assert request["serial"] == serial and party.REQUEST_ID.fullmatch(lease), request

        def guest_lease():
            carry = client.prop_carry
            target = _stock_target(client, serial)
            if (client.stock_interaction_scope() != (identity["session"], identity["visit"], CROSSROADS, identity["pawn"])
                    or (carry.lease, carry.grab) != (lease, serial) or target is None):
                return None
            return {"target": target["pose"], "send_attempt_sequence": carry.sample, "last_sent_target": carry.last_pose}

        samples = await _hold_samples(fixture, "local", request["start_ns"], guest_lease)
        _write(shared, "a-stock-guest-prop-hold-samples", identity, lease=lease, serial=serial,
               start_ns=request["start_ns"], samples=samples)
        host_hold = await _read_host_grip(shared, "b-stock-guest-prop-held", identity)
        assert (host_hold["lease"], host_hold["serial"]) == (lease, serial), host_hold
        paired_guest = _guest_pose_from_hold_pair(host_hold, samples)
        before_turn = await _observe_stable(fixture, "local",
                                            lambda pose: _held(pose) and pose["role"] == 1
                                            and guest_lease() is not None
                                            and _body_converged(pose, paired_guest, distance=20),
                                            f"the same guest stock grip near its paired hold {paired_guest['position']}")

        target_before_turn = _stock_target(client, serial)
        assert target_before_turn is not None, "The verified typewriter grip changed before camera motion"
        assert await _fixture(fixture, 99) == f"stock-guest-prop-turned\t{ACTOR}"
        turned_target = await wait_for(lambda: _stock_target(client, serial, target_before_turn["pose"][:3]),
                                       "the same stock typewriter grip after camera motion", timeout=7)
        turned = await _observe_stable(fixture, "local",
                                       lambda pose: _held(pose) and pose["role"] == 1
                                       and math.dist(pose["position"], before_turn["position"]) > 20,
                                       "guest held position after camera motion")
        _write(shared, "a-stock-guest-prop-turned", identity, pose=turned, grip=turned_target, before_turn=before_turn)
        await _read_host_grip(shared, "b-stock-guest-prop-turned", identity)
    except BaseException as error:
        failure = error
        raise
    finally:
        try:
            released = await _fixture(fixture, 100)
            _write(shared, "a-stock-guest-prop-release", identity, lease=lease, serial=serial, reply=released)
            if failure is None:
                assert released == "stock-guest-prop-released\tstock-drop", released
            elif released not in ("stock-guest-prop-released\tstock-drop", "stock-guest-prop-released\tno-grip",
                                  "stock-guest-prop-released\talready-released"):
                failure.add_note(f"Guest typewriter cleanup returned {released!r}")
        except (AssertionError, RuntimeError, TimeoutError, OSError) as cleanup:
            if failure is None:
                raise
            failure.add_note(f"Guest typewriter cleanup failed with {cleanup!r}")

    await wait_for(lambda: _stock_target(client, grip["grab"]) is None,
                   "retirement of the released typewriter grip", timeout=5)
    release = await _read(shared, "b-stock-guest-prop-release", identity)
    host_release, end_ns = release["receipt"], release["end_ns"]
    assert (host_release["actor"], host_release["lease"], host_release["edge"]) == (FULL_ACTOR, lease, "drop")
    assert host_release["sequence"] > serial and host_release["release_pose_applied"] is True, host_release
    assert type(end_ns) is int and 0 < end_ns - time.monotonic_ns() <= RELEASE_WINDOW_NS, release
    release_samples = await _observe_release(fixture, "local", shared, identity, "a", host_release, end_ns)
    remote = await _read(shared, "b-stock-guest-prop-proof", identity)
    pair = remote["paired_release"]
    assert (remote["verified"] is True and (remote["release"]["lease"], remote["release"]["sequence"]) ==
            (lease, host_release["sequence"]) and type(pair["guest"]) is int and
            0 <= pair["guest"] < len(release_samples)), remote
    local = release_samples[pair["guest"]]
    dropped = local["pose"]
    assert (local["settled"] and pair["guest_ns"] == (local["began_ns"] + local["ended_ns"]) // 2 and
            end_ns - RELEASE_LATEST_PAIR_NS <= min(pair["guest_ns"], pair["host_ns"]) and
            abs(pair["guest_ns"] - pair["host_ns"]) <= HOLD_PAIR_GAP_NS and
            _body_converged(dropped, remote["dropped"], distance=35)), (pair, local, remote["dropped"])
    _write(shared, "a-stock-guest-prop-dropped", identity, pose=dropped, lease=lease,
           release_sequence=host_release["sequence"])
    assert fingerprint(client.bridge.process.profile) == before
    _write(shared, "a-stock-guest-prop-proof", identity, verified=True, origin=origin, held=held, turned=turned,
           dropped=dropped, grab_serial=grip["grab"], guest_files_unchanged=True)


async def prove_host_stock_guest_prop(shared, fixture, engine, identity, pawn, checkpoint):
    assert identity["map"] == CROSSROADS
    revision = checkpoint(engine)["revision"]
    before = fingerprint(engine.profile, engine.session_directory)
    control = fixture.worker.control
    prior = {event.get("lease") for event in worker_events(control) if event["event"] == "native_prop_carry_action"}

    def edge(operation, *, after=0, lease=None, exact_serial=None):
        return next((event for event in worker_events(control) if event["event"] == "native_prop_carry_action"
                     and event.get("edge") == operation and event.get("actor") == FULL_ACTOR and event.get("pawn") == pawn
                     and event.get("lease") not in prior and (lease is None or event["lease"] == lease)
                     and type(event.get("sequence")) is int and event["sequence"] > after
                     and (exact_serial is None or event["sequence"] == exact_serial)), None)

    origin = await _observe_stable(
        fixture, pawn, lambda pose: _free(pose) and pose["role"] == 3 and pose["replicated"] and pose["movement"],
        "host unheld body")
    failure = grab = end_ns = None
    try:
        for attempt in range(ATTEMPTS):
            position = await stage_stock_guest_prop(fixture, pawn)
            _write(shared, f"b-stock-guest-prop-stage-{attempt}", identity,
                   position=position, pose=origin, host_guest_pawn=pawn)
            if attempt == 0:
                local = await _read(shared, "a-stock-guest-prop-initial", identity, timeout=16)
                assert _body_converged(local["pose"], origin, distance=30), local
            opened = await _read(shared, f"a-stock-guest-prop-attempt-{attempt}", identity, timeout=12)
            reply = opened["reply"]
            if not reply.startswith("stock_guest_prop_fixture_focus_missed"):
                break
        assert reply == f"stock-guest-prop-grab-dispatched\t{ACTOR}", reply

        local = await _read(shared, "a-stock-guest-prop-held", identity)
        serial = local["grip"]["grab"]
        assert _held(local["pose"]) and math.hypot(*local["pose"]["velocity"]) < 12, local
        grab = await wait_for(lambda: edge("grab", exact_serial=serial),
                              "the host to accept this guest's typewriter grab", timeout=7)
        lease = grab["lease"]
        assert party.REQUEST_ID.fullmatch(lease), grab
        start_ns = time.monotonic_ns() + 350_000_000
        _write(shared, HOLD_REQUEST, identity, lease=lease, serial=serial, start_ns=start_ns)

        def host_lease():
            carry = fixture.worker.prop_carry
            holder = carry.holders.get(identity["character"])
            if (carry.epoch != identity["visit"] or holder is None or holder.get("closing")
                    or (holder["lease"], holder["sequence"], holder["pawn"], holder["actor"])
                    != (lease, serial, pawn, FULL_ACTOR)):
                return None
            return {"received_sequence": holder["sample"], "worker_pose": carry.poses.get(lease)}

        samples = await _hold_samples(fixture, pawn, start_ns, host_lease)
        _write(shared, "b-stock-guest-prop-hold-samples", identity, lease=lease, serial=serial,
               start_ns=start_ns, samples=samples)
        guest_samples = await _read_guest_prop_samples(shared, identity, "hold", MAX_HOLD_SAMPLES)
        assert (guest_samples["lease"], guest_samples["serial"], guest_samples["start_ns"]) == (
            lease, serial, start_ns), guest_samples
        pairs = _paired_body_samples(samples, guest_samples["samples"])
        _write(shared, "b-stock-guest-prop-hold-pairs", identity, lease=lease, serial=serial, pairs=pairs)
        latest = pairs[-1] if pairs else None
        assert latest and min(latest["host_ns"], latest["guest_ns"]) >= start_ns + HOLD_WINDOW_NS - 650_000_000, (
            "No contemporaneous settled typewriter readback at the end of the held pose")
        assert latest["body_gap_cm"] <= HOLD_BODY_DISTANCE_CM, ("The contemporaneous stock typewriter bodies diverged", latest)
        held = samples[latest["host"]]["pose"]
        _write(shared, "b-stock-guest-prop-held", identity, pose=held, lease=lease, serial=serial, paired=latest)

        local = await _read(shared, "a-stock-guest-prop-turned", identity)
        assert local["grip"]["grab"] == serial, local
        turned = await _observe_stable(fixture, pawn,
                                       lambda pose: _held(pose) and pose["role"] == 3
                                       and math.dist(pose["position"], held["position"]) > 20
                                       and _body_converged(pose, local["pose"]),
                                       "host held position after guest camera motion")
        _write(shared, "b-stock-guest-prop-turned", identity, pose=turned)
        release = await wait_for(lambda: edge("drop", after=serial, lease=grab["lease"]),
                                 "the host to accept this guest's typewriter release", timeout=9)
        end_ns = time.monotonic_ns() + RELEASE_WINDOW_NS
        _write(shared, "b-stock-guest-prop-release", identity, receipt=release, end_ns=end_ns)
        assert release.get("release_pose_applied") is True, release
        release_samples = await _observe_release(fixture, pawn, shared, identity, "b", release, end_ns)
        peer = await _read_guest_prop_samples(shared, identity, "release", MAX_RELEASE_SAMPLES, timeout=3)
        assert (peer["lease"], peer["release_sequence"], peer["actor"], peer["end_ns"]) == (
            lease, release["sequence"], FULL_ACTOR, end_ns), peer
        pairs = _paired_body_samples(release_samples, peer["samples"])
        _write(shared, "b-stock-guest-prop-release-pairs", identity, lease=lease, release_sequence=release["sequence"],
               end_ns=end_ns, pairs=pairs)
        paired_release = _settled_release_pair(release_samples, peer["samples"], pairs, end_ns)
        dropped = release_samples[paired_release["host"]]["pose"]
    except BaseException as error:
        failure = error
        try:
            _write(shared, RELEASE_REQUEST, identity, reason=str(error)[:1200] or type(error).__name__)
        except (OSError, TypeError, ValueError) as notice:
            failure.add_note(f"Guest typewriter release notice failed with {notice!r}")
        raise
    finally:
        try:
            restored = await _restore_after_release(fixture, pawn)
            if failure is not None and grab is not None:
                released = edge("drop", after=grab["sequence"], lease=grab["lease"])
                _write(shared, "b-stock-guest-prop-release", identity, receipt=released, end_ns=end_ns, restored=restored)
            if failure is None:
                assert restored == "stock-guest-prop-stage-restored\trestored", restored
            elif restored not in ("stock-guest-prop-stage-restored\trestored", "stock-guest-prop-stage-restored\tno-stage"):
                failure.add_note(f"Guest typewriter staging cleanup returned {restored!r}")
        except (AssertionError, RuntimeError, TimeoutError, OSError) as cleanup:
            if failure is None:
                raise
            failure.add_note(f"Guest typewriter staging cleanup failed with {cleanup!r}")

    assert checkpoint(engine)["revision"] == revision
    assert fingerprint(engine.profile, engine.session_directory) == before
    _write(shared, "b-stock-guest-prop-proof", identity, verified=True, origin=origin, held=held, turned=turned,
           dropped=dropped, grab=grab, release=release, paired_release=paired_release, host_guest_pawn=pawn,
           checkpoint_unchanged=True)
    guest = await _read(shared, "a-stock-guest-prop-proof", identity)
    assert guest["verified"] is True and guest["grab_serial"] == serial and guest["guest_files_unchanged"] is True, guest


async def prove_guest_stock_prop_impact(shared, fixture, client, identity):
    try:
        for attempt in range(ATTEMPTS):
            stage = await _read(shared, f"b-stock-guest-throw-grab-{attempt}", identity, timeout=15)
            await await_stock_guest_prop_approach(client, stage["position"], identity=identity)
            opened = await _fixture(fixture, 98)
            _write(shared, f"a-stock-guest-throw-grab-{attempt}", identity, reply=opened)
            if not opened.startswith("stock_guest_prop_fixture_focus_missed"):
                break
        assert opened == f"stock-guest-prop-grab-dispatched\t{ACTOR}", opened
        target = await _read(shared, "b-stock-guest-throw-target", identity)
        aimed = await _fixture(fixture, 244, f"local|{target['point']}")
        assert aimed == "stock-guest-throw-aimed", aimed
        await _observe_stable(fixture, "local", lambda pose: _held(pose) and math.hypot(*pose["velocity"]) < 30,
                              "typewriter ready to throw")
        local = await _fixture(fixture, 245)
        assert local == "stock-guest-throw-dispatched", local
        _write(shared, "a-stock-guest-throw-input", identity, reply=local)
        impact = await _read(shared, "b-stock-guest-throw-proof", identity, timeout=14)
        assert impact["verified"], impact
    finally:
        restored = await _fixture(fixture, 100)
        assert restored in ("stock-guest-prop-released\talready-released", "stock-guest-prop-released\tstock-drop",
                            "stock-guest-prop-released\tno-grip"), restored


async def prove_host_stock_guest_prop_impact(shared, fixture, engine, identity, pawn, checkpoint):
    before = checkpoint(engine)["revision"]
    control = fixture.worker.control
    prior = {event.get("lease") for event in worker_events(control) if event["event"] == "native_prop_carry_action"}

    def edge(action, lease=None):
        return next((event for event in worker_events(control) if event["event"] == "native_prop_carry_action"
                     and (event.get("edge"), event.get("actor"), event.get("pawn")) == (action, FULL_ACTOR, pawn)
                     and event.get("lease") not in prior and (lease is None or event["lease"] == lease)), None)

    armed = False
    try:
        for attempt in range(ATTEMPTS):
            approach = await stage_stock_guest_prop(fixture, pawn)
            _write(shared, f"b-stock-guest-throw-grab-{attempt}", identity, position=approach)
            response = await _read(shared, f"a-stock-guest-throw-grab-{attempt}", identity, timeout=15)
            if not response["reply"].startswith("stock_guest_prop_fixture_focus_missed"):
                break
        assert response["reply"] == f"stock-guest-prop-grab-dispatched\t{ACTOR}", response
        grab = await wait_for(lambda: edge("grab"), "host acceptance of the stock prop grip", timeout=8)
        stage = await _fixture(fixture, 243, pawn)
        tag, _, point = stage.partition("\t")
        assert tag == "stock-guest-throw-staged", stage
        armed = True
        _write(shared, "b-stock-guest-throw-target", identity, point=point)
        await _read(shared, "a-stock-guest-throw-input", identity)
        throw = await wait_for(lambda: edge("throw", grab["lease"]), "host acceptance of the stock throw", timeout=8)
        assert throw["sequence"] > grab["sequence"], throw
        samples = []
        try:
            async with asyncio.timeout(6):
                while True:
                    row = (await _fixture(fixture, 246, pawn)).split("\t")
                    assert len(row) == 8 and row[0] == "stock-guest-throw-contact", row
                    count, impulse, attributed, *state = _numbers(row[1:])
                    samples.append({"position": state[:3], "speed": state[3]})
                    if count and impulse > 0 and attributed:
                        break
                    await asyncio.sleep(.10)
        except TimeoutError:
            _write(shared, "b-stock-guest-throw-missed", identity, target=point, throw=throw,
                   samples=samples, last=row)
            raise
        assert checkpoint(engine)["revision"] == before
        _write(shared, "b-stock-guest-throw-proof", identity, verified=True, throw=throw, grab=grab,
               target=point, contacts=count, impulse=impulse, attributed=bool(attributed), samples=samples)
    finally:
        if armed:
            restored = await _fixture(fixture, 247, pawn)
            assert restored == "stock-guest-throw-restored", restored
        reset = await _restore_after_release(fixture, pawn)
        assert reset in ("stock-guest-prop-stage-restored\trestored", "stock-guest-prop-stage-restored\tno-stage"), reset

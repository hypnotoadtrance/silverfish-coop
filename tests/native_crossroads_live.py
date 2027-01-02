"""Crossroads checks on the already-admitted, isolated Direct IP pair."""
import asyncio
import re
from time import monotonic

from tests.pair_events import tv_playback_matches
from tools.silverfish.control import current_status
from tools.silverfish.__main__ import _events
from tools.silverfish.travel import OBSERVATORY, SCAV_BAR
from live_native_title_pair import read_until, runtime


def verify_player_impact(proof, log):
    """A shot stopped by scenery must never qualify as a friendly-fire pass."""
    target = None
    for step in proof["crossroads"]:
        guest = step["replies"].get("guest", {})
        if step["action"] == "player-read":
            target = guest["message"].split("|")[0]
        if step["action"] == "player-input":
            shot = int(guest["message"].split("|")[1])
            if target and re.fullmatch(r"Player_FP_C_\d+", target):
                area = proof["map"]
                actor = f"{area}.{area.rsplit('/', 1)[-1]}:PersistentLevel.{target}"
                token = f"Stock projectile fixture shot={shot} impact_actor={actor} "
                if any(token in line for line in log.splitlines()):
                    return {"shot": shot, "actor": target}
            raise RuntimeError(f"Guest shot {shot} did not register on the expected player {target}")
    raise RuntimeError("Missing guest friendly-fire shot")


async def run_crossroads(seats, shared, proof, review):
    if not __debug__:
        raise RuntimeError("Run paired checks with assertions enabled")
    both = ("host", "guest")
    pids = {role: seats[role].bridge.process.pid for role in both}
    steps = proof["crossroads"] = []
    issues = proof["crossroads_findings"] = []

    async def command(action, roles=both):
        start = monotonic()
        number = len(steps)
        step = {"action": action, "replies": {}}
        steps.append(step)
        runtime.write_json(shared / f"cr-{number}.json", dict(pids, action=action, roles=roles))
        for role in roles:
            row = await read_until(shared / f"cr-{number}-{role}.json", seats[role],
                                   lambda value: "verified" in value, timeout=12)
            step["replies"][role] = row
            if (row["pid"], row["role"], row["scope"], row["action"]) != (
                    pids[role], role, proof[role + "_avatar"]["scope"], action):
                raise RuntimeError("Unexpected Crossroads visit")
        step["seconds"] = round(monotonic() - start, 3)
        for role, row in step["replies"].items():
            if not row["verified"]:
                raise RuntimeError(f"{role} {action}: {row['error']}")
        values = [row["message"] for row in step["replies"].values()]
        if action != "scan" and not action.startswith("page-"):
            print(action, *values, flush=True)
        return values

    async def scan():
        first = await command("scan")
        for role, head in zip(both, first):
            total, *rows = head.split("|")
            while len(rows) < int(total):
                page, = await command("page-" + str(len(rows)), (role,))
                count, *more = page.split("|")
                assert count == total and more
                rows.extend(more)
            proof.setdefault("actors", {})[role] = rows

    async def read(action, expected):
        results = [value.split("|") for value in await command(action)]
        for role, row in zip(both, results):
            if row[1:1+len(expected)] != expected:
                raise AssertionError(f"{role} {action} got {row}, expected {expected}")
        if int(results[1][-1]) > 230:
            raise AssertionError(f"guest outside reach of {results[1]}")
        if results[0][:3] != results[1][:3]:
            raise AssertionError(f"{action} differs {results}")
        return results[0]

    async def jump():
        ground = await command("jump")
        await command("jump-input", ("guest",))
        trajectory = []
        for _ in range(7):
            await asyncio.sleep(.1)
            trajectory.append(await command("jump"))
        for i, row in enumerate(ground):
            stacks, velocity, base = row.split("|")
            assert stacks == "3", f"{both[i]} has {stacks} stacks"
            assert float(velocity) > 600, row
            peak = max(float(pair[i].split("|")[2]) for pair in trajectory) - float(base)
            proof.setdefault("jump_height", {})[both[i]] = round(peak, 1)
        assert ground[0].split("|")[1] == ground[1].split("|")[1], ground
        host, guest = proof["jump_height"].values()
        assert min(host, guest) > 220 and abs(host - guest) < 35, (host, guest)

    async def ammo_handoff():
        async def reserves():
            return [list(map(int, row.split("|"))) for row in await command("ammo-read")]

        host, guest = ("host",), ("guest",)
        before = await reserves()
        assert before[0][:2] == before[1][:2] and before[1][1] <= 1, before
        try:
            await command("ammo-open", host)
            await asyncio.sleep(.35)
            a, = await command("ammo-first", host)
            await asyncio.sleep(.35)
            b, = await command("ammo-second", host)
            assert a != b, (a, b)
        finally:
            for _ in range(5):
                if await command("ammo-close", host) == ["closed"]:
                    break
                await asyncio.sleep(.2)
            else:
                raise RuntimeError("Stock inventory stayed open after the drops")
        await asyncio.sleep(.75)
        await command("ammo-approach", host)
        for _ in range(12):
            if await command("ammo-approach", guest) == ["positioned"]:
                break
            await asyncio.sleep(.25)
        else:
            raise RuntimeError("Two projected ammo stacks never became available")
        await asyncio.sleep(.4)
        dropped = await reserves()
        assert [row[-1] for row in dropped] == [2, 2] and dropped[0][2:4] == before[0][2:4], dropped
        interrupt = proof.get("device_pass", False)
        await command("ammo-interrupt" if interrupt else "ammo-race", guest)
        race = steps[-1]["replies"]["guest"]
        assert race["first"] != race["second"] and len(race["receipts"]) == 2, race
        first, second = race["receipts"]
        operations = [first["operation"], second["operation"]]
        assert race["started"] == operations[::-1] and sorted(race["completed"]) == sorted(operations), race
        assert first["guid"] == second["guid"] and second["previous_item"] == first["revision"], race
        claims = [first["claim"], second["claim"]]
        assert len({row["drop_id"] for row in claims}) == len({row["guid"] for row in claims}) == 2, claims
        assert all(row["owner"] == "host" and row["quantity"] == 9 and row["state"] == "reclaimed"
                   and row["inventory_guid"] == first["guid"] for row in claims), claims
        initial, stacks = before[1][:2]
        assert claims[1].get("stack_merge") == dict(amount=9, before=initial + 9, after=initial + 18), claims
        # Keep event collection out of the gameplay workers. A staged seat
        # may expose the in-memory control API or a private events file.
        async def claim_events(role):
            paths = list((shared.parent / role).glob("*/**/run/status.json"))
            assert len(paths) == 1, paths
            try:
                tail = await _events(paths[0].parent, 64)
            except (OSError, ValueError) as error:
                raise RuntimeError(f"{role} claim ledger unavailable") from error
            return [row for row in tail["events"] if row.get("operation_id") in operations]

        events = await claim_events("guest")
        deferred = [(row["event"], row["operation_id"]) for row in events if row["event"].endswith("_deferred")]
        if interrupt:
            assert race["completed"] == operations[::-1], race
            assert race["deferred"] == race["refused"] == race["recovered"] == operations[1], race
            assert deferred == [("native_world_pickup_projection_deferred", operations[1])], events
        else:
            assert not deferred, events
        applied = [row for row in events if row["event"] == "native_pickup_inventory_applied"]
        assert [row["operation_id"] for row in applied] == operations, applied
        settled = [row for row in await claim_events("host")
                   if row["event"] == "native_resident_inventory_drop_claimed"]
        assert [(row["operation_id"], row["drop_id"]) for row in settled] == [
            (op, claim["drop_id"]) for op, claim in zip(operations, claims)], settled
        expected = [initial + 18, max(stacks, 1)]
        for _ in range(12):
            await asyncio.sleep(.25)
            after = await reserves()
            if after == [[*expected, *before[0][2:4], 0], [*expected, *expected, 0]]:
                break
        else:
            raise AssertionError(f"Ammo counts or actors did not converge {before} -> {after}")
        proof["ammo_handoff"] = dict(before=before, dropped=dropped, after=after,
                                     settled=settled, presented=race["started"], applied=applied)

    def check_player_hit(before, after):
        enabled = proof["friendly_fire"]
        assert before[0].split("|")[-1] == str(int(enabled)), before
        for i, role in enumerate(both):
            hp, result = float(before[i].split("|")[1]), float(after[i].split("|")[1])
            if role == "host" and enabled:
                assert result < hp, (before, after)
            else:
                assert result >= hp, f"{role} took unexpected damage: {before} -> {after}"

    async def melee(target):
        await command(target + "-approach")
        await asyncio.sleep(1)
        before = await command(target + "-read")
        assert "absent" not in before, before
        if target == "glass":
            assert before[0].split("|")[:5] == before[1].split("|")[:5], before
        # Do not spend a swing against the cupboard. Only try another
        # position when the trace was blocked and the bottle is untouched.
        for attempt in range(4 if target == "glass" else 1):
            await command(target + "-aim", ("guest",))
            if target == "glass":
                # Keep looking at the bottle as the first-person camera
                # settles, including the delay until the animation notify.
                for _ in range(4):
                    await command("glass-aim", ("guest",))
            else:
                await asyncio.sleep(.3)
            value, = await command(target + "-swing", ("guest",))
            if value == "swing":
                break
            if target != "glass" or not value.startswith("blocked|") or attempt == 3:
                raise AssertionError(f"No clear melee contact with {target}: {value}")
            proof.setdefault("glass_blockers", []).append(value)
            assert await command("glass-read") == before, "Bottle changed before the attack"
            await command("glass-approach")
            await asyncio.sleep(.85)
        if target == "player":
            await asyncio.sleep(2)
            after = await command("player-read")
            check_player_hit(before, after)
            assert before[1] == after[1], "guest state changed during melee"
            return
        # Leave the acid on first contact. Require both games to remove
        # the bottle and check the guest's applied relay after teardown.
        for _ in range(6):
            if await command("glass-aim", ("guest",)) == ["absent"]:
                break
        clear = False
        for _ in range(12):
            await asyncio.sleep(.18)
            after = await command("glass-read")
            if "absent" in after and not clear:
                await command("approach")
                clear = True
            if after == ["absent", "absent"]:
                proof["glass_destroyed"] = True
                return
        raise AssertionError(f"Bottle after guest swing: {after}")

    async def latch():
        await command("approach")
        await asyncio.sleep(1.5)
        await read("read", ["1", "0"])
        await command("unlock", ("guest",))
        if proof.get("device_pass"):
            # Press Open as soon as the guest sees the latch change. Waiting
            # for the host first would hide a rollback on the next snapshot.
            for _ in range(20):
                await asyncio.sleep(.1)
                guest, = await command("read", ("guest",))
                if guest.split("|")[1:3] == ["0", "0"]:
                    break
            else:
                raise AssertionError("Guest latch never released")
        else:
            await asyncio.sleep(4.5)
            await read("read", ["0", "0"])
        await command("open", ("guest",))
        await asyncio.sleep(4.5)
        await read("read", ["0", "1"])
        await command("close", ("guest",))
        await asyncio.sleep(4.5)
        await read("read", ["0", "0"])
        if proof.get("device_pass"):
            await command("lock", ("guest",))
            await asyncio.sleep(2.5)
            await read("read", ["1", "0"])

    async def television():
        await command("tv-approach")
        await asyncio.sleep(1.5)
        await read("tv-read", ["0"])
        await command("tv-on", ("guest",))
        await asyncio.sleep(4.5)
        state = await read("tv-read", ["1"])
        assert state[2] not in ("", "?"), "No shared TV channel"
        await command("tv-off", ("guest",))
        await asyncio.sleep(4.5)
        await read("tv-read", ["0"])

    async def break_television():
        await command("tv-approach")
        await asyncio.sleep(1.3)
        actor, *_ = await read("tv-read", ["0"])
        await command("tv-on", ("guest",))

        async def settled(broken):
            for _ in range(14):
                await asyncio.sleep(.35)
                values = await command("tv-playback")
                if tv_playback_matches(values, actor, broken=broken):
                    return values
            raise AssertionError(f"TV did not settle with broken={broken}: {values}")

        proof["tv_playing"] = await settled(False)
        await read("tv-read", ["1"])
        await asyncio.sleep(1.2)
        await command("tv-shot-approach")
        await asyncio.sleep(.8)
        shot, = await command("tv-input", ("guest",))
        label, sequence, loaded, remaining, births = shot.split("|")
        assert label == "input" and int(loaded) == int(remaining) + 1 and births == "1", shot
        proof["tv_shot"] = dict(actor=actor, sequence=int(sequence))
        proof["tv_broken"] = await settled(True)
        await asyncio.sleep(2.5)
        # A second sample catches the media repair loop reopening the clip.
        after = proof["tv_recheck"] = await command("tv-playback")
        assert tv_playback_matches(after, actor, broken=True), after

    async def music_box():
        await command("music-approach")
        await asyncio.sleep(1)
        baseline = await command("music-read")
        assert baseline[0] == baseline[1] and baseline[0].endswith("|0"), baseline
        for desired in ("1", "0"):
            await command("music-toggle", ("host",))
            for _ in range(10):
                await asyncio.sleep(.35)
                pair = await command("music-read")
                if pair[0] == pair[1] and pair[0].endswith("|" + desired):
                    break
            else:
                raise AssertionError(f"expected music box {desired}, observed {pair}")

    async def population():
        # Defer spawning missing targets until both players can approach.
        # The ambient population can otherwise kill them during the door test.
        await command("populate", ("host",))
        await asyncio.sleep(1)
        await command("scan")

    async def hostility():
        initial, = await command("npc-read", ("host",))
        prefix = OBSERVATORY + ".Observitory_P:PersistentLevel." if proof.get("map") == OBSERVATORY else "npc:"
        assert initial.startswith(prefix) and len(initial.split("|")) == 11, initial
        key = initial.split("|")[6]
        assert len(key) == 32, initial
        await command("npc-approach", ("host",))
        for _ in range(10):
            await asyncio.sleep(.4)
            status, = await command("npc-bind-" + key, ("guest",))
            if status.startswith(prefix):
                break
        before = await command("npc-read")
        assert all(row.startswith(initial.split("|")[0] + "|") for row in before), before
        assert all(row.split("|")[6] == key and row.split("|")[9] == "-1" for row in before), before
        await command("npc-hit", ("host",))
        for _ in range(7):
            await asyncio.sleep(.5)
            after = await command("npc-read")
            if all(row.startswith(prefix) and row.split("|")[9] == before[0].split("|")[10] for row in after):
                break
        assert float(after[0].split("|")[1]) < float(before[0].split("|")[1]), after
        host, guest = (row.split("|") for row in after)
        assert host[10] != "-1" and host[9] == guest[9] == host[10], after
        assert abs(float(host[1]) - float(guest[1])) < 1., after
        for _ in range(8):
            threat = await command("npc-threat")
            if threat[0].endswith("|1") and all(row.startswith("1|") for row in threat):
                break
            await asyncio.sleep(.25)
        else:
            raise AssertionError(f"host target list or party hostility disagrees {threat}")

    async def combat(target):
        if target == "boar":
            initial, = await command("boar-read", ("host",))
            assert initial.startswith("npc:"), initial
            number = initial.split("|")[6]
            assert len(number) == 32, initial
            worker = "|NPC_Survivor_Worker_C_" in initial
            proof["moving_target"] = initial.split("|")[7]
            await command("boar-approach", ("host",))
            for _ in range(10):
                await asyncio.sleep(.4)
                status, = await command("boar-bind-" + number, ("guest",))
                if status.startswith("npc:"):
                    break
        before = await command(target + "-read")
        if "absent" in before:
            raise AssertionError(f"missing target {before}")
        if not before[0].split("|")[0] or before[0].split("|")[0] != before[1].split("|")[0]:
            raise AssertionError(f"target mismatch {before}")
        if target == "boar":
            assert all(row.split("|")[2] == "1" and row.split("|")[6] == number for row in before), before
        if target == "jammer":
            assert all(row.split("|")[3:5] == ["0", "1"] for row in before), before
            assert before[0].split("|")[5] == before[1].split("|")[5], before
        if target != "boar":
            await command(target + "-approach")
        # The first ranged action follows an equipment change. Let the stock
        # draw finish before asking the guest for a new input.
        if target == "jammer" or not worker:
            await asyncio.sleep(2.6 if target == "jammer" else 1.1)
        def finished(row):
            if target == "boar":
                return (row != "absent" and row.split("|")[0] == before[0].split("|")[0]
                        and row.split("|")[2] == "0")
            return row == "absent" or row.split("|")[3:5] == ["1", "0"]

        for _ in range(12 if target == "boar" else 2):
            for attempt in range(8):
                try:
                    value, = await command(target + "-input", ("guest",))
                    break
                except RuntimeError as exc:
                    if attempt == 7 or not str(exc).endswith("native_resident_shot_fixture_input_busy"):
                        raise
                    if target == "jammer":
                        await command("jammer-approach")
                    await asyncio.sleep(.45)
            label, _, loaded, remaining, births = value.split("|")
            assert label == "input" and int(loaded) == int(remaining) + 1 and int(births) == 1, value
            await asyncio.sleep(.85)
            after = await command(target + "-read")
            if target == "boar":
                for _ in range(4):
                    if any(map(finished, after)):
                        break
                    assert all(row.startswith("npc:") and row.split("|")[6] == number for row in after), after
                    hp = [float(row.split("|")[1]) for row in after]
                    if abs(hp[0] - hp[1]) < 1.:
                        break
                    await asyncio.sleep(.3)
                    after = await command("boar-read")
                if not any(map(finished, after)):
                    assert all(row.startswith("npc:") and row.split("|")[6] == number for row in after), after
                    hp = [float(row.split("|")[1]) for row in after]
                    assert abs(hp[0] - hp[1]) < 1., f"live health diverged {after}"
                    proof.setdefault("boar_health", []).append(hp)
            if any(map(finished, after)):
                await asyncio.sleep(2)
                final = await command(target + "-read")
                assert all(map(finished, final)), f"diverged {final}"
                return
        raise AssertionError(f"target remains {after}")

    async def ranged_friendly_fire():
        await command("player-ranged-approach")
        await asyncio.sleep(2.6)
        before = await command("player-read")
        shot, = await command("player-input", ("guest",))
        label, _, loaded, remaining, births = shot.split("|")
        assert label == "input" and int(loaded) == int(remaining) + 1 and int(births) == 1, shot
        await asyncio.sleep(2)
        after = await command("player-read")
        check_player_hit(before, after)

    async def wipe():
        # A hostile squad can have already downed both players.
        if await command("wipe-read") != ["open", "open"]:
            assert await command("wipe-down", ("host",)) == ["down"]
        for _ in range(24):
            await asyncio.sleep(.5)
            screens = await command("wipe-read")
            if screens == ["open", "open"]:
                break
        assert screens == ["open", "open"], steps[-1]
        order = both[::-1] if proof["guest_first"] else both
        selections = proof["kept_counts"] = {}
        for role in order:
            sent, = await command("wipe-submit", (role,))
            assert sent.startswith("sent-") and int(sent[5:]) > 0, steps[-1]
            selections[role] = int(sent[5:])
            if role == order[0]:
                expected = ["confirmed" if seat == role else "open" for seat in both]
                for _ in range(12):
                    await asyncio.sleep(.25)
                    if await command("wipe-read") == expected:
                        break
                else:
                    raise AssertionError(steps[-1])
        settled = None
        for _ in range(48):
            await asyncio.sleep(.75)
            await command("wipe-status")
            h, g = (steps[-1]["replies"][role] for role in both)
            if (not h["progress"] and not h["wipe"] and not g["notice"] and not g["wipe"]
                    and h["area"] and h["area"] == g["area"]
                    and (h["state"], g["state"]) == ("hosting", "connected")):
                # The game's loading overlay can still cover the guest at the first
                # connected frame. Capture both actual views after the fade too.
                if settled != h["area"]:
                    settled = h["area"]
                    review.mark("Both reconnected / check return to play")
                    await asyncio.sleep(4)
                    continue
                proof["recovered_map"] = h["area"]
                if h["area"] == proof["map"]:
                    assert await command("wipe-read") == ["absent", "absent"], steps[-1]
                return
            settled = None
        raise AssertionError(steps[-1])

    if proof["map"] == SCAV_BAR:
        await check_merchant_pair(command, proof, review)
        return

    if proof.get("animation_pass"):
        # These are controlled samples on the real observer rigs. The normal
        # route checks live player inputs, damage and recovery separately.
        clips = proof["observer_clips"] = {}
        await command("player-ranged-approach")
        for step, expected in (
                ("binoc", "Rifle_Lowered_BlendSpace"), ("binoc-aim", "Rifle_Aiming_Idle"),
                ("binoc-reverse-aim", "Rifle_Aiming_Idle"),
                ("binoc-up-aim", "Rifle_Aiming_Idle"), ("binoc-scan-aim", "Rifle_Aiming_Idle"),
                ("binoc-down-aim", "Rifle_Aiming_Idle"), ("binoc-walk-aim", "RifleWalk_BlendSpace"),
                ("binoc-low-aim", "RifleCrouch_BlendSpace"), ("binoc-lower", "Rifle_Lowered_BlendSpace"),
                ("pistol", "HandGun_Lowered_BlendSpace"), ("offhand", "HandGun_Lowered_OneHand_BlendSpace"),
                ("unarmed", "Unarmed_Walk_Blendspace"), ("idle", "Rifle_Lowered_BlendSpace"),
                ("walk", "Rifle_Lowered_BlendSpace"), ("run", "Rifle_Lowered_BlendSpace"),
                ("pace", "Rifle_Lowered_BlendSpace"), ("stride-aim", "RifleWalk_BlendSpace"),
                ("pulse", "Rifle_Lowered_BlendSpace"), ("pan", "Rifle_Lowered_BlendSpace"),
                ("stow-aim", "Rifle_Aiming_Idle"), ("stow", "Rifle_Lowered_BlendSpace"),
                ("aim", "Rifle_Aiming_Idle"), ("profile-aim", "Rifle_Aiming_Idle"),
                ("lean-aim", "Rifle_Aiming_Idle"), ("lean-down-aim", "Rifle_Aiming_Idle"),
                ("walk-aim", "RifleWalk_BlendSpace"),
                ("crouch", "RifleCrouch_BlendSpace"), ("crouch-walk", "RifleCrouch_BlendSpace"),
                ("crouch-aim", "RifleCrouch_BlendSpace"),
                ("crouch-empty", "Crouching_Idle"), ("crouch-empty-walk", "Crouched_Walking"),
                ("rise-empty", "Unarmed_Walk_Blendspace"), ("air", "Rifle_Falling"),
                ("land", "Falling_To_Landing_Subtle"), ("air-run", "Rifle_Falling"),
                ("land-run", "Rifle_Lowered_BlendSpace"), ("ladder", "Climbing_A_Rope"),
                ("climb", "Climbing_A_Rope"), ("stop-climb", "Climbing_A_Rope"),
                ("resume-climb", "Climbing_A_Rope"), ("float", "Treading_Water"), ("swim", "Swimming"),
                ("sprint-swim", "SwimmingFast"), ("reload", "Reloading"), ("throw", "Toss_Grenade"),
                ("interact", "Picking_Up_Fast"), ("hold", "Rifle_Lowered_BlendSpace"),
                ("melee-slash", "Standing_Melee_Attack_Horizontal"),
                ("melee-back", "Standing_Melee_Attack_Backhand"),
                ("melee-down", "Standing_Melee_Attack_Downward"),
                ("bite", "Unarmed_Walk_Blendspace"), ("use", "Reloading"), ("hit", "Light_Hit_Reaction01"),
                ("down", "Prone"), ("crawl", "Low_Crawl"), ("rise", "Stand_Up"),
                ("restored", "Rifle_Lowered_BlendSpace")):
            if step == "idle":
                await command("prepare")
                await asyncio.sleep(.8)
            review.mark("Animation / " + step)
            assert await command("anim-" + step) == ["queued", "queued"]
            await asyncio.sleep({"reload": 1.5, "rise": 1., "throw": .9, "pace": 2., "binoc": 1.3, "binoc-aim": 1.2, "binoc-lower": 1.,
                                 "binoc-reverse-aim": 1., "bite": 3., "profile-aim": 1.6}.get(step, .64))
            values = clips[step] = await command("anim-read")
            for role, value in zip(both, values):
                fields = value.split(",")
                stats = {k: int(v) for k, sep, v in (field.rpartition("-") for field in fields) if sep and v.isdecimal()}
                if "stride-reset" in fields or expected not in fields or (step in ("hold", "pulse", "land-run") and any(
                        field != expected and "-" not in field for field in fields)):
                    issues.append(f"{role} {step} expected {expected}, got {value}")
                if step in ("walk", "run", "crouch", "rise-empty", "binoc-aim", "binoc-scan-aim", "land-run", "pan", "bite") and stats.get("mid", 0) < 2:
                    issues.append(f"{role} {step} missing intermediate poses {value}")
                if step.endswith("aim") and not step.startswith("binoc") and stats.get("centidegrees", 999) > 25:
                    issues.append(f"{role} {step} rifle axis differs from sight line {value}")
                if step in ("pulse", "crouch") and (stats.get("riflechecks", 0) < 2 or stats.get("riflemissing") != 0):
                    issues.append(f"{role} {step} missing rifle on aim release {value}")
                if step in ("binoc-aim", "binoc-reverse-aim", "binoc-lower"):
                    # The old percentile hid a single detached frame as
                    # the observer switched from crouching to standing.
                    if ((step != "binoc-lower" and stats.get("lifts", 0) < 2) or
                            (step != "binoc-aim" and stats.get("lowers", 0) < 2) or stats.get("unreadable") != 0):
                        issues.append(f"{role} {step} missing binocular wrist samples {value}")
                    if stats.get("wrist90mm", 999) > 80 or stats.get("wristmaxmm", 999) > 80:
                        issues.append(f"{role} {step} hand separated from binoculars {value}")
                if step in ("rise-empty", "crouch") and stats.get("changes", 0) > 1:
                    issues.append(f"{role} extra stance change {step} {value}")
                if step in ("ladder", "stop-climb") and stats.get("cursor", 999) > 3:
                    issues.append(f"{role} ladder pause drift {value}")
                if step == "pace" and (stats.get("updates", 0) < 30 or stats.get("p95ms", 999) > 40 or
                                       stats.get("cursor", 0) < stats.get("updates", 0) * .90):
                    issues.append(f"{role} observer cadence {value}")
                if step in ("walk", "run", "climb", "resume-climb", "pace", "hold") and stats.get("changes") != 0:
                    issues.append(f"{role} unexpected clip restart {step} {value}")
        await command("anim-end")
        await command("player-approach")
        await asyncio.sleep(.7)
        for rescuer, casualty in (("guest", "host"), ("host", "guest")):
            await command("assist-down-" + casualty, ("host",))
            await asyncio.sleep(1.)
            for cancel in (True, False):
                for _ in range(6):
                    focus, = await command("assist-face", (rescuer,))
                    if focus == "matched":
                        break
                    await asyncio.sleep(.25)
                assert focus == "matched", (rescuer, focus)
                review.mark(f"Revive / {rescuer} " + ("cancel" if cancel else "complete"))
                await command("assist-press", (rescuer,))
                try:
                    await asyncio.sleep(1.25)
                    status, = await command("assist-status", (rescuer,))
                    assert status == "holding", (rescuer, status)
                    if not cancel:
                        await asyncio.sleep(4.)
                        status, = await command("assist-status", (rescuer,))
                        assert status == "completed", (rescuer, status)
                finally:
                    await command("assist-release", (rescuer,))
                await asyncio.sleep(.6)
                expected = ["down" if role == casualty and cancel else "up" for role in both]
                observed = await command("assist-state")
                assert observed == expected, (rescuer, observed, expected)
        return

    # Finish drawing the rifle during squad setup. Fight the full worker
    # squad last so an early wipe cannot block unrelated input checks.
    recovery_steps = {"equip melee", "friendly fire", "loadout", "ranged friendly fire", "wipe"}
    if proof.get("combat_recovery"):
        recovery_steps.update({"ammo handoff", "population", "moving NPC"})
    for name, scenario in (("jump", jump), ("actors", scan), ("ammo handoff", ammo_handoff),
                           ("equip melee", lambda: command("pipe")),
                           ("friendly fire", lambda: melee("player")),
                           ("loadout", lambda: command("prepare")),
                           ("ranged friendly fire", ranged_friendly_fire),
                           ("jammer", lambda: combat("jammer")),
                           ("office", latch), ("TV", television), ("TV break", break_television),
                           ("music box", music_box),
                           ("container observers", lambda: command("cabinet-observer")),
                           ("reequip melee", lambda: command("pipe")),
                           ("prop impact", lambda: melee("glass")),
                           ("reequip rifle", lambda: command("prepare")),
                           ("population", population), ("hostility", hostility),
                           ("moving NPC", lambda: combat("boar")), ("wipe", wipe)):
        if proof.get("glass_pass") and name not in {"equip melee", "prop impact"}:
            continue
        if proof.get("device_pass"):
            if name not in {"ammo handoff", "loadout", "ranged friendly fire", "office", "TV", "TV break"}:
                continue
        elif name == "TV break":
            continue
        if proof.get("recovery_pair") and name not in recovery_steps:
            continue
        if name == "wipe" and not proof.get("wipe_check"):
            continue
        observatory = proof.get("map") == OBSERVATORY
        if observatory and name not in ("jump", "actors", "equip melee", "friendly fire", "hostility", "wipe"):
            continue
        review.mark(("Observatory / " if observatory else "Crossroads / ") + name)
        started = monotonic()
        try:
            await scenario()
        except (AssertionError, RuntimeError) as exc:
            if name == "wipe":
                for role in both:
                    files = list((shared.parent / role).glob("*/**/run/status.json"))
                    if len(files) != 1:
                        continue
                    try:
                        frame = await current_status(files[0].parent)
                        proof[role + "_wipe_faults"] = frame.get("recent_faults", [])
                        proof[role + "_wipe_party"] = {key: value for key, value in frame.get("gameplay", {}).items()
                                                      if "party" in key or "wipe" in key}
                        tail = await _events(files[0].parent, 64)
                        proof[role + "_events"] = [(row.get("event"), row.get("reason"))
                                                   for row in tail.get("events", [])]
                    except (OSError, RuntimeError, ValueError) as error:
                        proof[role + "_status_error"] = str(error)
            issues.append(f"{name}: {exc}")
            print(issues[-1], flush=True)
        finally:
            proof.setdefault("crossroads_seconds", {})[name] = round(monotonic() - started, 3)


async def check_merchant_pair(command, proof, review):
    """Buy two rounds through the stock split popup, then verify a fresh listing."""
    async def one(action, role="guest"):
        message, = await command("shop-" + action, (role,))
        assert not message.startswith("error|"), message
        return message.split("|")

    async def settled(expected, timeout=9):
        end = monotonic() + timeout
        while True:
            data = []
            for value in await command("shop-read"):
                state, *counts = value.split("|")
                assert len(counts) == 6, value
                data.append(dict(zip(("wallet", "ammo", "limited", "screen", "paint", "quote"), map(int, counts)),
                                 state=state))
            host, guest = data
            if host["state"] == "host" and expected(host, guest):
                return guest
            if monotonic() >= end:
                raise RuntimeError(f"Stock shop did not settle: {data}")
            await asyncio.sleep(.35)

    def ready(host, guest):
        return (guest["state"] == "ready" and guest["quote"] == guest["wallet"] == host["wallet"]
                and guest["ammo"] == host["ammo"] and guest["paint"] > 0)

    review.mark("Scav Bar / approach counter and open stock shop")
    stage, balance = await one("approach", "host")
    assert stage == "approach" and int(balance) >= 5000
    await asyncio.sleep(1.2)
    assert await one("open") == ["open"]
    before = await settled(lambda h, g: ready(h, g) and g["wallet"] == int(balance))
    review.mark("Guest / direct split on merchant ammunition")
    verb, item, guid, source, count, wallet = await one("select")
    assert verb == "select" and int(wallet) == before["wallet"] and int(count) > 2 and source == "limited"
    await asyncio.sleep(1.5)
    review.mark("Guest / confirm two rounds")
    verb, bought, selected, amount, cost, wallet = await one("buy")
    assert (verb, bought, selected, int(amount), int(wallet)) == ("buy", item, guid, 2, before["wallet"])
    assert 0 < int(cost) <= int(wallet)

    def paid(host, guest):
        return (ready(host, guest) and guest["wallet"] == before["wallet"] - int(cost)
                and guest["ammo"] == before["ammo"] + 2 and guest["limited"] == before["limited"] - 2)

    after = await settled(paid)
    assert after["screen"] == before["screen"] and after["paint"] > before["paint"]
    await asyncio.sleep(1)
    assert await one("close") == ["close"]
    await asyncio.sleep(.8)
    review.mark("Guest / close and reopen, check stock and wallet")
    assert await one("open") == ["open"]
    reopened = await settled(paid)
    assert reopened["screen"] > after["screen"]
    await asyncio.sleep(1)
    assert await one("close") == ["close"]
    proof["merchant_purchase"] = dict(item=item, guid=guid, quantity=2, cost=int(cost),
                                      before=before, after=after, reopened=reopened)

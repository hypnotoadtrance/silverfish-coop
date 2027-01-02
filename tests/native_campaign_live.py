"""One disposable campaign across normal map overlaps. Never force a destination."""
import asyncio
from time import monotonic
import re
import shutil
from uuid import UUID

from live_native_title_pair import STATUS_FILE, TUTORIAL, read_until, runtime
from tools.silverfish import native_host_save
from tools.silverfish.travel import CROSSROADS, OBSERVATORY

AREAS = {"dock": TUTORIAL, "hub": OBSERVATORY, "roads": CROSSROADS}
BOTH = ("host", "guest")


def copy_checkpoint(root, token, case, name):
    """Only copy a previous private pair, never a live player profile or run folder."""
    if not re.fullmatch("[a-f0-9]{8}", token):
        raise ValueError("Use the eight hex digits from a prior isolated pair")
    prior = root / ("native-title-live-pair-" + token)
    if prior.resolve(strict=True) != prior or prior == case:
        raise ValueError("Invalid prior pair")
    proof = runtime.read_json(prior / "native-fresh-host-result.json")
    if not proof.get("processes_stopped") or not proof["core_pair_verified"]:
        raise ValueError("Use a stopped pair with an enrolled guest")
    saved = prior / "host/campaigns" / ("native-title-pair-" + token) / "save/campaign.json"
    checkpoint = runtime.read_json(saved, limit=67108864)
    world = checkpoint["world"]
    character, = checkpoint["characters"]
    scope = UUID(checkpoint["campaign_id"]).hex
    if (world["native_save_scope"] != scope or character != proof["guest_title"]["character_id"]
            or world["map"] not in AREAS.values()):
        raise ValueError("Checkpoint does not match the prior pair")
    paid = world["party"].get("native_quests", {}).get("Jmr_CrossRoads", {}).get("step") == -10
    slots = {frame["slot"] for frame in native_host_save.references(checkpoint)}
    if not slots or not all(re.fullmatch("SFCoop_[a-f0-9]{32}", slot) for slot in slots):
        raise ValueError("Not a private scoped save")
    stock = "host/titles/local/game-user/Saved/SaveGames/SilverfishCoop/" + scope + "/"
    copies = [(prior / stock / (slot + ".sav"), case / stock / (slot + ".sav")) for slot in slots]
    cookie, = (prior / "guest/clients/local/direct-ip").glob("guest-*-" + scope + ".json")
    identity = "host/direct-ip-host-identity.json"
    for origin, target in ((saved, case / "host/campaigns" / name / "save/campaign.json"),
                           *copies, (prior / identity, case / identity),
                           (cookie, case / cookie.relative_to(prior))):
        runtime._ordinary_private_path(origin)
        if origin.resolve(strict=True) != origin or target.exists():
            raise ValueError("Only fresh, isolated checkpoint copies are supported")
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(origin, target)
    runtime.write_json(case / "pair/resume.json", dict(area=world["map"], character=character, scope=scope,
                                                      revision=checkpoint["revision"], source=token,
                                                      wallet=world["party"]["economy"]["wallet"], paid=paid))


async def rejoin(seats, shared, proof, review):
    old = runtime.read_json(shared / "resume.json")
    proof.update(step="resume_host", map=old["area"], resume=old)
    review.mark("Load saved campaign")
    host, guest = (seats[key] for key in BOTH)
    host_input = await read_until(shared / "host-title-input.json", host, lambda r: r["verified"])
    hosted = await read_until(host.campaign / "run/status.json", host, lambda r: r.get("state") == "hosting"
                              and r["game"]["map"] == old["area"])
    assert hosted["pid"] == host_input["pid"] == proof["pids"]["host"]
    assert hosted["game"]["save_scope"] == old["scope"]
    runtime.write_json(shared / "host-ready.json", dict(campaign=host.campaign.name, port=host.port,
                                                       pid=hosted["pid"], map=old["area"]))
    proof["step"] = "resume_guest"
    review.mark("Rejoin existing character")
    info = proof["guest_title"] = await read_until(shared / "guest-title-input.json", guest, lambda r: r["verified"])
    assert info["resumed"] and info["character_id"] == old["character"] and info["pid"] == proof["pids"]["guest"]
    peer = await read_until(shared / "host-peer.json", host, lambda r: r["verified"])
    assert peer["character_id"] == old["character"] and peer["pid"] == hosted["pid"]
    for role in BOTH:
        data = await read_until(shared / (role + "-avatar.json"), seats[role], lambda r: r["verified"])
        assert data["resumed"] and data["scope"] == (old["scope"] if role == "host" else UUID(old["character"]).hex)
        proof[role + "_avatar"] = data
    proof["core_pair_verified"] = True
    print("Cold restart: both players resumed the same campaign and character", flush=True)


async def run_campaign(seats, shared, proof, review, *, ending_only=False, rejoin_only=False, dialogue_reconnect=None):
    pids = proof["pids"]
    steps = proof["campaign_steps"] = []
    visits = proof["visits"] = []

    async def ask(action, roles=BOTH):
        index = len(steps)
        if index >= 160:
            raise RuntimeError("Campaign driver exhausted its command budget")
        start = monotonic()
        step = {"action": action, "replies": {}}
        steps.append(step)
        runtime.write_json(shared / f"cr-{index}.json", dict(pids, action=action, roles=roles))
        for role in roles:
            row = await read_until(shared / f"cr-{index}-{role}.json", seats[role],
                                   lambda data: "verified" in data, timeout=15)
            if (row["pid"], row["scope"], row["role"], row["action"]) != (
                    pids[role], proof[role + "_avatar"]["scope"], role, action):
                raise RuntimeError("Stale campaign response")
            step["replies"][role] = row
        step["seconds"] = round(monotonic() - start, 3)
        return step["replies"]

    async def command(action, roles=BOTH, expect=None):
        replies = await ask(action, roles)
        values = [r.get("message", r.get("error")) for r in replies.values()]
        if any(not r.get("verified") for r in replies.values()) or (expect and any(v != expect for v in values)):
            raise RuntimeError(f"{action}: {values}")
        return values

    async def journal(phase, wanted):
        for _ in range(10):
            rows = await command("journal")
            if rows[0] == rows[1] and rows[0].split("/")[0] in wanted:
                proof["bounty"][phase] = rows
                print("Jammer", phase, rows, flush=True)
                return
            await asyncio.sleep(.8)
        raise RuntimeError(f"Jammer journal {phase}: {rows}")

    async def board(redeem=False):
        proof["step"] = "redeem" if redeem else "accept"
        review.mark("Guest at bounty board / " + proof["step"])
        await command("board-approach", ("host",), "positioned")
        await asyncio.sleep(1.5)
        await command("board-open", ("guest",), "requested")
        await asyncio.sleep(2)
        for _ in range(7):
            result, = await command("board-redeem" if redeem else "board-accept", ("guest",))
            if result != "board_fixture_stock_menu_not_visible":
                break
            await asyncio.sleep(.7)
        expected = "stock-board-turnin-pressed" if redeem else "stock-board-accept-pressed"
        if result != expected:
            raise RuntimeError(f"Bounty board: {result}")
        await journal(proof["step"], {"-10"} if redeem else {"1"})
        await asyncio.sleep(1)
        await command("board-close", ("guest",), "closed")
        if redeem:
            for _ in range(10):
                balance = await command("status")
                if balance[0] == balance[1] and int(balance[0].split("|")[1]) == visits[0]["cash"] + 200:
                    proof["bounty"]["reward"] = 200
                    return
                await asyncio.sleep(.7)
            raise RuntimeError(f"Expected one shared bounty payment: {balance}")

    async def objective():
        proof["step"] = "objective"
        review.mark("Guest at Crossroads jammer")
        await journal("travel", {"1"})
        await command("objective-approach", ("host",), "positioned")
        await asyncio.sleep(1)
        initial = await command("objective-read")
        if initial[0] != initial[1] or not initial[0].startswith("0|1|"):
            raise RuntimeError(f"Jammer position: {initial}")
        proof["bounty"]["initial"] = initial
        for role in BOTH:
            await command("objective-prepare", (role,), "encounter-prepared")
        await asyncio.sleep(3)
        for _ in range(6):
            shot, = await command("objective-input", ("guest",))
            kind, before, after, births = shot.split("|")
            if kind != "input" or int(before) != int(after) + 1 or births != "1":
                raise RuntimeError(f"Guest input: {shot}")
            await asyncio.sleep(1)
            visible = await command("objective-read")
            if any(v == "absent" or v.startswith("1|0|") for v in visible):
                break
        for _ in range(6):
            visible = await command("objective-read")
            if all(v == "absent" or v.startswith("1|0|") for v in visible):
                break
            await asyncio.sleep(1)
        else:
            raise RuntimeError(f"Jammer still active: {visible}")
        proof["bounty"]["destroyed"] = visible
        await journal("objective", {"2", "-7"})

    async def arrival(destination):
        proof["step"] = "verify_" + destination
        end = monotonic() + 75
        while True:
            replies = await ask("status")
            values = [row.get("message", "").split("|") for row in replies.values()]
            if (all(row["verified"] for row in replies.values()) and len(values[0]) == 3
                    and values[0] == values[1] and values[0][0] == AREAS[destination]):
                _, cash, debt = values[0]
                checkpoint = runtime.read_json(seats["host"].campaign / "save/campaign.json", limit=67108864)
                if checkpoint["world"]["map"] != AREAS[destination]:
                    raise RuntimeError("Travel did not commit the expected destination")
                visits.append(dict(area=destination, cash=int(cash), debt=int(debt), revision=checkpoint["revision"]))
                proof["recovered_map"] = AREAS[destination]
                review.mark("Both bound / " + destination)
                print("Arrived", visits[-1], flush=True)
                return
            if monotonic() > end:
                raise RuntimeError(f"Pair did not settle in {destination}: {replies}")
            await asyncio.sleep(2)

    if (shared / "resume.json").is_file() and "guest_replacement" not in proof:
        await rejoin(seats, shared, proof, review)
    start = next(key for key, value in AREAS.items() if value == proof["map"])
    await arrival(start)
    if proof.get("travel_guard"):
        review.mark("Host attempts Dock exit without guest")
        host = ("host",)
        await command("stage-hub", host, "positioned")
        await asyncio.sleep(1)
        distance = int((await command("distance", host))[0])
        if distance <= 1500:
            raise RuntimeError(f"Invalid gate setup, guest only {distance} cm away")
        initial = int((await command("check-hub", host))[0])
        await command("enter-hub", host, "walking")
        await asyncio.sleep(4.5)
        final = int((await command("check-hub", host))[0])
        state = await command("status")
        if state[0] != state[1] or not state[0].startswith(TUTORIAL + "|") or final <= 0:
            raise RuntimeError(f"Unaccompanied host crossed exit: {state}, {final} cm")
        proof["guard"] = dict(separation_cm=distance, start_cm=initial, finish_cm=final)
    if rejoin_only:
        old = proof["resume"]
        if visits[0]["cash"] != old["wallet"]:
            raise RuntimeError("The shared wallet changed across restart")
        if old["paid"]:
            proof["bounty"] = {}
            await journal("resumed", {"-10"})
        review.mark("Checkpoint and guest restored")
        await asyncio.sleep(2)
        proof["step"] = "complete"
        return
    bounty = (shared / "bounty-enabled.json").exists()
    if bounty:
        proof["bounty"] = {}
    path = ("dock", "hub", "roads", "hub", "dock")
    if ending_only:
        if start != "dock":
            raise ValueError("Expected Dock checkpoint")
        path = ("dock",)
        proof["ending_only"] = True
    for destination in path[path.index(start)+1:]:
        proof["step"] = "approach_" + destination
        review.mark("Approach " + destination)
        for prefix in ("guest-", "stage-"):
            response = await ask(prefix + destination, ("host",))
            if response["host"].get("message") != "positioned":
                raise RuntimeError(response)
        await asyncio.sleep(1)
        separation = int((await ask("distance", ("host",)))["host"]["message"])
        if separation > 1500:
            raise RuntimeError(f"Party is {separation} cm apart at exit")
        proof["step"] = "enter_" + destination
        response = await ask("enter-" + destination, ("host",))
        if response["host"].get("message") != "walking":
            raise RuntimeError(response)
        await asyncio.sleep(6)
        await arrival(destination)
        if bounty and destination == "hub":
            await board("destroyed" in proof["bounty"])
        if bounty and destination == "roads":
            await objective()
    if any(b["revision"] <= a["revision"] for a, b in zip(visits, visits[1:])):
        raise RuntimeError(f"Missing travel commit: {visits}")
    async def dock(action, roles=("host",)):
        replies = await ask("dock-" + action, roles)
        values = [r.get("message", r.get("error")) for r in replies.values()]
        print(roles, action, *values, flush=True)
        return values[0] if len(values) == 1 else values

    async def talk():
        for angle in (0, 2, 4, 6, 1, 3, 5, 7):
            # Enter the Boatman's greeting volume and wait for his live dialogue.
            result = await dock("approach" + str(angle))
            if result.startswith("choices"):
                break
            if result == "near":
                await asyncio.sleep(.8)
                if (await dock("choices")).startswith("choices"):
                    break
        else:
            raise RuntimeError("Boatman out of reach")
        await asyncio.sleep(1)
        for _ in range(12):
            choices = await dock("choices")
            if "-check" in choices:
                if dialogue_reconnect:
                    proof["dialogue_before_loss"] = choices
                    await dialogue_reconnect()
                    proof["step"] = "boatman_rejoin"
                    await arrival("dock")
                    if (visits[-1]["cash"], visits[-1]["debt"]) != (visits[-2]["cash"], visits[-2]["debt"]):
                        raise RuntimeError("Guest replacement changed the party wallet or debt")
                    if proof["resume"]["paid"]:
                        proof["bounty"] = {}
                        await journal("resumed", {"-10"})
                    choices = proof["dialogue_after_rejoin"] = await dock("choices")
                    if "-check" not in choices:
                        raise RuntimeError("The Boatman lost the host's exit choice during guest replacement")
                if await dock("confirm") != "pressed-dock-confirm":
                    raise RuntimeError("No contraband option")
                return
            if choices == "choices":
                await dock("next")
            elif "BoatMna_Leave" in choices:
                await dock("leave")
            elif "BoatMan_Root" in choices:
                await dock("root")
            await asyncio.sleep(.65)
        raise RuntimeError("Could not select the Boatman exit response")

    async def discard(roles):
        review.mark("Use inventory Drop " + roles[0])
        if await dock("inventory", roles) != "inventory":
            raise RuntimeError(f"Could not open inventory on {roles[0]}")
        await asyncio.sleep(.65)
        last = None
        repeats = 0
        for _ in range(44):
            result = await dock("drop", roles)
            if result == "0":
                break
            repeats = repeats + 1 if last == result else 0
            if repeats >= 3:
                raise RuntimeError("Drop stopped making progress: " + result)
            last = result
            await asyncio.sleep(.35)
        else:
            raise RuntimeError("Too many inventory rows")
        await dock("close", roles)
        await asyncio.sleep(1)

    if proof.get("settle_debt"):
        proof["step"] = "settle_debt"
        review.mark("Prepare disposable debt-free ending")
        if visits[-1]["debt"] <= 0:
            raise RuntimeError("No outstanding debt to settle")
        await command("settle-debt", ("host",), "settled")
        await asyncio.sleep(1)
        await arrival("dock")
        if visits[-1]["debt"] or visits[-1]["cash"] != visits[-2]["cash"]:
            raise RuntimeError(f"Debt settlement did not converge: {visits[-2:]}")
    proof["step"] = "boatman_inventory"
    review.mark("Check both inventories")
    counts = proof["dock_inventory"] = await dock("count", BOTH)
    if int(counts[0]):
        await discard(("host",))
    # A guest resuming at the Dock can already be in the introductory
    # conversation. Leave their menu and gear alone for this regression.
    if not ending_only and int(counts[1]):
        await discard(("guest",))
    expected = ["0", counts[1] if ending_only else "0"]
    proof["ready_inventory"] = await dock("count", BOTH)
    if proof["ready_inventory"] != expected:
        raise RuntimeError(f"Unexpected inventory count before leaving: {proof['ready_inventory']}")
    proof["step"] = "boatman_dialogue"
    review.mark("Boatman / exit dialogue")
    await talk()
    await asyncio.sleep(6)
    for _ in range(6):
        proof["ending"] = {key: r.get("message", r.get("error")) for key, r in (await ask("ending")).items()}
        if proof["ending"] == dict.fromkeys(BOTH, "escaped"):
            break
        await asyncio.sleep(1)
    print("Stock ending screen", proof["ending"], flush=True)
    if proof["ending"] != dict.fromkeys(BOTH, "escaped"):
        raise RuntimeError(f"Expected both escape screens, got {proof['ending']}")
    proof["step"] = "ending_continue"
    review.mark("Both escape screens / Continue")
    for page in range(5):
        result = await ask("continue")
        proof["continue_count"] = page + 1
        if not all(r.get("message") == "pressed" for r in result.values()):
            raise RuntimeError(f"Ending button unavailable: {result}")
        await asyncio.sleep(3)
        if any(runtime.read_json(seats[role].bridge.directory / STATUS_FILE).get("state") != "ready"
               for role in BOTH):
            break
        if not all(row.get("message") == "escaped" for row in (await ask("ending")).values()):
            break
    proof["step"] = "back_to_title"
    for role in BOTH:
        title = await read_until(seats[role].bridge.directory / STATUS_FILE, seats[role],
                                 lambda r: r.get("state") == "offered", timeout=30)
        proof[role + "_title_restored"] = title.get("actions") == ["host", "join"]
        if not proof[role + "_title_restored"]:
            raise RuntimeError(f"{role} returned without co-op options")
    review.mark("Both returned to title")
    await asyncio.sleep(2)
    proof["step"] = "complete"

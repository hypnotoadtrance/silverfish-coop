"""Drive stock title and fresh-host creation in one isolated native Direct IP pair."""

from contextlib import ExitStack, asynccontextmanager
import asyncio
import re
import os
from unittest.mock import patch

from tools.silverfish import native_stock_switch, runtime, service
from tools.silverfish.control import status as control_status
from tools.silverfish.embedded_engine import EmbeddedEngine
from tools.silverfish.udp_ownership import owns_udp_port

from ._native_title_live_pair_actor_fixture import run_fixture


_CASE = re.compile(r"native-title-live-pair-([a-f0-9]{8})")
_EDITOR = "/Game/Classes/Maps/CharacterSelect_Map_P"
def _area(pair):
    from tools.silverfish.travel import CROSSROADS
    if (pair / "resume.json").is_file():
        return runtime.read_json(pair / "resume.json")["area"]
    flag = pair / "crossroads-enabled.json"
    return runtime.read_json(flag).get("area", CROSSROADS) if flag.is_file() else "/Game/Classes/Maps/Maps_Dungeons/Tut_Dock_P"



_ARMOR = "/Game/Classes/Armor_Items/Armor_Contractor.Armor_Contractor_C"
_HELD = "/Game/Classes/Weapons/Wep_RustyPistol.Wep_RustyPistol_C"
_SCOPE = re.compile(r"[a-f0-9]{32}")
_PLAYER = re.compile(r"(?:0|[1-9][0-9]{0,9})")
_HOST_AVATAR_RETRY = {
    "fresh_avatar_host_stock_equipment_pending",
    "fresh_avatar_host_creator_scope_unavailable",
    "fresh_avatar_host_pawn_unavailable",
}


async def _read_until(path, condition, timeout):
    async with asyncio.timeout(timeout):
        while True:
            try:
                value = runtime.read_json(path, limit=8_388_608)
            except (FileNotFoundError, PermissionError):
                pass
            else:
                if condition(value):
                    return value
            await asyncio.sleep(.1)


def _session_frame(engine):
    try:
        return control_status(engine.session_directory / "run")
    except (FileNotFoundError, PermissionError):
        return {}


async def _record_host_peer(engine, pair, host):
    path = pair / "host-peer.json"
    evidence = {key: host[key] for key in ("pid", "scope", "generation", "campaign", "port")}
    try:
        guest = await _read_until(pair / "guest-title-input.json", lambda value: "verified" in value, 125)
        character = guest.get("character_id")
        if (guest["verified"] is not True or guest.get("host_pid") != engine.pid or not character):
            raise RuntimeError("The guest did not select a character for the fresh host")
        evidence["character_id"] = character
        async with asyncio.timeout(25):
            while True:
                frame = _session_frame(engine)
                game = frame.get("game", {})
                if ((frame.get("pid"), frame.get("generation"), frame.get("state"), game.get("save_scope"),
                     game.get("map")) == (engine.pid, host["generation"], "hosting", host["scope"], _area(pair))):
                    gameplay = frame.get("gameplay", {})
                    evidence["player_count"] = len(gameplay.get("players", {}))
                    evidence["native_member_count"] = len(game.get("native_guest_save_members", {}))
                    for role, player in gameplay.get("players", {}).items():
                        if player.get("character_id") == character:
                            pawn = gameplay.get("native_pawns", {}).get(role)
                            member = game.get("native_guest_save_members", {}).get(pawn, {})
                            if member.get("state") == "bound":
                                runtime.write_json(path, dict(evidence, verified=True, pawn=pawn))
                                return
                await asyncio.sleep(.1)
    except Exception as error:
        runtime.write_json(path, dict(evidence, verified=False, error_type=type(error).__name__,
                                      error=str(error)[:1600] or "Timed out waiting for the guest's bound pawn"))


async def _check_avatar(engine, pair, role, recipe):
    target = pair / f"{role}-avatar.json"
    evidence = {"pid": engine.pid, "role": role, **recipe}
    host = role == "host"
    active = "hosting" if host else "connected"

    def ready(frame):
        game = frame.get("game", {})
        scope = game.get("save_scope")
        return (frame.get("pid") == engine.pid and frame.get("state") == active
                and game.get("map") == _area(pair) and isinstance(scope, str) and _SCOPE.fullmatch(scope)
                and scope == engine._save_scope and engine._scope_confirmed
                and engine.bridge.local_bridge is not None
                and (host or frame.get("gameplay_fresh") is True))

    try:
        evidence["step"] = "world_ready"
        async with asyncio.timeout(75):
            while True:
                frame = _session_frame(engine)
                game = frame.get("game", {})
                evidence["world_status"] = {
                    "pid": frame.get("pid"), "state": frame.get("state"), "map": game.get("map"),
                    "save_scope": game.get("save_scope"), "engine_scope": engine._save_scope,
                    "scope_confirmed": engine._scope_confirmed, "local_bridge": engine.bridge.local_bridge is not None,
                    "gameplay_fresh": frame.get("gameplay_fresh"), "source": frame.get("status_source", "disk"),
                }
                if ready(frame):
                    break
                await asyncio.sleep(.1)
        scope = frame["game"]["save_scope"]
        evidence.update(scope=scope, map=_area(pair), generation=frame["generation"])
        if (pair / "resume.json").is_file():
            runtime.write_json(target, dict(evidence, verified=True, resumed=True))
            if host:
                await _record_host_peer(engine, pair, evidence)
            await _crossroads(engine, pair, role, scope)
            return
        if host:
            action, expected, host_avatar = "fresh-avatar-prepare", "fresh-avatar-prepared", None
        else:
            evidence["step"] = "host_prepared"
            host_avatar = await _read_until(pair / "host-avatar.json", lambda value: "verified" in value, 25)
            if (host_avatar["verified"] is not True or host_avatar["pid"] == engine.pid
                    or (host_avatar["campaign"], host_avatar["port"]) != (recipe["campaign"], recipe["port"])):
                raise RuntimeError("The host did not prepare the expected avatar in this pair")
            action, expected = f"fresh-avatar-view@{host_avatar['player_id']}", "fresh-avatar-rendered"

        evidence["step"] = "native_avatar"
        async with asyncio.timeout(28):
            while True:
                try:
                    reply = await engine.bridge.command("native-resident-host-creator-fixture", scope, action, timeout=7)
                except RuntimeError as error:
                    reject = str(error)
                    evidence["last_native_result"] = reject
                    if not (reject in _HOST_AVATAR_RETRY if host else
                            re.fullmatch(r"fresh_avatar_guest_[a-z_]+_pending|fresh_avatar_guest_visit_unavailable", reject)):
                        raise
                    await asyncio.sleep(.2)
                else:
                    break

        receipt = reply["ack"]["message"]
        evidence["last_native_result"] = receipt
        result = receipt.split("|")
        if (reply["save_scope"] != scope or reply["ack"]["result"] != "accepted"
                or len(result) != 6 or result[0] != expected or not _PLAYER.fullmatch(result[1])
                or not 0 <= int(result[1]) <= 2147483647 or not result[2].startswith("/Game/")
                or (result[3] != "-" and not result[3].startswith("/Game/"))
                or not all(asset.startswith("/Game/") for asset in result[4:])):
            raise RuntimeError("The native avatar receipt did not establish identity, armor, and held equipment")
        if host_avatar is not None and result[1:] != host_avatar["native_result"].split("|")[1:]:
            raise RuntimeError("The guest rendered different avatar assets than the fresh host equipped")
        evidence.update(step="verified", verified=True, player_id=int(result[1]), native_result=receipt,
                        sequence=reply["sequence"], face=result[2], plumage=result[3], armor_mesh=result[4],
                        held_mesh=result[5], armor_class=_ARMOR, held_class=_HELD)
        if not host:
            evidence.update(character_id=frame["character_id"], unreal_local_port=frame["unreal_local_port"],
                            local_pawn=frame["game"]["pawns"]["local"]["name"],
                            server_connection=frame["game"]["server_connection"])
    except Exception as error:
        evidence.update(verified=False, error_type=type(error).__name__,
                        error=str(error)[:1600] or f"Timed out at {evidence['step']}")
    runtime.write_json(target, evidence)
    if host and "generation" in evidence:
        await _record_host_peer(engine, pair, evidence)

    if evidence.get("verified") and any((pair / flag).is_file() for flag in ("crossroads-enabled.json", "campaign-enabled.json")):
        await _crossroads(engine, pair, role, scope)
    if evidence.get("verified") and (pair / "dock-enabled.json").is_file():
        await _dock_checks(engine, pair, role, scope)
        if (pair / "encounter-enabled.json").is_file():
            await _encounter(engine, pair, role, scope)


async def _reverse_ammo_pickups(engine, scope, evidence, *, interrupt=False):
    """Hold the first actual grant until its successor enters presentation."""
    original = service.Client.present_confirmed_resident_pickup
    original_claim = service.native_world_loot.Projection.present_claim
    first, second, deferred, release, done = (asyncio.Event() for _ in range(5))
    receipts, started, completed = [], [], []
    evidence.update(receipts=receipts, started=started, completed=completed)

    async def refuse_once(projection, client, bridge, target, operation, cue, **options):
        recovering = len(receipts) == 2 and operation == receipts[1]["operation"]
        if recovering and "refused" not in evidence:
            evidence["refused"] = operation
            raise service.LocalCommandNotSubmitted("busy on delayed ammo grant")
        projected = await original_claim(projection, client, bridge, target, operation, cue, **options)
        if recovering and projected and projected.get("pickup_inventory_result") == "merged":
            evidence["recovered"] = operation
        return projected

    async def delayed(client, visit, operation, loot, source, metadata, claim, inventory):
        if not claim.get("class_path", "").endswith(".Ammo_Pistol_BP_C"):
            return await original(client, visit, operation, loot, source, metadata, claim, inventory)
        receipts.append(dict(operation=operation, claim=claim, revision=inventory.get("revision"),
                             previous_item=inventory.get("previous_item"), guid=inventory.get("guid")))
        if len(receipts) == 1:
            first.set()
            await release.wait()
        else:
            second.set()
        started.append(operation)
        await original(client, visit, operation, loot, source, metadata, claim, inventory)
        completed.append(operation)
        if interrupt and len(receipts) == 2 and operation == receipts[1]["operation"]:
            key = inventory["guid"], inventory["previous_item"]
            if key in client.guest_ui.deferred_merges:
                evidence["deferred"] = operation
            deferred.set()
        if len(completed) == 2:
            done.set()

    with ExitStack() as stack:
        stack.enter_context(patch.object(service.Client, "present_confirmed_resident_pickup", delayed))
        if interrupt:
            stack.enter_context(patch.object(service.native_world_loot.Projection, "present_claim", refuse_once))
        try:
            async with asyncio.timeout(8):
                for name, arrived in (("first", first), ("second", second)):
                    reply = await engine.bridge.command("native-resident-host-creator-fixture", scope,
                                                        "fresh-avatar-cr-guest-ammo-" + name, timeout=3)
                    if reply["save_scope"] != scope or reply["ack"]["result"] != "accepted":
                        raise RuntimeError("Ammo pickup visit changed")
                    evidence[name] = reply["ack"]["message"]
                    await arrived.wait()
                if interrupt:
                    await deferred.wait()
                else:
                    await asyncio.sleep(.03)
                release.set()
                await done.wait()
        finally:
            release.set()
    evidence.update(verified=True, message="two pickups")


async def _crossroads(engine, pair, role, scope):
    start = 0
    if role == "guest" and (pair / "replacement.json").is_file():
        replacement = runtime.read_json(pair / "replacement.json")
        if replacement["pid"] != engine.pid or not 0 <= replacement["next"] < 192:
            raise RuntimeError("Invalid replacement command position")
        start = replacement["next"]
    for index in range(start, 192):
        try:
            request = await _read_until(pair / f"cr-{index}.json", lambda row: row.get(role) == engine.pid, 60)
        except TimeoutError:
            return
        action = request["action"]
        if role not in request["roles"]:
            continue
        evidence = dict(pid=engine.pid, scope=scope, role=role, action=action)
        if action in ("ending", "continue", "status"):
            frame = _session_frame(engine)
            game = frame.get("game", {})
            party = frame.get("gameplay", {})
            evidence.update(state=frame.get("state"), area=game.get("map"),
                            escape=game.get("native_campaign_escaped"), shared_escape=party.get("campaign_escape_visit"),
                            checkpoint=frame.get("revision"))
        if action.startswith("wipe-"):
            snapshot = _session_frame(engine)
            game = snapshot.get("game", {})
            party = snapshot.get("gameplay", {})
            evidence.update(area=game.get("map"), state=game.get("state"),
                            progress=snapshot.get("wipe_progress"), pending=snapshot.get("personal_reports"),
                            wipe=bool(party.get("wipe")), notice=party.get("native_resident_wipe"))
            if action == "wipe-status":
                runtime.write_json(pair / f"cr-{index}-{role}.json",
                                   dict(evidence, verified=True, message="status"))
                continue
        try:
            if action in ("ammo-race", "ammo-interrupt") and role == "guest":
                await _reverse_ammo_pickups(engine, scope, evidence, interrupt=action == "ammo-interrupt")
                runtime.write_json(pair / f"cr-{index}-{role}.json", evidence)
                continue
            flags = ("HEADLESS", "NATIVE_GUEST_RELOAD_FIXTURES", "NATIVE_STOCK_FIRE_PROOF",
                     "NATIVE_STOCK_JAMMER_PROOF", "NATIVE_STOCK_SPAWNED_NPC_SHOT_PROOF")
            with ExitStack() as stack:
                if action.startswith("assist-"):
                    stack.enter_context(patch.dict(os.environ, {"SILVERFISH_COOP_TITLE_FIXTURES": "1",
                                                              "SILVERFISH_COOP_NATIVE_PARTY_RECOVERY_PROOF": "1"}))
                if action.endswith(("-input", "-swing")) and role == "guest" and action != "jump-input":
                    stack.enter_context(patch.dict(os.environ, {"SILVERFISH_COOP_" + key: "1" for key in flags}))
                reply = await engine.bridge.command("native-resident-host-creator-fixture", scope,
                                                    f"fresh-avatar-cr-{role}-{action}", timeout=8)
            if reply["save_scope"] != scope or reply["ack"]["result"] != "accepted":
                raise RuntimeError("Crossroads visit changed")
            evidence.update(verified=True, sequence=reply["sequence"], message=reply["ack"]["message"])
        except Exception as error:
            evidence.update(verified=False, error=str(error)[:300] or type(error).__name__)
        runtime.write_json(pair / f"cr-{index}-{role}.json", evidence)


async def _encounter(engine, pair, role, scope):
    for number in range(20):
        try:
            request = await _read_until(pair / f"encounter-{number}.json", lambda row: row.get(role) == engine.pid, 20)
        except TimeoutError:
            return
        step = request["step"]
        if step == "input" and role != "guest":
            continue
        target = pair / f"encounter-{number}-{role}.json"
        evidence = dict(pid=engine.pid, scope=scope, role=role, step=step)
        try:
            name = {"prepare": role, "read": "read-" + role, "input": "input"}[step]
            # The resident title validates the process environment on admission.
            # Enable only the private fixture call, then restore the exact flags.
            flags = ("HEADLESS", "NATIVE_GUEST_RELOAD_FIXTURES", "NATIVE_STOCK_FIRE_PROOF",
                     "NATIVE_STOCK_DOCK_COMBAT_PROOF") if step == "input" else ()
            keys = ["SILVERFISH_COOP_" + flag for flag in flags]
            prior = {key: os.environ.get(key) for key in keys}
            try:
                for key in keys:
                    os.environ[key] = "1"
                async with asyncio.timeout(5):
                    while True:
                        try:
                            reply = await engine.bridge.command("native-resident-host-creator-fixture", scope,
                                                                "fresh-avatar-fight-" + name, timeout=4)
                            break
                        except RuntimeError as error:
                            if str(error) not in ("native_resident_shot_fixture_input_busy", "encounter_equip_pending"):
                                raise
                            await asyncio.sleep(.15)
            finally:
                for key, value in prior.items():
                    if value is None:
                        os.environ.pop(key, None)
                    else:
                        os.environ[key] = value
            if reply["save_scope"] != scope or reply["ack"]["result"] != "accepted":
                raise RuntimeError("Encounter left the private visit")
            evidence.update(verified=True, sequence=reply["sequence"], message=reply["ack"]["message"])
        except Exception as error:
            evidence.update(verified=False, error=str(error)[:300] or type(error).__name__)
        runtime.write_json(target, evidence)


_trace = []


def _trace_dock(stack):
    # Record only the private checks, in memory until the next observation.
    original = runtime.Bridge.resident_power_presses
    action = service.Client.gameplay_action
    interact = native_stock_switch.interact

    def presses(bridge):
        rows = original(bridge)
        for _, serial, _ in rows:
            _trace.append(["input", serial])
        return rows

    async def observed(label, call, *args, **options):
        _trace.append([label, "started"])
        try:
            reply = await call(*args, **options)
        except Exception as error:
            _trace.append([label, type(error).__name__, str(error)[:120]])
            raise
        _trace.append([label, reply.get("native_stock_switch_interaction")])
        return reply

    async def send(client, kind, *args, **options):
        if kind == native_stock_switch.REPORT:
            return await observed("guest", action, client, kind, *args, **options)
        return await action(client, kind, *args, **options)

    async def receive(*args, **options):
        return await observed("host", interact, *args, **options)

    stack.enter_context(patch.object(runtime.Bridge, "resident_power_presses", presses))
    stack.enter_context(patch.object(service.Client, "gameplay_action", send))
    stack.enter_context(patch.object(native_stock_switch, "interact", receive))


async def _dock_checks(engine, pair, role, scope):
    for stage in ("baseline", "change", "changed", "restore", "restored"):
        press = stage in ("change", "restore")
        if press and role != "guest":
            continue
        target = pair / f"dock-{stage}-{role}.json"
        evidence = dict(pid=engine.pid, scope=scope, role=role, stage=stage)
        try:
            await _read_until(pair / f"dock-{stage}.json", lambda row: row.get(role) == engine.pid, 30)
            action = "fresh-avatar-dock-" + (stage if press else role)
            reply = await engine.bridge.command("native-resident-host-creator-fixture", scope, action, timeout=6)
            fields = reply["ack"]["message"].split("|")
            if (reply["save_scope"] != scope or reply["ack"]["result"] != "accepted"
                    or len(fields) != 6 or fields[0] != "dock"):
                raise RuntimeError("Missing native Dock observation")
            evidence.update(verified=True, sequence=reply["sequence"], radio=fields[1], circuit=fields[2],
                            worker=fields[3], life=fields[4], resolved=fields[5] == "1")
        except Exception as error:
            evidence.update(verified=False, error=str(error)[:300] or type(error).__name__)
        runtime.write_json(target, dict(evidence, trace=_trace[-20:]))


async def _drive_creator(engine, scope, recipe, mounted):
    frame = await asyncio.wait_for(mounted, 25)
    for port in {engine.internal_port, recipe["port"]}:
        if await asyncio.to_thread(owns_udp_port, engine.pid, port):
            raise RuntimeError("The host opened a listener before stock character creation finished")

    actions = []

    async def press(action, expected):
        reply = await engine.bridge.command("native-resident-host-creator-fixture", scope.id, action, timeout=7)
        ack = reply["ack"]
        if (reply["save_scope"] != scope.id or reply["sequence"] < frame["sequence"]
                or (ack["result"], ack["message"]) != ("accepted", expected)):
            raise RuntimeError(f"Unexpected stock creator result for {action}")
        actions.append({"action": action, "receipt": ack["message"], "sequence": reply["sequence"]})

    async with asyncio.timeout(8):
        while True:
            try:
                await press("observe", "page=0")
                break
            except RuntimeError as error:
                if str(error) != "stock_creator_menu_unavailable":
                    raise
                await asyncio.sleep(.05)
    for action, expected in (("preset", "page=4"), ("next", "page=3"), ("finish", "stock_finish_invoked")):
        await press(action, expected)

    return {
        "editor_map": frame["map"],
        "editor_sequence": frame["sequence"],
        "listener_absent_before_finish": True,
        "actions": actions,
    }


@asynccontextmanager
async def install(supervisor, title, forms):
    """Install fixture input for this private title supervisor's lifetime."""
    profile = title.profile
    work = profile.parents[2]
    case = work.parent
    token = _CASE.fullmatch(case.name)
    if (token is None or work.name not in {"host", "guest"} or case.parent.name != "proof"
            or case.parent.parent.name != "GuestDoorResponsiveness"
            or profile != work / "titles" / "local" / "game-user"):
        raise ValueError("The fresh-host actor requires an isolated Direct IP pair profile")

    pair = case / "pair"
    recipe = runtime.read_json(pair / "settings.json", limit=4096)
    if (set(recipe) != {"campaign", "port"} or recipe["campaign"] != f"native-title-pair-{token[1]}"
            or type(recipe["port"]) is not int or not 1 <= recipe["port"] <= 65535):
        raise ValueError("The fresh-host actor settings do not match its private pair")

    task = await run_fixture(title, forms, supervisor, pair, work.name)
    original = EmbeddedEngine.create_stock_host
    observe_title = EmbeddedEngine.observe_title
    receipt = pair / "host-creator-input.json"
    avatar_task = None

    async def observe_gameplay_title(engine, *, timeout=12):
        nonlocal avatar_task
        await observe_title(engine, timeout=timeout)
        expected = work / ("campaigns" if work.name == "host" else "clients") / (
            recipe["campaign"] if work.name == "host" else "local")
        if (avatar_task is None and engine.session_directory == expected and engine.profile == profile
                and engine.pid == title.pid and not (pair / f"{work.name}-avatar.json").exists()):
            avatar_task = asyncio.create_task(_check_avatar(engine, pair, work.name, recipe))

    async def create_stock_host(engine, scope, *, on_progress=None, timeout=30):
        if engine.session_directory != work / "campaigns" / recipe["campaign"]:
            return await original(engine, scope, on_progress=on_progress, timeout=timeout)
        if (engine.pid != title.pid or engine.profile != profile or scope.profile != profile or receipt.exists()
                or not engine.bridge.resident_host_native_status or engine.bridge.local_bridge is None):
            raise ValueError("The stock creator does not match this fixture's resident host")

        mounted = asyncio.get_running_loop().create_future()

        def progress(frame):
            if on_progress is not None:
                on_progress(frame)
            if not mounted.done() and frame["native_stock_creator"]["state"] == "creating":
                if (frame["map"], frame["save_scope"]) != (_EDITOR, scope.id):
                    raise RuntimeError("The host creator entered an unexpected world or save scope")
                mounted.set_result(frame)

        evidence = {"pid": engine.pid, "scope": scope.id, **recipe}
        try:
            async with asyncio.TaskGroup() as group:
                driver = group.create_task(_drive_creator(engine, scope, recipe, mounted))
                hosted = await original(engine, scope, on_progress=progress, timeout=timeout)
                if hosted is None:
                    raise RuntimeError("The stock host creator returned to the title instead of finishing")
            evidence.update(driver.result(), verified=True, hosted_sequence=hosted["sequence"])
        except Exception as error:
            detail = error.exceptions[0] if isinstance(error, ExceptionGroup) else error
            runtime.write_json(receipt, dict(evidence, verified=False, error_type=type(detail).__name__,
                                             error=str(detail)[:1600]))
            raise
        runtime.write_json(receipt, evidence)
        return hosted

    try:
        with ExitStack() as stack:
            if (pair / "dock-enabled.json").is_file():
                _trace_dock(stack)
            stack.enter_context(patch.object(EmbeddedEngine, "observe_title", observe_gameplay_title))
            if work.name == "host":
                stack.enter_context(patch.object(EmbeddedEngine, "create_stock_host", create_stock_host))
            yield
    finally:
        tasks = (task,) if avatar_task is None else (task, avatar_task)
        for pending in tasks:
            pending.cancel()
        await asyncio.gather(*tasks, return_exceptions=True)

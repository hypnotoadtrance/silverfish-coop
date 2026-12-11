"""Exercise the same authored Dock worker and its real stock loot in a two-seat native run."""

import asyncio
from contextlib import nullcontext
from dataclasses import replace
import math
import os
import time
from types import SimpleNamespace
from unittest.mock import patch
import uuid

from tools.silverfish import (
    gameplay_snapshot, native_anomaly_effects, native_damage_feedback, native_destructibles, native_flare, native_guest_drop_record,
    native_guest_ui, native_host_save,
    native_resident_combat, native_wallet, native_world_loot, runtime,
)
from tools.silverfish.authored_routes import AUTHORED_ROUTES
from tools.silverfish.content_paths import named_actor
from tools.silverfish.embedded_engine import _current_startup
from tools.silverfish.guest_weapon_profiles import (
    AMMO_BY_PATH, FIREARMS, FORTY_MM_BUCKSHOT, FORTY_MM_FLARE, FORTY_MM_GAS, FORTY_MM_THERMO,
)
from tools.silverfish.local_bridge import LocalCommandReplyUnavailable
from tools.silverfish.travel import OBSERVATORY

from ._native_resident_host_detached_save_fixture import (
    SELECTABLE_SETTINGS, character_state, fingerprint, message, wait_for, worker_events,
)
from ._native_stock_door_live_fixture import run_optional


FLAG = "SILVERFISH_COOP_NATIVE_STOCK_DOCK_COMBAT_PROOF"
RECONCILIATION_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_DOCK_RECONCILIATION_PROOF"
RECONCILIATION_SHOT = 2
DOCK = "/Game/Classes/Maps/Maps_Dungeons/Tut_Dock_P"
WORKER = f"{DOCK}.Tut_Dock_P:PersistentLevel.NPC_Survivor_Worker_C_2"
WAREHOUSE_CIRCUIT = f"CircutBox_BP_C {DOCK}.Tut_Dock_P:PersistentLevel.CircutBox_BP_C_1"
WAREHOUSE_RADIO = f"Prop_Radio01_C {DOCK}.Tut_Dock_P:PersistentLevel.Prop_Radio01_C_3"
WAREHOUSE_PLANK = "Dest_WoodPlank_BP_C_1"
POWER_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_POWER_PROOF"
SHOTGUN_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_DOCK_SHOTGUN_PROOF"
RELOAD_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_RELOAD_PROOF"
UNLISTED_FIREARMS = {
    "stock-pdw900": "/Game/Classes/Weapons/Wep_PDW900.Wep_PDW900_C",
    "stock-338-pistol": "/Game/Classes/Weapons/Wep_338Pistol.Wep_338Pistol_C",
}
ALTERNATE_LAUNCHER_AMMO = {"grenade-launcher-buckshot": FORTY_MM_BUCKSHOT,
                           "grenade-launcher-thermo": FORTY_MM_THERMO,
                           "grenade-launcher-flare": FORTY_MM_FLARE,
                           "grenade-launcher-gas": FORTY_MM_GAS}
SCRIPTED_BLASTS = {"grenade-launcher": "projectilefrag", "grenade-launcher-thermo": "projectilethermo",
                   "grenade-launcher-flare": "projectileflare"}
PERSISTENT_PAYLOADS = {"grenade-launcher-flare": "flare", "grenade-launcher-gas": "gas"}
RELOAD_FAMILIES = ("anti-materiel-rifle", "mp28", "break-action-50", "grenade-launcher", *UNLISTED_FIREARMS,
                   *ALTERNATE_LAUNCHER_AMMO)
FLARE_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_DOCK_FLARE_PROOF"
EXIT_WALL_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_EXIT_WALL_PROOF"
DEBRIS_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_DOCK_DEBRIS_PROOF"
PARTY_RECOVERY_FLAG = "SILVERFISH_COOP_NATIVE_PARTY_RECOVERY_PROOF"
FLARE = "/Game/Classes/Equipment/Eqp_Flare.Eqp_Flare_C"
ROUTES = tuple(next(route for route in AUTHORED_ROUTES if (route.source, route.destination, route.entrance) == (
    source, destination, "Obs_Dock")) for source, destination in ((OBSERVATORY, DOCK), (DOCK, OBSERVATORY)))
FIGHT_TIMEOUT = 115
GUEST_HURT_WAIT = 2.5


def record(shared, label, identity, **fields):
    runtime.write_json(shared / f"{label}.json", {**identity, **fields})


async def witness(shared, label, identity, timeout=10):
    def matches(row):
        return (row.get("session"), row.get("character"), row.get("visit"), row.get("map")) == (
            identity["session"], identity["character"], identity["visit"], identity["map"])

    return await message(shared / f"{label}.json", matches, timeout=timeout)


async def warehouse_power(fixture, *, expected=None, power=None):
    last = b""
    try:
        async with asyncio.timeout(8):
            while True:
                last = await fixture.action(28, WAREHOUSE_CIRCUIT)
                fields = last.split(b"\t")
                if len(fields) == 4 and fields[0] == b"circuit":
                    powered, bulbs, visible = map(int, fields[1:])
                    state = powered, bulbs, visible
                    if (0 < bulbs and 0 <= visible <= bulbs and (expected is None or state == expected)
                            and (power is None or powered == power)):
                        return state
                await asyncio.sleep(.1)
    except TimeoutError as error:
        raise AssertionError(f"Warehouse circuit readback {last!r}, expected {expected!r}") from error


async def warehouse_switch(shared, fixture, identity, *, host):
    if host:
        baseline = await warehouse_power(fixture)
        record(shared, "b-warehouse-circuit-ready", identity, state=baseline)
        notice = await witness(shared, "a-warehouse-circuit-toggled", identity)
        changed = tuple(notice["state"])
        assert changed[:2] == (1 - baseline[0], baseline[1]) and changed[2] != baseline[2], notice
        await warehouse_power(fixture, expected=changed)
        # Space out the two players' presses while the stock switch moves.
        await asyncio.sleep(1.25)
        await warehouse_power(fixture, expected=changed)
        assert await fixture.action(27, WAREHOUSE_CIRCUIT) == b"stock_interact_pressed"
        await warehouse_power(fixture, expected=baseline)
        record(shared, "b-warehouse-circuit-restored", identity)
        await witness(shared, "a-warehouse-circuit-restored", identity)
        record(shared, "b-stock-warehouse-circuit-proof", identity, before=baseline, after=changed, verified=True)
    else:
        notice = await witness(shared, "b-warehouse-circuit-ready", identity)
        baseline = tuple(notice["state"])
        await warehouse_power(fixture, expected=baseline)
        assert await fixture.action(27, WAREHOUSE_CIRCUIT) == b"stock_interact_pressed"
        last = await warehouse_power(fixture, power=1 - baseline[0])
        record(shared, "a-warehouse-circuit-toggled", identity, state=last)
        await witness(shared, "b-warehouse-circuit-restored", identity)
        await warehouse_power(fixture, expected=baseline)
        record(shared, "a-warehouse-circuit-restored", identity)


async def fixture_reply(fixture, action, argument, *, retry=(), timeout=8):
    last = b""
    try:
        async with asyncio.timeout(timeout):
            while True:
                last = await fixture.action(action, argument)
                if last != b"zone_fixture_pause_lease_unavailable" and not last.startswith(retry):
                    return last
                await asyncio.sleep(.075)
    except TimeoutError as error:
        raise AssertionError(f"Dock stock action {action} failed with last reply {last!r}") from error


async def dock_flare_world(fixture, projectile):
    raw = await fixture_reply(fixture, 194, f"flare-world|{projectile}", retry=(b"dock_fixture_waiting_",))
    tag, lit, visible, replicating, *position = raw.split(b"\t")
    assert tag == b"stock-dock-flare" and (lit, visible) == (b"true", b"true"), raw
    coordinates = tuple(map(float, position))
    assert len(coordinates) == 3 and all(map(math.isfinite, coordinates)), raw
    return {"location": coordinates, "replicating": replicating == b"true"}


async def guest_flare(shared, fixture, client, identity):
    before = fingerprint(client.bridge.process.profile)
    notice = await witness(shared, "b-stock-dock-flare-ready", identity)
    guid = notice["guid"]
    loadout = loadout_sample(await fixture_reply(fixture, 194, f"flare-loadout|{guid}"), shotgun=True)
    assert (loadout["guid"], loadout["rounds"]) == (guid, 2), loadout
    await fixture_reply(fixture, 194, f"flare-equip|{guid}")
    assert await fixture_reply(fixture, 194, f"flare-read|{guid}", retry=(b"dock_fixture_waiting_",)
                               ) == f"stock-dock-equip-ready\t{guid}\t2".encode("ascii")
    sent = []
    action = client.gameplay_action

    async def capture(verb, operation, target, *args, **kwargs):
        reply = await action(verb, operation, target, *args, **kwargs)
        if verb == native_flare.RESIDENT and guid in target:
            sent.append((operation, target, reply[native_flare.RESIDENT_RESULT]))
        return reply

    with patch.object(client, "gameplay_action", capture):
        assert await fixture.action(194, f"flare-press|{guid}") == b"stock-dock-flare-input"
        await asyncio.sleep(.25)
        assert await fixture.action(194, f"flare-release|{guid}") == b"stock-dock-flare-input"
        await wait_for(lambda: sent, "one relayed stock guest flare throw", timeout=10)
    (operation, target, receipt), = sent
    assert receipt["throw"] == target.split("@", 3)[-1]
    replay = await action(native_flare.RESIDENT, operation, target)
    assert replay[native_flare.RESIDENT_RESULT] == receipt
    outcome = replay[native_flare.RESIDENT_RESULT]
    assert (outcome["status"], outcome["before"], outcome["after"], outcome["guid"]) == ("applied", 2, 1, guid), outcome
    record(shared, "a-stock-dock-flare-thrown", identity, proof=outcome)
    position = await dock_flare_world(fixture, outcome["projectile"])
    assert await fixture.action(194, f"flare-read|{guid}") == f"stock-dock-equip-ready\t{guid}\t1".encode("ascii")
    assert fingerprint(client.bridge.process.profile) == before
    record(shared, "a-stock-dock-flare-visible", identity, position=position)
    await witness(shared, "b-stock-dock-flare-proof", identity)


async def host_flare(shared, fixture, engine, host, identity, pawn, checkpoint):
    before = fingerprint(engine.profile, engine.session_directory)
    revision = checkpoint(engine)["revision"]
    guid = uuid.uuid4().hex.upper()
    loadout = loadout_sample(await fixture_reply(fixture, 194, f"flare-loadout|{guid}|{pawn}",
                                                 retry=(b"dock_fixture_waiting_",)), shotgun=True)
    assert (loadout["guid"], loadout["rounds"]) == (guid, 2), loadout
    command = engine.bridge.command
    settlements, reads = [], []

    async def lose_flare_reply(action, *args, **options):
        if action not in native_flare.LOCAL_COMMANDS or not args[5].startswith(f"{guid}|"):
            return await command(action, *args, **options)
        if action == native_flare.RESIDENT and not settlements:
            before = await command(native_flare.RECOVER, *args, timeout=2, update_status=False)
            assert before["status"] == "native_guest_flare_refused_receipt_missing", before
            applied = await command(action, *args, **options)
            assert applied["status"] == "accepted" and applied["after"] == 1, applied
            settlements.append((args, options["command_id"], applied))
            raise LocalCommandReplyUnavailable("Private test lost the reply after the stock flare spawned")
        receipt = await command(action, *args, **options)
        if action == native_flare.RECOVER:
            reads.append((args, options["command_id"], receipt))
            conflicting = (*args[:4], str(int(args[4]) + 1), *args[5:])
            refusal = await command(action, *conflicting, timeout=2, update_status=False)
            assert refusal["status"] == "native_guest_flare_refused_operation", refusal
        return receipt

    with patch.object(engine.bridge, "command", new=lose_flare_reply):
        record(shared, "b-stock-dock-flare-ready", identity, guid=guid)
        thrown = await witness(shared, "a-stock-dock-flare-thrown", identity, timeout=24)
    assert len(settlements) == 1 and reads == settlements, (settlements, reads)
    outcome = thrown["proof"]
    assert (outcome["after"], outcome["guid"]) == (1, guid), outcome
    assert outcome["projectile"] == reads[0][2]["projectile"], (outcome, reads)
    position = await dock_flare_world(fixture, outcome["projectile"])
    record(shared, "b-stock-dock-flare-visible", identity, position=position)
    inventory = await engine.bridge.capture_guest_inventory(host.control.generation, host.zone_epoch, DOCK,
                                                           identity["character"], pawn)
    weapon, = [row for row in inventory.splitlines() if guid.encode("ascii") in row]
    assert b"Ammo_6_4B455DAC4579E0B5AA2B1794FFE3E788=1" in weapon, weapon
    guest = await witness(shared, "a-stock-dock-flare-visible", identity, timeout=12)
    assert checkpoint(engine)["revision"] == revision and fingerprint(engine.profile, engine.session_directory) == before
    record(shared, "b-stock-dock-flare-proof", identity, verified=True, share=outcome["projectile"],
           host_position=position, guest_position=guest["position"], checkpoint_unchanged=True, reply_recovered=True)


async def dock_throwable_blast(shared, fixture, identity, kind, *, client=None):
    prefix = f"stock-dock-throwable-{kind}"
    if client is None:
        raw = await fixture_reply(fixture, 194, f"throwable-blast|{kind}")
        tag, projectile, *location = raw.decode("ascii").split("\t")
        assert tag == "stock-dock-throwable-blast" and len(location) == 3, raw
        record(shared, f"b-{prefix}-staged", identity, projectile=projectile, point=list(map(float, location)))
        guest = await witness(shared, f"a-{prefix}-cue", identity, timeout=12)
        assert guest["kind"] == kind, guest
        return

    command = client.bridge.command
    cue = asyncio.Event()
    applied = []

    async def observe(name, *args, **kwargs):
        result = await command(name, *args, **kwargs)
        if name == native_anomaly_effects.RESIDENT_STOCK_EXPLOSION:
            serial, media, x, y, z, scale, volume, *details = args[-1].split("|")
            if media == kind and result.get(native_anomaly_effects.STOCK_EXPLOSION_VIEW) == {
                    "map": DOCK, "epoch": identity["visit"]}:
                applied.append({"kind": media, "serial": int(serial), "point": list(map(float, (x, y, z))),
                                "scale": float(scale), "volume": float(volume), "details": details})
                cue.set()
        return result

    with patch.object(client.bridge, "command", observe):
        staged = await witness(shared, f"b-{prefix}-staged", identity, timeout=12)
        async with asyncio.timeout(8):
            await cue.wait()
        await asyncio.sleep(.35)
        proof, = applied
        assert math.dist(staged["point"], proof["point"]) < 1200 and proof["scale"] > 0 and proof["volume"] > 0, proof
        expected = [
            "/Game/Assets/PFX/FX_Blast_HEGrenade.FX_Blast_HEGrenade",
            "/Game/Assets/Sounds/MetaSounds/MS_Grenade01.MS_Grenade01",
            "meta", "/Game/Assets/Sounds/SoundClasses/Blast_Attenuation.Blast_Attenuation",
        ] if kind == "grenadeauthored" else []
        assert proof["details"] == expected, proof
        record(shared, f"a-{prefix}-cue", identity, **proof)


async def guest_equipped_grenade(shared, fixture, client, identity, kind):
    prefix = f"stock-dock-equipped-{kind}"
    guid = (await witness(shared, f"b-{prefix}-seeded", identity))["guid"]
    assert (await fixture_reply(fixture, 194, f"grenade-loadout|{kind}|{guid}")).startswith(b"stock-dock-loadout\t")
    await fixture_reply(fixture, 194, f"grenade-equip|{kind}|{guid}")
    equipped = f"stock-dock-equip-ready\t{guid}\t".encode("ascii")
    assert await fixture_reply(fixture, 194, f"grenade-read|{kind}|{guid}",
                               retry=(b"dock_fixture_waiting_",)) == equipped + b"2"
    sent, played = [], []
    action, command = client.gameplay_action, client.bridge.command

    async def observe_throw(verb, operation, target, *args, **kwargs):
        result = await action(verb, operation, target, *args, **kwargs)
        if verb == native_flare.RESIDENT and guid in target:
            sent.append((operation, target, result[native_flare.RESIDENT_RESULT]))
        return result

    async def observe_cue(verb, *args, **kwargs):
        reply = await command(verb, *args, **kwargs)
        if (verb == native_anomaly_effects.RESIDENT_STOCK_EXPLOSION and args[-1].split("|")[1] == kind
                and reply.get(native_anomaly_effects.STOCK_EXPLOSION_VIEW) == {"map": DOCK, "epoch": identity["visit"]}):
            played.append(args[-1])
        return reply

    with patch.object(client, "gameplay_action", observe_throw), patch.object(client.bridge, "command", observe_cue):
        assert await fixture_reply(fixture, 194, f"grenade-press|{kind}|{guid}") == b"stock-dock-flare-input"
        await asyncio.sleep(.25)
        assert await fixture_reply(fixture, 194, f"grenade-release|{kind}|{guid}") == b"stock-dock-flare-input"
        await wait_for(lambda: sent, f"stock {kind} throw receipt", timeout=7)
        operation, target, receipt = sent[0]
        assert (receipt["guid"], receipt["before"], receipt["after"], receipt["status"]) == (guid, 2, 1, "applied"), receipt
        assert receipt["fuse_ms"] >= 0
        assert await fixture_reply(fixture, 194, f"grenade-read|{kind}|{guid}") == equipped + b"1"
        replay = await action(native_flare.RESIDENT, operation, target)
        assert replay[native_flare.RESIDENT_RESULT] == receipt, replay
        await wait_for(lambda: played, f"stock {kind} blast cue", timeout=8)
        await asyncio.sleep(.25)
        assert len(sent) == len(played) == 1, (sent, played)
    record(shared, f"a-{prefix}-settled", identity, receipt=receipt, cue=played[0])


async def host_equipped_grenade(shared, fixture, engine, worker, identity, pawn, checkpoint, kind):
    prefix = f"stock-dock-equipped-{kind}"
    guid = uuid.uuid4().hex.upper()
    rounds = await fixture_reply(fixture, 194, f"grenade-loadout|{kind}|{guid}|{pawn}",
                                 retry=(b"dock_fixture_waiting_",))
    assert rounds == f"stock-dock-loadout\t{guid}\t2\tseeded".encode("ascii"), rounds
    revision = checkpoint(engine)["revision"]
    command = engine.bridge.command
    thrown = []

    async def observe_throw(verb, *args, **kwargs):
        reply = await command(verb, *args, **kwargs)
        if verb == native_flare.RESIDENT and args[5].startswith(guid + "|"):
            thrown.append(reply)
        return reply

    with patch.object(engine.bridge, "command", observe_throw):
        record(shared, f"b-{prefix}-seeded", identity, guid=guid)
        guest = await witness(shared, f"a-{prefix}-settled", identity, timeout=24)
    host_reply, replay = thrown
    assert replay == host_reply, thrown
    assert host_reply["status"] == "accepted" and host_reply["projectile"] == guest["receipt"]["projectile"], host_reply
    assert host_reply["fuse_ms"] == guest["receipt"]["fuse_ms"] and host_reply["after"] == 1, host_reply
    inventory = await engine.bridge.capture_guest_inventory(worker.control.generation, identity["visit"], DOCK,
                                                           identity["character"], pawn)
    weapon, = [row for row in inventory.splitlines() if guid.encode("ascii") in row]
    assert b"Ammo_6_4B455DAC4579E0B5AA2B1794FFE3E788=1" in weapon, weapon
    assert checkpoint(engine)["revision"] == revision
    record(shared, f"b-{prefix}-settled", identity, verified=True, projectile=host_reply["projectile"],
           fuse_ms=host_reply["fuse_ms"], checkpoint_unchanged=True)


async def dock_wallet_debt(shared, fixture, identity, *, client=None, checkpoint=None):
    async def stock_wallet():
        raw = await fixture_reply(fixture, 194, "wallet-debt-read")
        tag, cash, debt = raw.split(b"\t")
        assert tag == b"stock-dock-wallet", raw
        return int(cash), int(debt)

    if client is None:
        before = await stock_wallet()
        saved = checkpoint()
        record(shared, "b-stock-dock-debt-initial", identity, wallet=before)
        await witness(shared, "a-stock-dock-debt-reconciled", identity)
        assert await stock_wallet() == before, "The private debt edit reached the host"
        raw = await fixture_reply(fixture, 194, "wallet-debt-edit")
        assert raw == f"stock-dock-debt-edit\t{before[1]}\t{before[1] - 15003}".encode(), raw
        updated = before[0], before[1] - 15003
        assert await stock_wallet() == updated
        record(shared, "b-stock-dock-debt-updated", identity, wallet=updated)
        await witness(shared, "a-stock-dock-debt-updated", identity)
        assert checkpoint() == saved
        record(shared, "b-stock-dock-debt-proof", identity, original=before, final=updated, checkpoint_unchanged=True)
        return

    initial = await witness(shared, "b-stock-dock-debt-initial", identity)
    cash, debt = initial["wallet"]

    async def sees(expected):
        async with asyncio.timeout(8):
            while (client.gameplay.get(native_wallet.DEBT) != expected[1] or await stock_wallet() != expected):
                await asyncio.sleep(.075)

    await sees((cash, debt))
    raw = await fixture_reply(fixture, 194, "wallet-debt-edit")
    assert raw == f"stock-dock-debt-edit\t{debt}\t{debt - 737}".encode(), raw
    await sees((cash, debt))
    record(shared, "a-stock-dock-debt-reconciled", identity, edited=debt - 737, restored=debt)
    updated = await witness(shared, "b-stock-dock-debt-updated", identity)
    await sees(tuple(updated["wallet"]))
    record(shared, "a-stock-dock-debt-updated", identity, wallet=updated["wallet"])


async def read_worker(fixture):
    raw = await fixture_reply(fixture, 194, "sample", retry=(b"dock_fixture_waiting_",))
    row = raw.decode("utf-8").split("\t")
    assert len(row) >= 18 and row[:2] == ["stock-dock-sample", WORKER] and row[2] in {"0", "1"}, row
    numbers = tuple(float(value) for value in (row[4], *row[7:9], *row[11:16]))
    assert all(map(math.isfinite, numbers)) and all(value in ("-", "guest", "host", "other") for value in row[5:7])
    simulating, collision = map(int, row[16:18])
    assert simulating in (-1, 0, 1) and -1 <= collision <= 255, row
    health, guest, host, before, after, *position = numbers
    return {"actor": row[1], "alive": row[2] == "1", "corpse": int(row[3]), "health": health,
            "target": row[5], "credit": row[6], "guest_health": guest, "host_health": host,
            "guest_hits": int(row[9]), "host_hits": int(row[10]), "hit_before": before, "hit_after": after,
            "position": position, "mesh_simulating": None if simulating < 0 else bool(simulating),
            "mesh_collision": None if collision < 0 else collision, "drops": row[18:]}


def loadout_sample(raw, *, shotgun=False):
    row = raw.decode("ascii").split("\t")
    assert len(row) == 4 and row[0] == "stock-dock-loadout", ("Dock sidearm preparation", raw)
    _, guid, rounds, source = row
    assert len(guid) == 32 and guid.isalnum() and source in ("seeded", "reused"), raw
    rounds = int(rounds)
    assert rounds in (1, 2) if shotgun else 4 <= rounds <= 8, raw
    return {"guid": guid, "rounds": rounds, "source": source}


async def wait_worker(fixture, check, description, *, timeout=8, required=True):
    last = None
    try:
        async with asyncio.timeout(timeout):
            while True:
                last = await read_worker(fixture)
                if check(last):
                    return last
                await asyncio.sleep(.10)
    except TimeoutError as error:
        if not required and last is not None:
            return last
        raise AssertionError(f"No {description}. Last Dock worker readback was {last!r}") from error


def stock_ragdoll_marker(row):
    marker = row.get("corpse")
    # PhysicsOnly and QueryAndPhysics both permit the stock body to simulate.
    if (row.get("actor") == WORKER and row.get("alive") is False and type(marker) is int and marker > 0
            and row.get("mesh_simulating") is True and row.get("mesh_collision") in (2, 3)):
        return marker
    return None


def matching_ragdoll_marker(host, guest):
    if host.get("verified") is not True or guest.get("verified") is not True:
        return None
    host_marker = stock_ragdoll_marker(host.get("worker", {}))
    return host_marker if host_marker == stock_ragdoll_marker(guest.get("worker", {})) else None


async def record_stock_ragdoll(shared, side, identity, fixture):
    try:
        worker = await wait_worker(fixture, stock_ragdoll_marker, f"the {side} seat's exact marked stock worker ragdoll")
        result = {"verified": True, "worker": worker}
    except AssertionError as error:
        result = {"verified": False, "error": str(error)}
    record(shared, f"{side}-stock-dock-ragdoll", identity, **result)
    return result


async def approach(fixture, verb, pawn, *, allow_defeated=False):
    reply = await fixture_reply(fixture, 193, f"{verb}|{pawn}", retry=(b"dock_fixture_waiting_",))
    if allow_defeated and reply == b"dock_fixture_worker_already_dead":
        return None
    tag, *values = reply.decode("ascii").split("\t")
    assert tag == "stock-dock-approach" and len(values) == 3, reply
    point = tuple(map(float, values))
    assert all(map(math.isfinite, point)), reply
    return point


def scoped_guest_position(client, identity):
    if client.stock_interaction_scope() == (identity["session"], identity["visit"], DOCK, identity["pawn"]):
        position = client.last_game["pawns"]["local"].get("location")
        if position and len(position) == 3 and all(map(math.isfinite, position)):
            return position
    return None


async def guest_position(client, identity, point):
    def near():
        position = scoped_guest_position(client, identity)
        return position if position and math.dist(position, point) < 70 else None

    try:
        return await wait_for(near, "the guest's stock Dock approach", timeout=6)
    except AssertionError as error:
        actual = scoped_guest_position(client, identity)
        raise AssertionError(f"Dock approach did not reach {point!r}. Last scoped guest position was {actual!r}") from error


async def guest_shotgun(shared, fixture, client, identity):
    before = fingerprint(client.bridge.process.profile)
    request = await witness(shared, "b-stock-dock-shotgun-ready", identity, timeout=18)
    guid = request["loadout"]["guid"]
    prepare = "seed-loadout" if request["loadout"]["source"] == "seeded" else "match-loadout"
    own = loadout_sample(await fixture_reply(fixture, 193, f"{prepare}|{guid}",
                                             retry=(b"dock_fixture_waiting_loadout_projection",)), shotgun=True)
    assert (own["guid"], own["rounds"]) == (guid, 1), own
    await fixture_reply(fixture, 194, f"equip|{guid}")
    confirmed = await fixture_reply(fixture, 194, f"read-equipped|{guid}", retry=(b"dock_fixture_waiting_",))
    assert confirmed == f"stock-dock-equip-ready\t{guid}\t1".encode("ascii"), confirmed
    baseline = time.time()
    started = await fixture_reply(fixture, 194, f"reload|{guid}")
    assert started.startswith(b"stock-dock-reload\t1\t"), started
    event = await wait_for(lambda: next((row for row in worker_events(client.control, since=baseline)
                                         if (row.get("event", "").startswith("native_weapon_reload_result_")
                                             or row.get("event", "").startswith("native_guest_reload_input"))), None),
                           "the Sawed-Off Shotgun manual reload", timeout=12)
    assert event["event"] in ("native_weapon_reload_result_relayed", "native_guest_reload_input"), event
    if event["event"] == "native_guest_reload_input":
        state = event["native_guest_weapon"]
        assert (state["guid"], state["before"], state["after"]) == (guid, 1, 2), state
        assert state["reserve_before"] - state["reserve_after"] == 1, state
    assert await fixture_reply(fixture, 194, f"read-equipped|{guid}", retry=(b"dock_fixture_waiting_",)
                               ) == f"stock-dock-equip-ready\t{guid}\t2".encode("ascii")
    record(shared, "a-stock-dock-shotgun-reloaded", identity, operation=event["operation_id"], path=event["event"])

    ready = await witness(shared, "b-stock-dock-shotgun-position", identity)
    await guest_position(client, identity, ready["position"])
    for index in range(1, 3):
        raw = await fixture_reply(fixture, 195, f"fire|{guid}", retry=(
            b"native_resident_shot_fixture_target_lane_unavailable", b"native_resident_shot_fixture_scope_unavailable",
            b"native_resident_shot_fixture_input_busy",
        ))
        tag, sequence, loaded, remaining, births = raw.split(b"\t")
        assert tag == b"stock-dock-shot" and (int(loaded), int(remaining), int(births)) == (3 - index, 2 - index, 9), raw
        record(shared, f"a-stock-dock-shotgun-{index}", identity, sequence=int(sequence))
        settled = await witness(shared, f"b-stock-dock-shotgun-{index}", identity, timeout=14)
        if settled["dead"]:
            await wait_worker(fixture, stock_ragdoll_marker, "the guest's Sawed-Off Shotgun kill")
            break
        if settled.get("position") is not None:
            await guest_position(client, identity, settled["position"])
    else:
        raise AssertionError("The warehouse worker survived two Sawed-Off Shotgun hits")
    assert fingerprint(client.bridge.process.profile) == before
    record(shared, "a-stock-dock-shotgun-verified", identity)


async def host_shotgun(shared, fixture, engine, host, identity, pawn, checkpoint):
    revision = checkpoint(engine)["revision"]
    before = fingerprint(engine.profile, engine.session_directory)
    character = identity["character"]
    guid = uuid.uuid4().hex.upper()
    loadout = loadout_sample(await fixture_reply(fixture, 193, f"loadout|{guid}|{pawn}",
                                                 retry=(b"dock_fixture_waiting_",)), shotgun=True)
    assert (loadout["guid"], loadout["rounds"]) == (guid, 1), loadout
    record(shared, "b-stock-dock-shotgun-ready", identity, loadout=loadout)
    await witness(shared, "a-stock-dock-shotgun-reloaded", identity, timeout=22)
    inventory = await engine.bridge.capture_guest_inventory(host.control.generation, host.zone_epoch, DOCK, character, pawn)
    weapon = next(row for row in inventory.splitlines() if loadout["guid"].encode("ascii") in row)
    assert b"Ammo_6_4B455DAC4579E0B5AA2B1794FFE3E788=2" in weapon and b"Wep_SawnOff_ShotGun_C" in weapon, weapon
    position = await approach(fixture, "stage", pawn)
    initial = await read_worker(fixture)
    assert initial["alive"], initial
    record(shared, "b-stock-dock-shotgun-position", identity, position=position)

    last = initial
    contacts = []
    for index in range(1, 3):
        fired = await witness(shared, f"a-stock-dock-shotgun-{index}", identity)

        def worker_pellets():
            (visit, _, _), receipts = host.resident_combat.completed.get(character, ((None, None, None), {}))
            if not visit or (visit.epoch, visit.pawn) != (identity["visit"], pawn):
                return None
            for _, reply in receipts.values():
                proof = reply.get(native_resident_combat.ContactInput.result_key)
                if not proof or not proof["contact"].startswith(f"{fired['sequence']}|{loadout['guid']}|#"):
                    continue
                shot, _, impacts = native_resident_combat.parse_body(native_resident_combat.CONTACT, proof["contact"], proof["sequence"])
                if shot == fired["sequence"] and any(impact[1] == WORKER for impact in impacts):
                    return proof
            return None

        contact = await wait_for(worker_pellets, "the guest's Sawed-Off Shotgun pellets on the stock worker", timeout=10)
        assert contact["status"] == "applied", contact
        current = await wait_worker(fixture, lambda row: row["health"] < last["health"] and row["credit"] == "guest",
                                    "host health loss from the guest's shotgun pellets")
        contacts.append(contact)
        dead = not current["alive"]
        if not dead and index == 1:
            position = await approach(fixture, "retreat", pawn, allow_defeated=True)
            if position is None:
                current = await wait_worker(fixture, lambda row: not row["alive"] and row["credit"] == "guest",
                                            "a credited worker defeat while preparing the second shot")
                dead = True
        record(shared, f"b-stock-dock-shotgun-{index}", identity, dead=dead, position=None if dead else position)
        last = current
        if dead:
            break
    assert stock_ragdoll_marker(await wait_worker(fixture, stock_ragdoll_marker, "the host's stock shotgun kill"))
    await witness(shared, "a-stock-dock-shotgun-verified", identity)
    assert checkpoint(engine)["revision"] == revision and fingerprint(engine.profile, engine.session_directory) == before
    record(shared, "b-stock-dock-shotgun-proof", identity, verified=True, contacts=contacts, host_worker=last)


def contact_for(host, identity, pawn, shot, guid, target=WORKER):
    (visit, _, _), receipts = host.resident_combat.completed.get(identity["character"], ((None, None, None), {}))
    if not visit or (visit.session, visit.epoch, visit.area, visit.pawn) != (
            identity["session"], identity["visit"], DOCK, pawn):
        return None
    for _, reply in receipts.values():
        proof = reply.get(native_resident_combat.ContactInput.result_key)
        if proof and proof["contact"].startswith(f"{shot}|{guid}|{target}|"):
            return proof
    return None


def projectile_details(proof, shot, guid):
    contact = native_resident_combat.parse_body(native_resident_combat.CONTACT, proof["contact"], proof["sequence"])
    assert contact[:3] == (shot, guid, WORKER), proof
    bone = contact[5] if len(contact) >= 6 and contact[5] != "-" else None
    if len(contact) != 7:
        return bone, None
    before, after = map(float, contact[6].split(","))
    assert before > 0 >= after and proof["effect"] == "defeated", proof
    return bone, {"before": before, "after": after}


async def read_dock_flight(fixture, shot):
    latest = ""
    try:
        async with asyncio.timeout(5):
            while True:
                latest = (await fixture.action(194, f"flight|{shot}")).decode("utf-8")
                fields = dict(part.split("=", 1) for part in latest.split("|") if "=" in part)
                if latest.startswith("target=") and ("impact" in fields or "|no-contact|" in latest):
                    return {"shot": shot, "flight": latest, "actor": fields.get("impact"),
                            "reportable": fields.get("reportable") == "true"}
                if latest.startswith("dock_fixture_"):
                    raise AssertionError(f"Dock projectile flight read refused for shot {shot}. {latest}")
                await asyncio.sleep(.05)
    except TimeoutError as error:
        raise AssertionError(f"No completed Dock projectile flight read for shot {shot}. Last read {latest!r}") from error


async def read_projectile_health(fixture, shot_index):
    raw = await fixture_reply(fixture, 194, "projectile-health", timeout=3)
    if raw in (b"dock_fixture_projectile_health_unavailable", b"dock_fixture_action_unavailable",
               b"dock_fixture_worker_already_dead"):
        return None
    row = raw.decode("ascii").split("\t")
    assert (len(row) == 7 and row[0:2] == ["stock-dock-projectile-health", str(shot_index)]
            and row[4] in ("0", "1") and row[5] == "die"), row
    before, after = map(float, row[2:4])
    die_health = None if row[6] == "-" else float(row[6])
    assert math.isfinite(before) and math.isfinite(after) and before > after and before > 0, row
    assert die_health is None or math.isfinite(die_health), row
    return {"before": before, "after": after, "alive_after": row[4] == "1", "later_die_health": die_health}


async def prepare_host_reconciliation(fixture, pawn, before, healthy):
    raw = await fixture_reply(fixture, 194, f"reconciliation-health|{pawn}")
    row = raw.decode("ascii").split("\t")
    assert len(row) == 3 and row[0] == "stock-dock-reconciliation-health", ("Dock host health preparation", raw)
    observed_before, observed_healthy = map(float, row[1:])
    assert 0 < observed_before == before < observed_healthy == healthy, (row, before, healthy)
    return {"before": observed_before, "after": observed_healthy}


def reconciliation_witness(prepared_host, prepared_guest, guest_defeat, stock_health, worker, credited):
    if not prepared_host or not prepared_guest or not guest_defeat or not stock_health:
        return False
    return bool(credited and prepared_guest["before"] > prepared_guest["after"] == 1
                and guest_defeat["before"] == prepared_guest["after"] and guest_defeat["after"] <= 0
                and stock_health["before"] == prepared_host["after"] > stock_health["after"] > 0
                and stock_health["alive_after"] is True and stock_health["later_die_health"] == 0
                and worker["alive"] is False and worker["health"] <= 0 and worker["credit"] == "guest")


def host_hurt_cues(host, identity, pawn):
    member = host.native_recipients().get(identity["character"], {})
    game = host.last_game
    if ((host.control.generation, host.zone_epoch, game.get("map"), member.get("pawn"), member.get("connected"))
            != (identity["session"], identity["visit"], DOCK, pawn, True)):
        return []
    frame = native_damage_feedback.frame(game, identity["visit"], pawn)
    return [cue for cue in frame["cues"] if cue[-1] < native_damage_feedback.PSYCHE] if frame else []


async def watch_host_hurt(host, identity, pawn, previous, cues):
    while True:
        for serial, amount, x, y, z, mask in host_hurt_cues(host, identity, pawn):
            if serial not in previous and len(cues) < native_damage_feedback.STATUS_LIMIT:
                cues.setdefault(serial, {"serial": serial, "amount": amount, "direction": [x, y, z], "sound_mask": mask})
        await asyncio.sleep(.05)


def record_hurt(shared, side, identity, result):
    record(shared, f"{side}-stock-dock-hurt", identity, **result)
    record(shared, f"{side}-stock-dock-hurt-outcome", identity, **result)


async def guest_hurt_witness(fixture, client, identity, starting_health, latest, retaliation, previous_hurt):
    scope = (identity["session"], identity["visit"], DOCK, identity["pawn"])
    result = {"verified": False, "retaliation": retaliation, "local_pawn": identity["pawn"],
              "starting_health": starting_health}
    if not retaliation["verified"]:
        return {**result, "error": retaliation["error"]}
    cues = {cue["serial"]: cue for cue in retaliation["cues"]}
    if cues:
        def played():
            if (client.stock_interaction_scope() != scope
                    or client.hurt_playback.scope != (*scope, identity["scope"])):
                return None
            for event in worker_events(client.control):
                if (event.get("event") != "native_guest_hurt_played"
                        or event.get("generation") != client.control.generation):
                    continue
                acknowledged = [(event.get("serial"), event.get("damage", 0.)), *event.get("coalesced", ())]
                for serial, damage in acknowledged:
                    cue = cues.get(serial)
                    if (serial not in previous_hurt and cue
                            and math.isclose(damage, cue["amount"], abs_tol=.02)):
                        return event, cue
            return None

        try:
            result["feedback"], result["matched_host_cue"] = await wait_for(
                played, "guest playback carrying the captured stock retaliation cue", timeout=GUEST_HURT_WAIT)
        except AssertionError:
            expected = ", ".join(f"{serial} ({cue['amount']} damage)" for serial, cue in cues.items())
            result["error"] = f"No scoped guest playback of recorded host hurt cues {expected}"
    else:
        result["error"] = retaliation["error"]

    result["player_health"] = latest["guest_health"]
    if client.stock_interaction_scope() == scope and result["player_health"] >= starting_health:
        try:
            observed = await wait_worker(fixture, lambda row: row["guest_health"] < starting_health,
                                         "the guest's stock retaliation health debit", timeout=1.5)
            result["player_health"] = observed["guest_health"]
        except (AssertionError, RuntimeError, TimeoutError) as error:
            result["local_health_error"] = f"Guest stock health debit was unavailable: {error}"
    if client.stock_interaction_scope() != scope:
        result["local_health_error"] = "The same local guest save did not show the stock retaliation health debit"
    if result.get("local_health_error"):
        result.setdefault("error", result["local_health_error"])
    result["verified"] = "error" not in result
    return result


async def drop_visibility(fixture, actor, visible):
    expected = b"dock_fixture_drop_visible" if visible else b"dock_fixture_drop_absent"
    try:
        async with asyncio.timeout(9):
            while (last := await fixture_reply(fixture, 196, f"read|{actor}")) != expected:
                assert last in {b"dock_fixture_drop_visible", b"dock_fixture_drop_absent"}, last
                await asyncio.sleep(.10)
    except TimeoutError as error:
        raise AssertionError(f"The exact Dock drop visibility did not become {visible}: {actor}") from error


async def guest_worker_pickup(shared, fixture, client, identity):
    announced = await witness(shared, "b-stock-dock-loot", identity, timeout=18)
    assert announced["source"] == WORKER, announced
    drop = announced["drop"]
    item_id = native_world_loot.player_drop_identity(drop["drop_id"])
    projection_seen = False

    def projected():
        nonlocal projection_seen
        row = client.last_game.get(native_world_loot.KEY, {}).get(item_id)
        if (not row or client.stock_interaction_scope() != (identity["session"], identity["visit"], DOCK, identity["pawn"])
                or (row.get("id"), row.get("epoch"), row.get("map"), row.get("pawn"), row.get("class_path"))
                != (item_id, client.world_loot.epoch, DOCK, identity["pawn"], drop["class_path"])):
            return None
        if not projection_seen:
            record(shared, "a-stock-dock-loot-projected", identity, drop=drop, replica=row)
            projection_seen = True
        return row if not row.get("moving") else None

    initial_sequence = client.world_loot.presses.get(item_id, 0)

    def accepted_press():
        sequence = client.world_loot.presses.get(item_id, 0)
        return sequence if sequence > initial_sequence else None

    observed_actors = set()
    retreated_before_publication = False
    for attempt in range(1, 4):
        witness_name = f"a-stock-dock-loot-press-{attempt}"
        item = await wait_for(lambda: accepted_press() or projected(), "the exact worker's settled stock loot replica",
                              timeout=8 if attempt == 1 else 2)
        if isinstance(item, int):
            break
        actor = item["actor"]
        observed_actors.add(actor)
        if attempt == 1:
            await drop_visibility(fixture, actor, True)
            record(shared, "a-stock-dock-loot-ready", identity, drop_id=drop["drop_id"], replica=item, visible=True)
        pressed = await fixture_reply(fixture, 196, f"press|{actor}", retry=(
            b"dock_fixture_drop_focus_unavailable\tstock_placed_waiting_interact\tdoor_fixture_guest_input_not_ready",
            b"dock_fixture_drop_focus_unavailable\tstock_placed_waiting_interact\tdoor_fixture_stock_input_not_ready",
        ), timeout=2)
        if pressed not in (b"stock_interact_pressed", b"stock_interact_pressed_then_retreated", b"dock_fixture_drop_absent"):
            record(shared, witness_name, identity, drop_id=drop["drop_id"], actor=actor, reply=pressed.decode("utf-8"))
            raise AssertionError(pressed)
        try:
            sequence = await wait_for(accepted_press, "the guest worker to accept the native loot press", timeout=1)
        except AssertionError:
            sequence = None
        record(shared, witness_name, identity, drop_id=drop["drop_id"], actor=actor, reply=pressed.decode("utf-8"),
               worker_sequence=sequence, projection_state=client.last_game.get(native_world_loot.KEY, {}).get(item_id),
               projection_error=client.last_game.get(native_world_loot.ERROR_KEY, {}).get(item_id),
               ledger_present=drop["drop_id"] in client.gameplay.get(native_guest_drop_record.STATE, {}))
        # A report accepted by the worker already has an idempotent retry. A refreshed
        # view may use a new actor for the same scoped drop if the earlier press did not reach it.
        if sequence is not None:
            retreated_before_publication = pressed == b"stock_interact_pressed_then_retreated"
            break
    else:
        raise AssertionError(f"The guest worker did not accept the recorded stock presses for {drop['drop_id']}")
    claim = (await witness(shared, "b-stock-dock-loot-claimed", identity, timeout=15))["claim"]
    assert claim["drop_id"] == drop["drop_id"]
    for observed in observed_actors:
        await drop_visibility(fixture, observed, False)
    row = await fixture_reply(fixture, 133, claim["inventory_guid"], retry=(b"stock_reload_fixture_row_missing",))
    assert row.split(b"\t", 3)[:3] == [b"stock-reload-row", claim["inventory_guid"].encode("ascii"),
                                       drop["class_path"].encode("ascii")], row[:300]
    return {"actor": actor, "claimed": claim, "retreated_before_publication": retreated_before_publication}


async def guest_fight_loadout(shared, fixture, identity, label):
    request = await witness(shared, f"b-{label}", identity, timeout=18)
    loadout = request["loadout"]
    guid, rounds = loadout["guid"], loadout["rounds"]
    preparation = "seed-loadout" if loadout["source"] == "seeded" else "match-loadout"
    own = loadout_sample(await fixture_reply(fixture, 193, f"{preparation}|{guid}",
                                             retry=(b"dock_fixture_waiting_loadout_projection",)))
    assert (own["guid"], own["rounds"]) == (guid, rounds), (own, loadout)
    picked = await fixture_reply(fixture, 194, f"equip|{guid}")
    ready_ammo = f"stock-dock-equip-ready\t{guid}\t{rounds}".encode("ascii")
    assert picked in (b"dock_fixture_equip_dispatched", b"dock_fixture_waiting_equipped_ammo", ready_ammo), picked
    confirmed = await fixture_reply(fixture, 194, f"read-equipped|{guid}", retry=(b"dock_fixture_waiting_",))
    assert confirmed == ready_ammo, ("Stock sidearm selection/readback", confirmed)
    return own, picked.decode("ascii")


async def guest_fight(shared, fixture, client, identity, *, seed_baseline=False):
    before = fingerprint(client.bridge.process.profile)
    seeded = None
    if seed_baseline or os.environ.get(PARTY_RECOVERY_FLAG) == "1":
        seeded = await witness(shared, "b-stock-dock-combat-baseline", identity)
        local = await combat_baseline(fixture, identity["pawn"])
        assert local["health"] == seeded["health"], (local, seeded)
        record(shared, "a-stock-dock-combat-baseline", identity, **local)
    own, stock_equip = await guest_fight_loadout(shared, fixture, identity, "stock-dock-loadout")
    guid, rounds = own["guid"], own["rounds"]
    if seeded is not None:
        # An earlier trial's health update can still be in flight when the private
        # baseline is seeded. Observe the new host frame and the local save before approach.
        def host_baseline_received():
            frame = client.gameplay.get(native_guest_ui.HEALTH, {})
            return (frame.get("owner"), frame.get("map"), frame.get("epoch"), frame.get("health")) == (
                identity["character"], DOCK, identity["visit"], seeded["health"])

        await wait_for(host_baseline_received, "the current Dock combat health baseline from the host", timeout=6)
        baseline = await wait_worker(fixture, lambda row: math.isclose(row["guest_health"], seeded["health"], abs_tol=.02),
                                     "the local Dock combat health baseline before approach", timeout=6)
    else:
        baseline = await read_worker(fixture)
    starting_health = baseline["guest_health"]
    record(shared, "a-stock-dock-loadout", identity, loadout=own, stock_equip=stock_equip, starting_health=starting_health)
    ready = await witness(shared, "b-stock-dock-combat-ready", identity, timeout=19)
    assert ready["guid"] == guid
    reconciliation = os.environ.get(RECONCILIATION_FLAG) == "1"
    assert bool(ready.get("reconciliation_requested")) == reconciliation, ready
    position = await guest_position(client, identity, ready["position"])
    first = await wait_worker(fixture, lambda row: row["alive"] and row["mesh_simulating"] is False,
                              "live worker replica with animation-driven mesh")
    previous_hurt = {row["serial"] for row in worker_events(client.control)
                     if row.get("event") == "native_guest_hurt_played"}
    record(shared, "a-stock-dock-combat-loaded", identity, loadout=own, worker=first)

    retreat = None
    last_host = ready
    reconciled = None
    for index in range(1, rounds + 1):
        prepare = reconciliation and index == RECONCILIATION_SHOT
        if prepare:
            assert last_host.get("host_reconciliation"), last_host
        if retreat is not None:
            # The host's teleport returns before the new position reaches the guest.
            position = await guest_position(client, identity, retreat)
        worker_before = await read_worker(fixture)
        fire = "fire-reconciliation" if prepare else "fire"
        raw = await fixture_reply(fixture, 195, f"{fire}|{guid}", retry=(
            b"native_resident_shot_fixture_target_lane_unavailable", b"native_resident_shot_fixture_scope_unavailable",
            b"native_resident_shot_fixture_input_busy",
        ))
        if raw == b"dock_fixture_worker_already_dead":
            diagnostic = {"attempt": index, "reply": raw.decode("ascii"), "host_worker": last_host["worker"],
                          "host_shot": last_host.get("shot"), "host_contact": last_host.get("contact")}
            scope = (identity["session"], identity["visit"], DOCK, identity["pawn"])
            try:
                assert client.stock_interaction_scope() == scope, "Guest left the exact Dock visit before the sample"
                guest_worker = await read_worker(fixture)
                assert client.stock_interaction_scope() == scope, "Guest left the exact Dock visit during the sample"
                diagnostic["guest_worker"] = guest_worker
            except AssertionError as error:
                diagnostic["guest_read_error"] = str(error)
            try:
                assert client.stock_interaction_scope() == scope, "Guest left the exact Dock visit before the replica read"
                replica = await fixture_reply(fixture, 194, "replica", timeout=2)
                assert client.stock_interaction_scope() == scope, "Guest left the exact Dock visit during the replica read"
                fields = replica.decode("ascii").split("\t")
                assert len(fields) == 4 and fields[0] == "stock-dock-replica", replica
                role, remote_role, replicates = map(int, fields[1:])
                assert role in range(4) and remote_role in range(4) and replicates in (0, 1), replica
                diagnostic["guest_replica"] = {"role": role, "remote_role": remote_role, "replicates": bool(replicates)}
            except (AssertionError, ValueError) as error:
                diagnostic["guest_replica_error"] = str(error)
            record(shared, "a-stock-dock-premature-death", identity, **diagnostic)
        row = raw.decode("ascii").split("\t")
        assert len(row) == (6 if prepare else 4) and row[0] == "stock-dock-shot", ("Stock Dock shot", raw)
        _, sequence, mag_before, remaining, *staged = row
        assert (int(mag_before), int(remaining)) == (rounds - index + 1, rounds - index), raw
        sequence = int(sequence)
        shot_row = dict(shot=sequence, remaining=int(remaining), guest_position=position, host_retreat=retreat)
        if prepare:
            health_before, health_after = map(float, staged)
            assert math.isfinite(health_before) and health_before > health_after == 1, raw
            shot_row["guest_reconciliation"] = {"before": health_before, "after": health_after}
        record(shared, f"a-stock-dock-shot-{index}", identity, **shot_row)
        flight = await read_dock_flight(fixture, sequence)
        if flight["actor"] != WORKER:
            worker_after = await read_worker(fixture)
            flight["worker_health"] = [worker_before["health"], worker_after["health"]]
        record(shared, f"a-stock-dock-flight-{index}", identity, **flight)
        last_host = await witness(shared, f"b-stock-dock-shot-{index}", identity, timeout=21)
        assert last_host["shot"] == sequence, last_host
        if last_host.get("missed"):
            assert flight["actor"] != WORKER and not prepare, (flight, last_host)
            retreat = last_host.get("next_position")
            continue
        proof, sample, retreat = last_host["contact"], last_host["worker"], last_host.get("next_position")
        if prepare:
            reconciled = last_host.get("reconciliation")
            assert reconciled and reconciled["verified"] and reconciled["guest"] == shot_row["guest_reconciliation"], last_host
        if proof["effect"] == "defeated":
            break
    else:
        raise AssertionError(f"The pinned stock worker survived the guest's {rounds}-round magazine")

    retaliation = await witness(shared, "b-stock-dock-hurt", identity)
    latest = await read_worker(fixture)
    hurt = await guest_hurt_witness(fixture, client, identity, starting_health, latest, retaliation, previous_hurt)
    record_hurt(shared, "a", identity, hurt)

    report = f"{identity['session']}@{identity['visit']}@{proof['sequence']}@{proof['contact']}"
    replay = await client.gameplay_action(native_resident_combat.CONTACT, proof["operation_id"], report)
    assert replay[native_resident_combat.ContactInput.result_key] == proof, replay
    record(shared, "a-stock-dock-kill-replayed", identity, authoritative_death=sample, receipt=proof)

    # The fixture holds one response. Let the two observations progress independently
    # while keeping each native request and its reply together.
    action_lock = asyncio.Lock()

    async def action(code, argument):
        async with action_lock:
            return await fixture.action(code, argument)

    dock_fixture = SimpleNamespace(action=action)
    ragdoll, loot = await asyncio.gather(
        record_stock_ragdoll(shared, "a", identity, dock_fixture),
        guest_worker_pickup(shared, dock_fixture, client, identity),
        return_exceptions=True,
    )
    if isinstance(ragdoll, BaseException):
        raise ragdoll
    if isinstance(loot, BaseException):
        raise loot
    assert fingerprint(client.bridge.process.profile) == before
    host_ragdoll = await witness(shared, "b-stock-dock-ragdoll", identity)
    marker = matching_ragdoll_marker(host_ragdoll, ragdoll)
    record(shared, "a-stock-dock-combat-proof", identity, verified=marker is not None,
           corpse=ragdoll.get("worker"), corpse_marker=marker, ragdoll=ragdoll,
           hurt=hurt, loot=loot, no_save=True, reconciliation=reconciled)
    if marker is None:
        await witness(shared, "b-stock-dock-combat-proof", identity)
        raise AssertionError(f"The Dock worker did not ragdoll with the same corpse marker: {host_ragdoll!r}, {ragdoll!r}")


async def host_fight_loadout(shared, fixture, identity, pawn, label):
    seed = uuid.uuid4().hex.upper()
    loadout = loadout_sample(await fixture_reply(fixture, 193, f"loadout|{seed}|{pawn}",
                                                retry=(b"dock_fixture_waiting_",)))
    record(shared, f"b-{label}", identity, loadout=loadout)
    guest = await witness(shared, f"a-{label}", identity, timeout=20)
    assert all(guest["loadout"][key] == loadout[key] for key in ("guid", "rounds")), guest
    return loadout


async def host_fight(shared, fixture, engine, host, identity, pawn, checkpoint, *, seed_baseline=False):
    from ._native_stock_zone_travel_fixture import assert_checkpoint_unchanged, stock_damage_rows

    revision = checkpoint(engine)["revision"]
    before = fingerprint(engine.profile, engine.session_directory)
    if seed_baseline or os.environ.get(PARTY_RECOVERY_FLAG) == "1":
        seeded = await combat_baseline(fixture, pawn)
        record(shared, "b-stock-dock-combat-baseline", identity, **seeded)
        guest = await witness(shared, "a-stock-dock-combat-baseline", identity)
        assert guest["health"] == seeded["health"], (guest, seeded)
    character = identity["character"]
    loadout = await host_fight_loadout(shared, fixture, identity, pawn, "stock-dock-loadout")
    guid, rounds = loadout["guid"], loadout["rounds"]
    position = await approach(fixture, "stage", pawn)
    initial = await read_worker(fixture)
    assert (initial["alive"] and initial["health"] > 0 and initial["target"] in ("-", "guest")
            and initial["mesh_simulating"] is False), initial
    prior_cues = {cue[0] for cue in host_hurt_cues(host, identity, pawn)}
    cues, history, hit_bones = {}, [], []
    strike = None
    reconciliation = os.environ.get(RECONCILIATION_FLAG) == "1"
    prepared_host = reconciled = None
    monitor = asyncio.create_task(watch_host_hurt(host, identity, pawn, prior_cues, cues))
    try:
        record(shared, "b-stock-dock-combat-ready", identity, position=position, guid=guid, worker=initial,
               reconciliation_requested=reconciliation)
        await witness(shared, "a-stock-dock-combat-loaded", identity, timeout=20)
        for index in range(1, rounds + 1):
            submitted = await witness(shared, f"a-stock-dock-shot-{index}", identity, timeout=13)
            shot = submitted["shot"]
            flight = await witness(shared, f"a-stock-dock-flight-{index}", identity, timeout=7)
            assert flight["shot"] == shot, flight
            if flight["actor"] != WORKER:
                assert not reconciliation, ("The staged damage comparison requires an exact worker hit", flight)
                local_before, local_after = flight["worker_health"]
                assert local_after >= local_before, ("The guest worker lost health without a matching impact report", flight)
                assert not contact_for(host, identity, pawn, shot, guid), ("Host recorded a worker hit for a different guest impact", flight)
                row = {"shot": shot, "missed": True, "flight": flight,
                       "next_position": await approach(fixture, "retreat", pawn)}
                record(shared, f"b-stock-dock-shot-{index}", identity, **row)
                continue
            assert flight["reportable"], ("The guest's stock worker hit did not qualify for relay", flight)
            try:
                proof = await wait_for(lambda: contact_for(host, identity, pawn, shot, guid),
                                       "the exact guest projectile's delivered worker hit", timeout=7)
            except AssertionError as error:
                raise AssertionError(f"The guest reported a stock worker impact for shot {shot}. Flight {flight!r}") from error
            assert proof["status"] == "applied"
            bone, guest_defeat = projectile_details(proof, shot, guid)
            if bone:
                hit_bones.append(bone)
            defeated = proof["effect"] == "defeated"
            if not history:
                assert not defeated, "The first projectile left no live worker to retaliate"
                current = await wait_worker(fixture, lambda row: row["guest_hits"] > 0
                                            and row["target"] == row["credit"] == "guest"
                                            and row["hit_after"] < row["hit_before"],
                                            "live retaliation from the exact worker against the detached guest",
                                            timeout=9, required=False)
                if current["guest_hits"] and current["target"] == current["credit"] == "guest":
                    strike = [current["hit_before"], current["hit_after"]]
            elif defeated:
                current = await wait_worker(fixture, lambda row: not row["alive"],
                                            "the authoritative stock worker death")
            else:
                current = await read_worker(fixture)
            assert current["host_hits"] == 0 and current["guest_health"] > 0 and current["credit"] == "guest", current
            assert current["health"] < (history[-1]["worker"] if history else initial)["health"], (current, history)
            row = dict(shot=shot, contact=proof, worker=current, flight=flight)
            stock_health = await read_projectile_health(fixture, len(history) + 1)
            if stock_health is not None:
                row["stock_projectile_health"] = stock_health
            needs_stock_die = False
            if guest_defeat is not None:
                assert current["alive"] is False and current["health"] <= 0, (proof, current)
                row["guest_reported_defeat"] = guest_defeat
                if stock_health and stock_health["alive_after"] and stock_health["after"] > 0:
                    needs_stock_die = True
                    row["resolved_after_stock_damage"] = stock_health["later_die_health"] == 0
            if reconciliation and index == RECONCILIATION_SHOT:
                prepared_guest = submitted.get("guest_reconciliation")
                reconciled = {
                    "verified": reconciliation_witness(prepared_host, prepared_guest, guest_defeat, stock_health, current,
                                                       defeated and row.get("resolved_after_stock_damage") is True),
                    "host": prepared_host, "guest": prepared_guest, "shot": shot,
                }
                row["reconciliation"] = reconciled
            elif not defeated:
                row["next_position"] = await approach(fixture, "retreat", pawn)
                if reconciliation:
                    prepared_host = row["host_reconciliation"] = await prepare_host_reconciliation(
                        fixture, pawn, current["health"], initial["health"])
            record(shared, f"b-stock-dock-shot-{index}", identity, **row)
            history.append(row)
            if needs_stock_die:
                assert row["resolved_after_stock_damage"], ("Dock stock Die did not complete after the nonlethal hit", row)
            if reconciled is not None:
                assert reconciled["verified"], ("Dock staged stock projectile did not reconcile guest defeat", row)
            if defeated:
                break
        else:
            raise AssertionError(f"The pinned stock worker survived the guest's {rounds}-round magazine")
    finally:
        monitor.cancel()
        await asyncio.gather(monitor, return_exceptions=True)
        matching_cues = [cue for cue in cues.values()
                         if strike and math.isclose(cue["amount"], strike[0] - strike[1], abs_tol=.02)]
        retaliation = {"verified": bool(matching_cues), "host_guest_pawn": pawn,
                       "cues": sorted(matching_cues, key=lambda cue: cue["serial"]), "stock_health": strike}
        try:
            damage = (await fixture_reply(fixture, 194, "damage-sources", timeout=3)).decode("utf-8").split("\t")
            if len(damage) == 3 and damage[0] == "stock-dock-damage-sources":
                retaliation["damage"] = {"host": stock_damage_rows(damage[1]), "guest": stock_damage_rows(damage[2])}
        except (AssertionError, RuntimeError, TimeoutError) as error:
            retaliation["damage_read_error"] = str(error)
        if not retaliation["verified"]:
            retaliation["error"] = ("No fresh native host hurt cue for the stock worker strike on the bound guest"
                                    if strike else "The exact worker's stock retaliation did not complete")
        record_hurt(shared, "b", identity, retaliation)
    hurt = await witness(shared, "a-stock-dock-hurt", identity)
    repeated = await witness(shared, "a-stock-dock-kill-replayed", identity, timeout=18)
    assert repeated["receipt"] == proof and repeated["authoritative_death"] == current
    after_replay = await read_worker(fixture)
    assert (after_replay["actor"], after_replay["health"], after_replay["alive"]) == (
        current["actor"], current["health"], False), (current, after_replay)
    ragdoll = await record_stock_ragdoll(shared, "b", identity, fixture)

    def born_here():
        for row in worker_events(host.control):
            if (row.get("event") == "native_resident_inventory_drop_published" and row.get("map") == DOCK
                    and row.get("actor") in after_replay["drops"]):
                evidence = host.party.get(native_guest_drop_record.STATE, {}).get(row["drop_id"], {})
                if evidence.get("enemy") is True and evidence.get("claim_id") is None:
                    return row
        return None

    drop = await wait_for(born_here, "the killed worker's exact stock loot adoption", timeout=12)
    await drop_visibility(fixture, drop["actor"], True)
    record(shared, "b-stock-dock-loot", identity, source=WORKER, drop=drop)
    claim = await wait_for(lambda: next((row for row in worker_events(host.control)
                                         if row.get("event") == "native_resident_inventory_drop_claimed"
                                         and row.get("drop_id") == drop["drop_id"]), None),
                           "the guest's stock pickup of the exact worker loot", timeout=14)
    assert (claim["claimed_by"], claim["guid"], claim["class_path"]) == (character, drop["guid"], drop["class_path"])
    assert drop["drop_id"] not in host.party.get(native_guest_drop_record.STATE, {})
    await drop_visibility(fixture, drop["actor"], False)
    payload = await engine.bridge.capture_guest_inventory(identity["session"], identity["visit"], DOCK, character, pawn)
    grant = [parts for row in payload.splitlines() if (parts := row.split(b"\t", 5))[:2] == [b"item", b"backpack"]
             and parts[3] == claim["inventory_guid"].encode("ascii")]
    assert len(grant) == 1 and grant[0][4] == claim["class_path"].encode("ascii"), grant
    record(shared, "b-stock-dock-loot-claimed", identity, claim=claim)
    guest = await witness(shared, "a-stock-dock-combat-proof", identity, timeout=15)
    assert guest["loot"]["claimed"] == claim
    assert not reconciliation or reconciled and reconciled["verified"] and guest.get("reconciliation") == reconciled, guest
    assert_checkpoint_unchanged(engine, checkpoint, revision, before)
    marker = matching_ragdoll_marker(ragdoll, guest["ragdoll"])
    verified = bool(hit_bones) and marker is not None and guest.get("corpse_marker") == marker
    record(shared, "b-stock-dock-combat-proof", identity, verified=verified, worker=WORKER, shots=history,
           hit_bones=hit_bones, hurt=hurt, corpse=ragdoll.get("worker", after_replay), corpse_marker=marker, ragdoll=ragdoll,
           replay=repeated, loot={"source": WORKER, "birth": drop, "claim": claim},
           host_pid=engine.pid, host_guest_pawn=pawn, loadout=loadout, checkpoint_unchanged=True,
           reconciliation=reconciled)
    assert hit_bones, "The stock worker combat check did not exercise a reported skeletal hit"
    assert verified, (ragdoll, guest["ragdoll"])


async def machine_guest_shot(shared, fixture, identity, prefix, staged, defeat=False):
    verb = "machine-fire-defeat" if defeat else "machine-fire"
    raw = await fixture_reply(fixture, 194, f'{verb}|{staged["key"]}|{staged["guid"]}', retry=(
        b"dock_machine_fixture_waiting_replica", b"native_resident_shot_fixture_input_busy",
        b"native_resident_shot_fixture_target_lane_unavailable"), timeout=10)
    fields = raw.decode("ascii").split("\t")
    assert len(fields) == 5 and fields[0] == "stock-dock-machine-fired", raw
    _, shot, before, after, actor = fields
    assert int(before) == int(after) + 1, raw
    flight = await read_dock_flight(fixture, int(shot))
    assert flight["actor"] == actor and flight["reportable"], flight
    record(shared, f"a-{prefix}-flight", identity, actor=actor, flight=flight, ammo=[int(before), int(after)])
    return int(shot)


async def machine_health(fixture, verb="machine-health"):
    tag, health, alive = (await fixture_reply(fixture, 194, verb)).decode("ascii").split("\t")
    assert tag == "stock-dock-machine-health" and alive in ("true", "false"), (tag, health, alive)
    return float(health), alive == "true"


async def guest_machine_combat(shared, fixture, client, identity, garage=False, defeat=False):
    loadout, stock_equip = await guest_fight_loadout(shared, fixture, identity, "stock-dock-machine-loadout")
    record(shared, "a-stock-dock-machine-loadout", identity, loadout=loadout, stock_equip=stock_equip)
    for kind in ("drone", "turret"):
        prefix = f"stock-dock-{kind}"
        staged = await witness(shared, f"b-{prefix}-staged", identity, timeout=14)
        relay = client.guest_personal_actions
        send = relay._send
        target = f'npc:{int(staged["key"][-4:], 16)}'
        ready_file = "b-stock-dock-projectile-blocked.json"

        async def hold_contact(worker, report):
            fields = report.body.split("|", 3)
            if (worker is client and isinstance(report, native_resident_combat.ContactInput)
                    and fields[1:3] == [staged["guid"], target]):
                try:
                    await message(shared / ready_file, lambda panel: (
                        panel.get("session"), panel.get("visit"), panel.get("shot")) == (
                        identity["session"], identity["visit"], int(fields[0])), timeout=6)
                except (AssertionError, TimeoutError):
                    # A fixture error must release the gameplay queue for the next check.
                    pass
            return await send(worker, report)

        if defeat:
            ready_file = f"b-{prefix}-defeat-ready.json"
            await witness(shared, f"b-{prefix}-defeat-arm", identity)
            with patch.object(relay, "_send", hold_contact):
                shot = await machine_guest_shot(shared, fixture, identity, f"{prefix}-defeat", staged, defeat=True)
                health, alive = await machine_health(fixture, "machine-guest-health")
                record(shared, f"a-{prefix}-defeat-observed", identity, shot=shot, health=health, alive=alive)
                assert not alive, (kind, health)
                result = await witness(shared, f"b-{prefix}-defeat-verified", identity)
                assert result["verified"] and result["shot"] == shot, result
            continue
        gate = patch.object(relay, "_send", hold_contact) if garage else nullcontext()
        with gate:
            shot = await machine_guest_shot(shared, fixture, identity, prefix, staged)
            result = await witness(shared, f"b-{prefix}-verified", identity)
            assert result["verified"] and result["shot"] == shot, result


async def host_machine_combat(shared, fixture, engine, host, identity, pawn, checkpoint, garage=False, defeat=False):
    from ._native_stock_zone_travel_fixture import assert_checkpoint_unchanged

    revision = checkpoint(engine)["revision"]
    before = fingerprint(engine.profile, engine.session_directory)
    loadout = await host_fight_loadout(shared, fixture, identity, pawn, "stock-dock-machine-loadout")
    guid = loadout["guid"]
    for kind in ("drone", "turret"):
        prefix = f"stock-dock-{kind}"
        blocked = False
        try:
            raw = await fixture_reply(fixture, 194, f"machine-stage|{kind}", retry=(
                b"dock_machine_fixture_waiting_identity",), timeout=10)
            tag, key, baseline = raw.decode("ascii").split("\t")
            assert tag == "stock-dock-machine-staged" and math.isfinite(float(baseline)) and float(baseline) > 0, raw
            record(shared, f"b-{prefix}-staged", identity, key=key, guid=guid, health=float(baseline))
            target = f"npc:{int(key[-4:], 16)}"
            if defeat:
                health, alive = await machine_health(fixture)
                assert alive and health == float(baseline) and health >= 100., (kind, baseline, health)
                record(shared, f"b-{prefix}-defeat-arm", identity, health=health)
                local = await witness(shared, f"a-{prefix}-defeat-observed", identity)
                fatal = await witness(shared, f"a-{prefix}-defeat-flight", identity)
                shot = fatal["flight"]["shot"]
                assert not local["alive"] and local["shot"] == shot, local
                assert not contact_for(host, identity, pawn, shot, guid, target)
                assert await machine_health(fixture) == (health, True)
                record(shared, f"b-{prefix}-defeat-ready", identity, shot=shot)
                receipt = await wait_for(lambda: contact_for(host, identity, pawn, shot, guid, target),
                                         f"the host receipt for the stock {kind} defeat", timeout=7)
                contact = native_resident_combat.parse_body(native_resident_combat.CONTACT,
                                                            receipt["contact"], receipt["sequence"])
                assert contact[:3] == (shot, guid, target) and len(contact) == 7 and receipt["effect"] == "defeated", receipt
                before_defeat, after_defeat = map(float, contact[6].split(","))
                assert before_defeat == 1 and after_defeat <= 0, receipt
                final_health, final_alive = await machine_health(fixture)
                assert math.isfinite(final_health) and final_health <= 0 and not final_alive, (kind, final_health, final_alive)
                assert_checkpoint_unchanged(engine, checkpoint, revision, before)
                record(shared, f"b-{prefix}-defeat-verified", identity, verified=True, shot=shot, receipt=receipt,
                       guest_observation=local, host_health=[health, final_health])
                continue
            fired = await witness(shared, f"a-{prefix}-flight", identity, timeout=16)
            flight = fired["flight"]
            assert flight["actor"] == fired["actor"] and flight["reportable"], fired
            shot = flight["shot"]
            if garage:
                assert contact_for(host, identity, pawn, shot, guid, target) is None
                ray = dict(field.split("=", 1) for field in flight["flight"].split("|") if "=" in field)
                started = await fixture_reply(fixture, 194, f'machine-garage-block|{ray["start"]}|{ray["point"]}')
                assert started == b"stock-dock-garage-contact-blocked", (kind, started)
                blocked = True
                health, alive = await machine_health(fixture)
                assert health == float(baseline) and alive
                record(shared, "b-stock-dock-projectile-blocked", identity, shot=shot, ray=ray, health=health)
            receipt = await wait_for(lambda: contact_for(host, identity, pawn, shot, guid, target),
                                     f"the host receipt for the stock {kind} impact", timeout=7)
            assert receipt["effect"] in ("damaged", "defeated"), receipt
            health, alive = await machine_health(fixture)
            assert health < float(baseline), (receipt, health, baseline)
            assert (not alive) == (receipt["effect"] == "defeated"), (receipt, alive)
            assert_checkpoint_unchanged(engine, checkpoint, revision, before)
            record(shared, f"b-{prefix}-verified", identity, verified=True, shot=shot, contact=receipt,
                   health=[float(baseline), health], ammo=fired["ammo"], garage_blocked=blocked)
        finally:
            if blocked:
                assert await fixture_reply(fixture, 194, "machine-garage-restore") == b"stock-dock-garage-restored"
            assert await fixture_reply(fixture, 194, "machine-clear") == b"stock-dock-machine-cleared"


def actor_scope(row, source, route):
    return (row.get("session"), row.get("character"), row.get("source_visit"), row.get("map")) == (
        source["session"], source["character"], source["visit"], route.destination)


async def guest_leg(shared, fixture, client, identity, route, role_frame, label):
    if os.environ.get(EXIT_WALL_FLAG) == "1":
        outcome = f"a-stock-dock-{label}-exit-wall-outcome"
        try:
            staged = await witness(shared, f"b-stock-dock-{label}-wall-guest-ready", identity, timeout=30)
            assert staged["ready"], staged
            result = await fixture_reply(fixture, 207, identity["pawn"], retry=(
                b"zone_fixture_wall_party_distance_mismatch", b"zone_fixture_exact_live_party_required"))
            assert result == b"stock_wall_blocked_separated_guest", (route, result)
            assert client.stock_interaction_scope() == (
                identity["session"], identity["visit"], route.source, identity["pawn"])
        except (AssertionError, RuntimeError, TimeoutError) as error:
            record(shared, outcome, identity, verified=False, error=repr(error))
        else:
            record(shared, outcome, identity, verified=True)
    notice = await message(shared / f"b-stock-dock-{label}.json",
                           lambda row: actor_scope(row, identity, route), timeout=58)
    if notice.get("skipped"):
        return None
    target = (identity["session"], notice["visit"])

    def arrived():
        frame = client.last_game
        pawn = frame.get("pawns", {}).get("local", {}).get("name")
        if ((client.host_session, client.zone_epoch) == target and notice["visit"] != identity["visit"]
                and client.stock_interaction_scope() == (*target, route.destination, pawn)
                and named_actor(route.destination, pawn, "Player_FP_C") and pawn != identity["pawn"]):
            return frame
        return None

    frame = await wait_for(arrived, f"the guest's independent stock Dock {label} arrival", timeout=38)
    updated = {**identity, "visit": notice["visit"], "map": route.destination, "pawn": frame["pawns"]["local"]["name"],
               "sequence": role_frame(frame, "guest", client.bridge, area=route.destination)}
    record(shared, f"a-stock-dock-{label}", updated, source_visit=identity["visit"])
    return updated


async def host_leg(shared, fixture, engine, host, host_identity, identity, pawn, route, checkpoint, bound, label):
    revision = checkpoint(engine)["revision"]
    driver = host.last_game["native_roster"]["driver"]
    start = host.control.generation, host.zone_epoch
    sweep = os.environ.get(EXIT_WALL_FLAG) == "1"
    record(shared, f"b-stock-dock-{label}-approach-started", identity, destination=route.destination)
    try:
        await stage_exit_approach(fixture, pawn)
    except (AssertionError, RuntimeError, TimeoutError) as error:
        if sweep:
            record(shared, f"b-stock-dock-{label}-wall-guest-ready", identity, ready=False)
        if label == "entry" and (host.control.generation, host.zone_epoch) == start:
            record(shared, f"b-stock-dock-{label}", identity, map=route.destination,
                   source_visit=identity["visit"], skipped=True, error=repr(error))
            return None
        raise
    record(shared, f"b-stock-dock-{label}-approach-ready", identity, destination=route.destination)
    if sweep:
        outcome = f"b-stock-dock-{label}-exit-wall-outcome"
        try:
            await host_exit_wall(shared, fixture, engine, host, identity, pawn, route, checkpoint, revision, label)
        except (AssertionError, RuntimeError, TimeoutError) as error:
            record(shared, outcome, identity, verified=False, error=repr(error))
        else:
            record(shared, outcome, identity, verified=True)
    crossed = await fixture_reply(fixture, 210 if sweep else 192, pawn,
                                  retry=(b"zone_fixture_wall_waiting_for_regroup",))
    assert crossed == b"stock_overlap_entered", (route, crossed)
    record(shared, f"b-stock-dock-{label}-overlap-entered", identity, destination=route.destination)

    def departure():
        return next((row for row in worker_events(host.control) if
                     (row.get("event"), row.get("source"), row.get("destination"), row.get("actor"),
                      row.get("entrance")) == (
                         "native_authored_zone_request", route.source, route.destination, route.actor, route.entrance)
                     and row.get("generation") == start[0] and row.get("result", {}).get("revision", 0) > revision), None)

    event = await wait_for(departure, f"the stock Dock {label} overlap request", timeout=45)
    result = event["result"]
    visit = result["travel_epoch"]
    assert event["kind"] == "overlap" and result["ok"] and result["revision"] > revision and visit != start[1], event
    assert (result["map"], host.control.generation, host.zone_epoch) == (route.destination, start[0], visit), event
    committed = checkpoint(engine)
    assert committed["revision"] >= result["revision"] and committed["world"]["map"] == route.destination
    saved = character_state(committed, identity["character"])["native_guest_save"]
    native_host_save.guest_record(host.native_profile, saved, identity["character"])
    updated = {**identity, "visit": visit, "map": route.destination}
    record(shared, f"b-stock-dock-{label}", updated, source_visit=identity["visit"], checkpoint_revision=committed["revision"])
    remote = await witness(shared, f"a-stock-dock-{label}", updated, timeout=42)

    def rebound():
        frame = host.last_game
        replica = bound()
        readback = frame.get("native_guest_save_member_frames", {}).get(replica, {})
        if ((frame.get("map"), frame.get("save_scope"), host.zone_epoch, frame.get("remote_clients")) ==
                (route.destination, host_identity["scope"], visit, 1) and replica != pawn
                and frame.get("native_roster", {}).get("driver") != driver
                and readback.get("slot") == saved["slot"] and readback.get("state") == "restored"
                and readback.get("pawn") == replica and named_actor(route.destination, replica, "Player_FP_C")):
            return replica
        return None

    new_pawn = await wait_for(rebound, f"the independent host mirror in the Dock {label} visit", timeout=21)
    record(shared, f"b-stock-dock-{label}-bound", remote, host_pid=engine.pid, host_guest_pawn=new_pawn,
           old_driver=driver, new_driver=host.last_game["native_roster"]["driver"],
           checkpoint_revision=committed["revision"])
    return remote, new_pawn


async def stage_exit_approach(fixture, pawn):
    for step in (190, 191):
        staged = await fixture_reply(fixture, step, pawn)
        assert staged == b"stock_approach_positioned", (step, staged)


async def host_exit_wall(shared, fixture, engine, host, identity, pawn, route, checkpoint, revision, label):
    attempt = await fixture_reply(fixture, 206, pawn)
    ready = attempt == b"stock_wall_party_separated"
    record(shared, f"b-stock-dock-{label}-wall-guest-ready", identity, ready=ready)
    try:
        if ready:
            await witness(shared, f"a-stock-dock-{label}-exit-wall-outcome", identity, timeout=20)
        assert ready, (route, attempt)
    finally:
        assert await fixture_reply(fixture, 191, pawn) == b"stock_approach_positioned"

    assert await fixture_reply(fixture, 208, pawn) == b"stock_wall_party_separated"
    try:
        # Let the previous within-range approach expire before testing the blocker.
        await asyncio.sleep(1)
        blocked = await fixture_reply(fixture, 209, pawn)
        assert blocked == b"stock_wall_blocked_separated_host", (route, blocked)
        assert (host.zone_epoch, host.last_game["map"], checkpoint(engine)["revision"]) == (
            identity["visit"], route.source, revision)
    finally:
        assert await fixture_reply(fixture, 190, pawn) == b"stock_approach_positioned"


async def warehouse_debris(shared, fixture, identity, *, host=False):
    async def sample(expected):
        last = b""
        try:
            async with asyncio.timeout(8):
                while True:
                    last = await fixture_reply(fixture, 194, "plank-read", retry=(b"dock_fixture_waiting_plank",))
                    tag, *fields = last.split(b"\t")
                    assert tag == b"stock-dock-plank" and len(fields) == 3, last
                    if tuple(map(int, fields)) == expected:
                        return expected
                    await asyncio.sleep(.1)
        except TimeoutError as error:
            raise AssertionError(f"Warehouse board and scrap wood readback {last!r}, expected {expected!r}") from error

    await sample((1, 0, 0))
    if host:
        await witness(shared, "a-stock-warehouse-debris-ready", identity)
        broken = await fixture_reply(fixture, 194, "plank-break")
        assert broken == b"stock-dock-plank-break", broken
        record(shared, "b-stock-warehouse-debris-broken", identity)
    else:
        record(shared, "a-stock-warehouse-debris-ready", identity)
        await witness(shared, "b-stock-warehouse-debris-broken", identity)
    board, visible, replicated = await sample((0, 2, 2))
    record(shared, f"{'b' if host else 'a'}-stock-warehouse-debris-proof", identity,
           board=bool(board), visible=visible, replicated=replicated)


async def host_warehouse_roster(shared, fixture, engine, worker, identity, checkpoint):
    area, visit = identity["map"], identity["visit"]
    assert area == DOCK and worker.zone_epoch == visit

    def stock_rows():
        rows = worker.last_game.get(native_destructibles.KEY)
        return rows if native_destructibles.valid_roster(rows) and WAREHOUSE_PLANK in rows else None

    stock = await wait_for(stock_rows, "the Warehouse plank in the native host roster", timeout=10)
    # Small maps can have fewer rows than the production sparse threshold.
    # The optional fixture entries represent no actor and never change.
    padding = [f"SFCoopFixturePresent_{index:02d}" for index in range(max(0, 10 - len(stock)))]
    snapshot_for_guest = worker.snapshot_for_guest
    build_delta = gameplay_snapshot._native_roster_delta
    assert build_delta is not None, "The embedded roster encoder did not load"
    native_removal = False

    def observe_delta(before, after, split):
        nonlocal native_removal
        delta = build_delta(before, after, split)
        if delta is not None and delta is not NotImplemented and WAREHOUSE_PLANK in delta[1]:
            native_removal = True
        return delta

    def padded_snapshot(*args, **kwargs):
        reply = snapshot_for_guest(*args, **kwargs)
        if (reply.get("zone"), reply.get("zone_epoch")) == (area, visit):
            roster = reply.get("gameplay", {}).get(native_destructibles.KEY)
            if roster:
                roster["actors"] = sorted([*roster["actors"], *padding])
        return reply

    revision = checkpoint(engine)["revision"]
    counter = "snapshot_roster_deltas_encoded"
    sent = worker.relay.statistics()[counter]
    with (patch.object(worker, "snapshot_for_guest", side_effect=padded_snapshot),
          patch.object(gameplay_snapshot, "_native_roster_delta", observe_delta)):
        record(shared, "b-stock-warehouse-roster-ready", identity, stock_count=len(stock), padding=padding)
        await witness(shared, "a-stock-warehouse-roster-ready", identity)
        await warehouse_debris(shared, fixture, identity, host=True)
        applied = await witness(shared, "a-stock-warehouse-roster-proof", identity, timeout=12)
        assert applied["verified"] and WAREHOUSE_PLANK in applied["patch"]["removed"], applied
    assert native_removal and worker.relay.statistics()[counter] > sent
    assert checkpoint(engine)["revision"] == revision and worker.zone_epoch == visit
    record(shared, "b-stock-warehouse-roster-proof", identity, verified=True, revision=revision,
           encoded=worker.relay.statistics()[counter] - sent, stock_count=len(stock), padding=len(padding),
           native_removal=native_removal)


async def guest_warehouse_roster(shared, fixture, client, identity):
    stage = await witness(shared, "b-stock-warehouse-roster-ready", identity, timeout=14)
    restore = gameplay_snapshot._native_restore_roster
    assert restore is not None, "The embedded roster decoder did not load"
    counter = "snapshot_roster_deltas_decoded"
    decoded = client.transport.statistics()[counter]
    reader = client.gameplay_snapshots
    read = reader.read
    observed = None
    native_removal = False

    def observe_restore(before, changed, removed, split):
        nonlocal native_removal
        rows = restore(before, changed, removed, split)
        if rows is not None and rows is not NotImplemented and WAREHOUSE_PLANK in removed:
            native_removal = True
        return rows

    def read_and_observe(reply, **kwargs):
        nonlocal observed
        result = read(reply, **kwargs)
        patch = reply.get(gameplay_snapshot.DELTA, {}).get(gameplay_snapshot.ROSTER_CHANGES, {}).get(
            native_destructibles.KEY)
        if patch and WAREHOUSE_PLANK in patch["removed"]:
            observed = patch, tuple(result[native_destructibles.KEY]["actors"])
        return result

    def baseline_ready():
        roster = client.gameplay.get(native_destructibles.KEY, {})
        ids = roster.get("actors", ())
        return (reader.roster_updates and roster.get("epoch") == identity["visit"]
                and WAREHOUSE_PLANK in ids and set(stage["padding"]) <= set(ids))

    with (patch.object(reader, "read", side_effect=read_and_observe),
          patch.object(gameplay_snapshot, "_native_restore_roster", observe_restore)):
        await wait_for(baseline_ready, "the admitted guest's Warehouse breakable roster", timeout=10)
        record(shared, "a-stock-warehouse-roster-ready", identity)
        await warehouse_debris(shared, fixture, identity)
        await wait_for(lambda: observed, "the stock plank removal in a received sparse roster", timeout=10)
        patch_rows, actors = observed
        assert WAREHOUSE_PLANK not in actors and set(stage["padding"]) <= set(actors)
        await wait_for(lambda: client.destructible_playback.applied == (
                           client.stock_interaction_scope(), client.last_game.get("save_scope"), actors),
                       "the native game bridge acknowledging the reconstructed roster", timeout=10)
    assert native_removal and client.transport.statistics()[counter] > decoded
    record(shared, "a-stock-warehouse-roster-proof", identity, verified=True,
           decoded=client.transport.statistics()[counter] - decoded, patch=patch_rows,
           stock_count=stage["stock_count"], padding=len(stage["padding"]), native_removal=native_removal)


async def bottle_impact(shared, fixture, identity, kind, *, host=False):
    side = "b" if host else "a"

    async def command(verb):
        return await fixture_reply(fixture, 194, f"bottle-{verb}|{kind}", retry=(b"dock_fixture_waiting_bottle_",))

    async def state():
        raw = await command("read")
        tag, intact, audio, particles, pools = raw.split(b"\t")
        assert tag == b"stock-dock-bottle-state" and intact in {b"true", b"false"}, raw
        return intact == b"true", int(audio), int(particles), int(pools)

    def position(raw):
        tag, *coordinates = raw.split(b"\t")
        assert tag == b"stock-dock-bottle-ready" and len(coordinates) == 3, raw
        return tuple(map(float, coordinates))

    prefix = f"stock-dock-bottle-{kind}"
    if host:
        staged = position(await command("stage"))
        assert await state() == (True, 0, 0, 0)
        record(shared, f"b-{prefix}-staged", identity, position=staged)
        await witness(shared, f"a-{prefix}-intact", identity)
        assert await command("impact") == b"stock-dock-bottle-released"
    else:
        staged = await witness(shared, f"b-{prefix}-staged", identity)
        watched = position(await command("watch"))
        assert math.dist(watched, staged["position"]) <= 25, (watched, staged)
        assert await command("local-break") == b"stock-dock-bottle-guest-intact"
        assert await state() == (True, 0, 0, 0)
        record(shared, f"a-{prefix}-intact", identity)

    rendered = "-nullrhi" not in {arg.casefold() for arg in _current_startup(()).argv[1:]}
    expected = (False, int(not host), int(not host), int(kind == "acid"))
    allow_missing_particles = not host and not rendered

    def settled(observed):
        return observed == expected or (
            allow_missing_particles and observed == (expected[0], expected[1], 0, expected[3]))

    last = None
    try:
        async with asyncio.timeout(7):
            while not settled(last := await state()):
                assert last[1] <= 1 and last[2] <= 1 and last[3] <= 1, last
                await asyncio.sleep(.075)
    except TimeoutError as error:
        raise AssertionError(f"{kind} impact on seat {side}: {last!r}, expected {expected!r}") from error
    await asyncio.sleep(.3)
    final = await state()
    assert settled(final), final
    record(shared, f"{side}-{prefix}-proof", identity, verified=True, audio=final[1], particles=final[2],
           pools=final[3], rendered=rendered)



async def acid_pool_rejoin_state(fixture, point):
    raw = await fixture_reply(fixture, 194, f"acid-read|{point}")
    if raw == b"stock-acid-pool-absent":
        return None
    tag, *flags = raw.split(b"\t")
    assert tag == b"stock-acid-pool" and len(flags) == 5 and set(flags) <= {b"true", b"false"}, raw
    return dict(zip(("extinguished", "damage_active", "hidden", "collision", "sizzle"),
                    (flag == b"true" for flag in flags), strict=True))


async def stage_extinguished_acid(fixture, host):
    assert host.last_game["remote_clients"] == 0
    raw = await fixture_reply(fixture, 194, "acid-stage")
    tag, *fields = raw.decode("ascii").split("\t")
    assert tag == "stock-acid-staged" and len(fields) == 2, raw
    name, point = fields
    assert name.startswith("spawned_AcidPool_BP_C"), raw

    # The host only publishes world rosters while a guest has a game connection.
    # Verify the source phase in the game before allowing the guest to rejoin.
    state = None
    try:
        async with asyncio.timeout(12):
            while not (state := await acid_pool_rejoin_state(fixture, point)) or not state["extinguished"]:
                await asyncio.sleep(.1)
    except TimeoutError as error:
        raise AssertionError(f"The stock host pool stayed out of its extinguished phase: {state!r}") from error
    assert not state["hidden"] and not state["damage_active"], state
    return {"name": name, "point": point, "host_state": state}


async def observe_rejoined_acid(shared, fixture, identity, stage):
    expected = {"extinguished": True, "damage_active": False, "hidden": False,
                "collision": False, "sizzle": False}
    state = None
    try:
        async with asyncio.timeout(15):
            while (state := await acid_pool_rejoin_state(fixture, stage["point"])) != expected:
                if state:
                    assert state["hidden"] and not any(state[key] for key in ("damage_active", "collision", "sizzle")), state
                await asyncio.sleep(.12)
    except TimeoutError as error:
        client = fixture.worker
        roster = client.gameplay.get(native_anomaly_effects.ACID_POOLS)
        raise AssertionError(f"The rejoined guest did not receive visible residue: {state!r}, roster {roster!r}") from error
    record(shared, "a-stock-acid-rejoin-residue", identity, verified=True, state=state, **stage)
    await witness(shared, "b-stock-acid-rejoin-retired", identity, timeout=12)
    async with asyncio.timeout(12):
        while await acid_pool_rejoin_state(fixture, stage["point"]) is not None:
            await asyncio.sleep(.12)
    record(shared, "a-stock-acid-rejoin-retired", identity, verified=True)


def reload_family(family):
    if ammo := ALTERNATE_LAUNCHER_AMMO.get(family):
        weapon = reload_family("grenade-launcher")
        return replace(weapon, magazine=replace(weapon.magazine, ammo=ammo))
    return next(weapon for weapon in FIREARMS if weapon.kind == family)


def reload_family_seed(raw, family):
    fields = raw.decode("ascii").split("\t")
    assert len(fields) == 6 and fields[0] == "stock-dock-reload-family-seeded", raw
    _, weapon_path, ammunition, magazine, reserve, reserve_guid = fields
    if family in UNLISTED_FIREARMS:
        assert weapon_path == UNLISTED_FIREARMS[family] and all(model.path != weapon_path for model in FIREARMS), raw
        assert ammunition in AMMO_BY_PATH and 0 <= int(magazine) < 4096, raw
    else:
        model = reload_family(family)
        assert weapon_path == model.path and ammunition == model.magazine.ammo.item_path, raw
    return {"weapon": weapon_path, "ammunition": ammunition, "magazine": int(magazine), "reserve": int(reserve),
            "reserve_guid": reserve_guid}


async def record_free_launcher_flare(shared, fixture, identity, prefix, side):
    if runtime.read_json(shared / SELECTABLE_SETTINGS).get("launcher_flare_free_motion") is not True:
        return
    samples = []
    started = time.monotonic()
    for delay in (0., 1., 3.):
        await asyncio.sleep(max(0., started + delay - time.monotonic()))
        raw = await fixture_reply(fixture, 194, "payload-phase|flare")
        samples.append({"seconds": time.monotonic() - started, "observed_at": time.monotonic(),
                        "state": flare_phase_sample(raw)})
    record(shared, f"{side}-{prefix}-free-motion", identity, samples=samples)


async def guest_reload_family(shared, fixture, client, identity, family):
    from ._native_stock_zone_travel_fixture import RELOAD_ROUNDS, guest_reload_row

    baseline = fingerprint(client.bridge.process.profile)
    prefix = f"stock-dock-reload-{family}"
    staged = await witness(shared, f"b-{prefix}-seed", identity)
    guid = staged["guid"]

    async def action(verb, *, retry=()):
        return await fixture_reply(fixture, 194, f"reload-family-{verb}|{family}|{guid}", retry=retry)

    expected = reload_family_seed(await action("seed"), family)
    assert expected == staged["source"], (expected, staged)
    assert await action("hold") == b"stock-dock-reload-family-selected"
    gas_reference = None
    try:
        assert await action("read", retry=(b"dock_reload_family_waiting_",)) == (
            f"stock-dock-reload-family-held\t{expected['magazine']}".encode("ascii"))
        intercepted, send = asyncio.Event(), asyncio.Event()
        request = client.transport.request
        held = {}
        since = time.time()

        async def hold(report, *args, **kwargs):
            if (report.get("action") == native_resident_combat.RELOAD and not held
                    and report["target"].split("@", 3)[-1].startswith(f"{guid}|")):
                held.update(report)
                intercepted.set()
                await send.wait()
            return await request(report, *args, **kwargs)

        try:
            with patch.object(client.transport, "request", hold):
                pressed = await action("press", retry=(b"dock_reload_family_waiting_stock_readiness",))
                assert pressed.startswith(b"stock-dock-reload-family-input\t1\t"), pressed
                try:
                    async with asyncio.timeout(9):
                        await intercepted.wait()
                except TimeoutError as error:
                    fallback = next((event.get("native_guest_weapon") for event in worker_events(client.control, since=since)
                                     if event.get("event") == "native_guest_reload_input"
                                     and event.get("native_guest_weapon", {}).get("guid") == guid), None)
                    raise AssertionError(f"{pressed!r} produced no local reload report. Host-backed reload: {fallback!r}") from error
                session, visit, sequence, body = held["target"].split("@", 3)
                assert (session, visit) == (identity["session"], identity["visit"])
                weapon, ammo, before, after, reserve_before, reserve_after, stacks = native_resident_combat.parse_body(
                    native_resident_combat.RELOAD, body, int(sequence))
                capacity = (expected["magazine"] + 1 if family in UNLISTED_FIREARMS
                            else reload_family(family).magazine.capacity)
                assert (weapon, ammo, before, after) == (guid, expected["ammunition"], expected["magazine"], capacity), body
                remaining = expected["reserve"] - (after - before)
                assert reserve_before - reserve_after == after - before
                assert stacks == f"{expected['reserve_guid']},{expected['reserve']},{remaining}", body
                loaded = await guest_reload_row(fixture, guid)
                spare = await guest_reload_row(fixture, expected["reserve_guid"])
                assert (int(RELOAD_ROUNDS.search(loaded[1])[1]), int(RELOAD_ROUNDS.search(spare[1])[1])) == (after, remaining)
                record(shared, f"a-{prefix}-local", identity, magazine=after, reserve=remaining, report=body)
                await witness(shared, f"b-{prefix}-before-relay", identity)
        finally:
            send.set()
        reply = await client.gameplay_action(native_resident_combat.RELOAD, held["operation_id"], held["target"])
        result = reply[native_resident_combat.ReloadInput.result_key]
        assert result["reload"] == body and result["sequence"] == int(sequence), result
        record(shared, f"a-{prefix}-applied", identity, receipt=result)
        await witness(shared, f"b-{prefix}-applied", identity)
        async def fire():
            raw = await action("fire", retry=(b"native_resident_shot_fixture_input_busy",))
            tag, sequence, before, after, births = raw.split(b"\t")
            assert tag == b"stock-dock-reload-family-fired" and (int(before), int(after), int(births)) == (
                capacity, capacity - 1, AMMO_BY_PATH[expected["ammunition"]].projectile_count), raw
            record(shared, f"a-{prefix}-fired", identity, sequence=int(sequence), spawned=int(births))
            await witness(shared, f"b-{prefix}-fired", identity)
            return int(sequence)

        if family == "grenade-launcher-buckshot" or family in UNLISTED_FIREARMS:
            await fire()
        if family == "grenade-launcher-gas":
            report_ready, release = asyncio.Event(), asyncio.Event()

            async def hold_prop(report, *args, **kwargs):
                if report.get("action") == native_resident_combat.CONTACT:
                    parts = report["target"].split("@", 3)[-1].split("|", 3)
                    if parts[1:3] == [guid, "!prop"]:
                        report_ready.set()
                        await release.wait()
                return await request(report, *args, **kwargs)

            try:
                with patch.object(client.transport, "request", hold_prop):
                    await fire()
                    async with asyncio.timeout(8):
                        await report_ready.wait()
                    seen = await fixture_reply(fixture, 194, "payload-local|gas")
                    assert seen == b"stock-dock-payload-local", seen
                    record(shared, f"a-{prefix}-predicted-payload", identity)
                    await witness(shared, f"b-{prefix}-payload-absent", identity)
            finally:
                release.set()
        if cue_kind := SCRIPTED_BLASTS.get(family):
            impact_received, release_impact = asyncio.Event(), asyncio.Event()
            captured = {}

            async def hold_detonation(report, *args, **kwargs):
                if report.get("action") == native_resident_combat.CONTACT:
                    _, _, sequence, body = report["target"].split("@", 3)
                    if body.split("|")[1:3] == [guid, "!blast"]:
                        if not captured:
                            captured.update(body=body, sequence=int(sequence))
                            impact_received.set()
                        await release_impact.wait()
                return await request(report, *args, **kwargs)

            try:
                with patch.object(client.transport, "request", hold_detonation):
                    shot = await fire()
                    async with asyncio.timeout(8):
                        await impact_received.wait()
                    observed = native_resident_combat.parse_body(native_resident_combat.CONTACT,
                        captured["body"], captured["sequence"])
                    assert observed[:5] == (shot, guid, "!blast", 0, cue_kind), observed
                    record(shared, f"a-{prefix}-impact", identity, point=observed[5])
                    await witness(shared, f"b-{prefix}-targets", identity)
            finally:
                release_impact.set()
            detonation = await witness(shared, f"b-{prefix}-detonated", identity)
            target = f"{identity['session']}@{identity['visit']}@{detonation['receipt']['sequence']}@{detonation['receipt']['contact']}"
            replay = await client.gameplay_action(native_resident_combat.CONTACT,
                detonation["receipt"]["operation_id"], target)
            assert replay[native_resident_combat.ContactInput.result_key] == detonation["receipt"], replay
            projected = client.gameplay.get(native_anomaly_effects.KEY, {}).get("cues", ())
            assert all(row[0] != detonation["cue"][0] for row in projected), projected
            record(shared, f"a-{prefix}-detonated", identity, receipt=detonation["receipt"], replay=True)
        if kind := PERSISTENT_PAYLOADS.get(family):
            adopted = await witness(shared, f"b-{prefix}-adopted-payload", identity)
            receipt, reference = adopted["receipt"], adopted["reference"]
            raw = await fixture_reply(fixture, 194, f"payload-handoff|{kind}|{reference}",
                                      retry=(b"dock_payload_fixture_waiting_",))
            assert raw.startswith(f"stock-dock-payload\t{kind}\t{reference}\t".encode("ascii")), raw
            target = f"{identity['session']}@{identity['visit']}@{receipt['sequence']}@{receipt['contact']}"
            replay = await client.gameplay_action(native_resident_combat.CONTACT, receipt["operation_id"], target)
            assert replay[native_resident_combat.ContactInput.result_key] == receipt, replay
            record(shared, f"a-{prefix}-payload-handoff", identity, reference=reference, replay=True)
            if kind == "gas":
                await wait_gas_phase(fixture, b"active", 12)
                gas_reference = reference
            else:
                await record_free_launcher_flare(shared, fixture, identity, prefix, "a")
                await witness(shared, f"b-{prefix}-payload-retired", identity, timeout=18)
                gone = await fixture_reply(fixture, 194, f"payload-gone|{kind}",
                                           retry=(b"dock_payload_fixture_waiting_retirement",))
                assert gone == b"stock-dock-payload-gone", gone
    finally:
        retry_restore = (b"dock_reload_family_waiting_restore",)
        assert await action("restore", retry=retry_restore) == b"stock-dock-reload-family-selected"
        assert await action("sidearm", retry=retry_restore) == b"stock-dock-reload-family-restored"
        assert await action("clear", retry=(b"dock_reload_family_waiting_previous_slot",)) == b"stock-dock-reload-family-cleared"
        record(shared, f"a-{prefix}-restored", identity)
        await witness(shared, f"b-{prefix}-cleared", identity)
    if gas_reference:
        await wait_gas_phase(fixture, b"inactive", 105)
        await wait_gas_phase(fixture, b"retired", 20)
        record(shared, f"a-{prefix}-cloud-retired", identity, reference=gas_reference)
        await witness(shared, f"b-{prefix}-payload-retired", identity, timeout=18)
        gone = await fixture_reply(fixture, 194, "payload-gone|gas", retry=(b"dock_payload_fixture_waiting_retirement",))
        assert gone == b"stock-dock-payload-gone", gone
    assert fingerprint(client.bridge.process.profile) == baseline


async def wait_gas_phase(fixture, phase, timeout):
    expected = b"stock-dock-gas-" + phase
    other = tuple(b"stock-dock-gas-" + value for value in (b"active", b"inactive", b"retired") if value != phase)
    actual = await fixture_reply(fixture, 194, "payload-phase|gas",
                                 retry=(*other, b"dock_payload_fixture_waiting_child"), timeout=timeout)
    assert actual == expected, actual


async def check_gas_damage(shared, fixture, engine, worker, identity, prefix, reference, pawn):
    scope = worker.last_game["save_scope"]

    async def rule(enabled):
        result = await engine.bridge.command("native-resident-host-friendly-fire", scope, "1" if enabled else "0")
        action = "enabled" if enabled else "disabled"
        assert result.get("ack", {}).get("message") == f"native_friendly_fire_{action}", result.get("ack")

    async def vitals():
        row = await fixture_reply(fixture, 194, "payload-vitals|gas")
        tag, health, regen, hits = row.split(b"\t")
        assert tag == b"stock-dock-gas-vitals", row
        return float(health), float(regen), hits

    anchor = await fixture_reply(fixture, 194, f"payload-gas-anchor|gas|{reference}")
    tag, point = anchor.decode("ascii").split("\t")
    assert tag == "stock-dock-gas-anchor", anchor
    source = ("DealDamage|" + pawn.split(" ", 1)[1] + "|").encode()
    exposed = False
    staged = False
    try:
        await rule(False)
        exposure = await fixture_reply(fixture, 194, f"payload-expose|gas|{reference}")
        exposed = exposure == b"stock-dock-gas-exposed"
        assert exposed, exposure
        before = await vitals()
        await asyncio.sleep(3.2)
        protected = await vitals()
        # Nearby NPCs can still hit the host during the protection window.
        # Qualify the disabled trial by this cloud and its resolved shooter.
        assert source not in protected[2] and b"PoisonGass_Sphere_BP_C" not in protected[2], protected
        await rule(True)

        async with asyncio.timeout(8):
            while True:
                damaged_player = await vitals()
                if source in damaged_player[2]:
                    break
                await asyncio.sleep(.15)
        record(shared, f"b-{prefix}-cloud-player-damage", identity,
               before=before[:2], protected=protected[:2], damaged=damaged_player[:2],
               protected_hits=protected[2].decode("utf-8"),
               hits=damaged_player[2].decode("utf-8"))
        restored = await fixture_reply(fixture, 194, "payload-restore|gas")
        assert restored == b"stock-dock-gas-restored", restored
        exposed = False
        stage = await fixture_reply(fixture, 194, f"blast-stage-gas|{point}|{pawn}")
        staged = stage == b"stock-dock-blast-staged"
        assert staged, stage
        initial = await fixture_reply(fixture, 194, "blast-ready",
                                      retry=(b"dock_blast_fixture_waiting_prop_rest", b"dock_blast_fixture_npc_not_healthy"))
        tag, npc_before = initial.split(b"\t")
        assert tag == b"stock-dock-blast-ready" and float(npc_before) > 0, initial
        entered = await fixture_reply(fixture, 194, f"blast-enter-gas|{point}")
        assert entered == b"stock-dock-gas-worker-entered", entered
        sample = {}
        try:
            async with asyncio.timeout(8):
                while True:
                    raw = await fixture_reply(fixture, 194, f"payload-gas-worker|gas|{reference}")
                    tag, health, alive, credit, overlap, distance, attacker = raw.decode("utf-8").split("\t")
                    assert tag == "stock-dock-gas-worker", raw
                    sample = {"npc_before": float(npc_before), "npc_health": float(health), "npc_alive": alive == "true",
                              "npc_credit": credit == "true", "overlap": overlap, "distance_cm": float(distance),
                              "last_damaged_by": attacker}
                    if sample["npc_credit"] and sample["npc_health"] < sample["npc_before"]:
                        return sample
                    await asyncio.sleep(.25)
        except TimeoutError as error:
            raise AssertionError(f"The stock gas damage did not reach the expected worker outcome: {sample}") from error
    finally:
        try:
            if exposed:
                restored = await fixture_reply(fixture, 194, "payload-restore|gas")
                assert restored == b"stock-dock-gas-restored", restored
        finally:
            await rule(False)
            if staged:
                assert await fixture_reply(fixture, 194, "blast-clear") == b"stock-dock-blast-cleared"


async def host_reload_family(shared, fixture, engine, worker, identity, pawn, checkpoint, family):
    before = fingerprint(engine.profile, engine.session_directory)
    revision = checkpoint(engine)["revision"]
    prefix = f"stock-dock-reload-{family}"
    guid = uuid.uuid4().hex.upper()

    async def action(verb, *, retry=()):
        return await fixture_reply(fixture, 194, f"reload-family-{verb}|{family}|{guid}|{pawn}", retry=retry)

    cleared_rows = False

    async def clear_rows():
        nonlocal cleared_rows
        if cleared_rows:
            return
        await witness(shared, f"a-{prefix}-restored", identity, timeout=18)
        assert await action("clear", retry=(b"dock_reload_family_waiting_previous_slot",)) == b"stock-dock-reload-family-cleared"
        cleared_rows = True
        record(shared, f"b-{prefix}-cleared", identity)

    async def blast(verb, argument="", *, retry=()):
        return await fixture_reply(fixture, 194, verb + ("|" + argument if argument else ""), retry=retry)

    async def read_blast_targets():
        row = await blast("blast-result")
        tag, health, alive, cause, speed, displacement = row.split(b"\t")
        assert tag == b"stock-dock-blast-result", row
        return {"health": float(health), "alive": int(alive), "credited": int(cause),
                "speed": float(speed), "displacement": float(displacement)}

    expected = reload_family_seed(await action("seed"), family)
    record(shared, f"b-{prefix}-seed", identity, guid=guid, source=expected)

    async def rounds():
        raw = await action("state")
        tag, magazine, reserve = raw.split(b"\t")
        assert tag == b"stock-dock-reload-family-state", raw
        return int(magazine), int(reserve)

    try:
        predicted = await witness(shared, f"a-{prefix}-local", identity, timeout=17)
        assert await rounds() == (expected["magazine"], expected["reserve"])
        record(shared, f"b-{prefix}-before-relay", identity)
        receipt = await witness(shared, f"a-{prefix}-applied", identity)
        assert receipt["receipt"]["reload"] == predicted["report"]
        assert await rounds() == (predicted["magazine"], predicted["reserve"])
        record(shared, f"b-{prefix}-applied", identity, before=expected, after=predicted)
        if family.startswith("grenade-launcher") or family in UNLISTED_FIREARMS:
            fired = await witness(shared, f"a-{prefix}-fired", identity)
            loaded = predicted["magazine"]

            def settled_shot():
                (visit, _, _), replies = worker.resident_combat.completed.get(identity["character"], ((None, None, None), {}))
                if not visit or (visit.epoch, visit.pawn) != (identity["visit"], pawn):
                    return None
                for _, reply in replies.values():
                    shot = reply.get(native_resident_combat.ShotInput.result_key, {})
                    if shot.get("shot") == f"{guid}|{loaded}|{loaded - 1}" and shot.get("sequence") == fired["sequence"]:
                        return shot
                return None

            shot = await wait_for(settled_shot, f"{family} stock shot receipt", timeout=8)
            assert await rounds() == (loaded - 1, predicted["reserve"])
            record(shared, f"b-{prefix}-fired", identity, receipt=shot, spawned=fired["spawned"])
            if cue_kind := SCRIPTED_BLASTS.get(family):
                impact = await witness(shared, f"a-{prefix}-impact", identity)
                point = ",".join(f"{axis:.4f}" for axis in impact["point"])
                only_fire = family == "grenade-launcher-flare"
                stage = await blast("blast-stage-close" if only_fire else "blast-stage", f"{point}|{pawn}")
                assert stage == b"stock-dock-blast-staged", stage
                ready = await blast("blast-ready", retry=(b"dock_blast_fixture_waiting_prop_rest",))
                assert ready.startswith(b"stock-dock-blast-ready\t"), ready
                tag, health = ready.split(b"\t")
                assert tag == b"stock-dock-blast-ready", ready
                before_health = float(health)
                ready_targets = await read_blast_targets()
                assert ready_targets["health"] == before_health and ready_targets["alive"], ready_targets
                record(shared, f"b-{prefix}-targets", identity, before=ready_targets)

                def settled_detonation():
                    (visit, _, _), replies = worker.resident_combat.completed.get(identity["character"], ((None, None, None), {}))
                    if not visit or (visit.epoch, visit.pawn) != (identity["visit"], pawn):
                        return None
                    for _, reply in replies.values():
                        impact = reply.get(native_resident_combat.ContactInput.result_key, {})
                        if (impact.get("effect") == "detonated"
                                and impact.get("contact", "").startswith(f"{fired['sequence']}|{guid}|!blast|0|{cue_kind}|")):
                            return impact
                    return None

                receipt = await wait_for(settled_detonation, f"{family} stock impact receipt", timeout=8)
                payload = native_resident_combat.parse_body(native_resident_combat.CONTACT,
                    receipt["contact"], receipt["sequence"])

                def stock_cue():
                    origins = worker.last_game.get(native_anomaly_effects.CUE_ORIGINS, {})
                    return next((row for row in worker.last_game.get(native_anomaly_effects.KEY, ())
                                 if row[1] == payload[4] and origins.get(row[0]) == pawn
                                 and math.dist(row[2], payload[5]) < .005), None)

                cue = await wait_for(stock_cue, f"{family} stock impact cue", timeout=4)
                after_targets = await read_blast_targets()
                assert after_targets["health"] < before_health and after_targets["credited"], (ready_targets, after_targets)
                if only_fire:
                    # Stock radial force uses twice OverPressure radius. Flare
                    # ignition only authors fire radius and leaves the prop alone.
                    assert payload[8][10] == 0 and after_targets["displacement"] < 1, after_targets
                else:
                    assert after_targets["speed"] >= 10 or after_targets["displacement"] >= 10, after_targets
                record(shared, f"b-{prefix}-detonated", identity, receipt=receipt, cue=cue,
                       before=ready_targets, after=after_targets)
                await witness(shared, f"a-{prefix}-detonated", identity)
                replayed = await read_blast_targets()
                assert replayed["health"] == after_targets["health"], (after_targets, replayed)
                record(shared, f"b-{prefix}-replayed", identity, targets=replayed)
            if kind := PERSISTENT_PAYLOADS.get(family):
                if kind == "gas":
                    await witness(shared, f"a-{prefix}-predicted-payload", identity)
                    absent = await fixture_reply(fixture, 194, "payload-absent|gas")
                    assert absent == b"stock-dock-payload-absent", absent
                    record(shared, f"b-{prefix}-payload-absent", identity)

                def settled_prop():
                    (visit, _, _), replies = worker.resident_combat.completed.get(identity["character"], ((None, None, None), {}))
                    if not visit or (visit.epoch, visit.pawn) != (identity["visit"], pawn):
                        return None
                    expected = f"{fired['sequence']}|{guid}|!prop|0|0|"
                    return next((event for _, reply in replies.values()
                                 if (event := reply.get(native_resident_combat.ContactInput.result_key, {}))
                                 and event.get("contact", "").startswith(expected)), None)

                receipt = await wait_for(settled_prop, f"{family} persistent prop receipt", timeout=8)
                reference = int(receipt["effect"].removeprefix("prop:"))
                record(shared, f"b-{prefix}-adopted-payload", identity, reference=reference, receipt=receipt)
                try:
                    handoff = await witness(shared, f"a-{prefix}-payload-handoff", identity)
                    assert handoff["reference"] == reference and handoff["replay"], handoff
                    if kind == "gas":
                        await clear_rows()
                        await wait_gas_phase(fixture, b"active", 12)
                        damage_error = None
                        try:
                            outcome = await check_gas_damage(shared, fixture, engine, worker, identity, prefix,
                                                             reference, pawn)
                            record(shared, f"b-{prefix}-cloud-damage", identity, **outcome)
                        except (AssertionError, TimeoutError, ValueError) as error:
                            damage_error = error
                            record(shared, f"b-{prefix}-cloud-damage-failure", identity, error=repr(error))
                        await wait_gas_phase(fixture, b"inactive", 104)
                        await wait_gas_phase(fixture, b"retired", 20)
                        await witness(shared, f"a-{prefix}-cloud-retired", identity, timeout=10)
                        record(shared, f"b-{prefix}-cloud-retired", identity, reference=reference)
                        if damage_error:
                            raise damage_error
                    else:
                        await record_free_launcher_flare(shared, fixture, identity, prefix, "b")
                        if runtime.read_json(shared / SELECTABLE_SETTINGS).get("launcher_flare_free_motion") is True:
                            await witness(shared, f"a-{prefix}-free-motion", identity)
                finally:
                    cleared = await fixture_reply(fixture, 194, f"payload-clear-adopted|{kind}|{reference}")
                    assert cleared == b"stock-dock-payload-cleared", cleared
                    record(shared, f"b-{prefix}-payload-retired", identity)
    except (AssertionError, ValueError, OSError) as error:
        record(shared, f"b-{prefix}-failure", identity, error=repr(error))
        raise
    finally:
        if family in SCRIPTED_BLASTS:
            assert await blast("blast-clear") == b"stock-dock-blast-cleared"
        # The guest restores the held slot even when the blast check fails.
        # Wait for that before clearing the host's detached fixture rows.
        await clear_rows()
    assert checkpoint(engine)["revision"] == revision and fingerprint(engine.profile, engine.session_directory) == before
    assert worker.zone_epoch == identity["visit"]


async def combat_baseline(fixture, pawn):
    raw = await fixture_reply(fixture, 194, f"combat-baseline|{pawn}")
    fields = raw.split(b"\t")
    assert len(fields) == 3 and fields[0] == b"stock-dock-combat-baseline", raw
    before, health = map(float, fields[1:])
    assert 0 < before and 120 <= health <= 5000, raw
    return {"before": before, "health": health}


def flare_phase_sample(raw):
    if raw == b"stock-dock-payload-gone":
        return None
    fields = raw.split(b"\t")
    assert len(fields) == 7 and fields[0] == b"stock-dock-flare-phase" and fields[-1] in (b"true", b"false"), raw
    lights = tuple(map(float, fields[1:3]))
    position = tuple(map(float, fields[3:6]))
    assert all(math.isfinite(level) and level >= 0 for level in lights), lights
    assert all(map(math.isfinite, position)), raw
    return {"lights": lights, "position": position, "grounded": fields[-1] == b"true"}


async def observe_launcher_flare_lifetime(action, shared, identity, side, *, prefix="stock-dock-launcher-flare"):
    async def phase():
        return flare_phase_sample(await action("phase"))

    initial = await phase()
    assert initial and max(initial["lights"]) > 0, initial
    async with asyncio.timeout(3):
        while not initial["grounded"]:
            await asyncio.sleep(.05)
            initial = await phase()
            assert initial is not None, "Flare disappeared before receiving stock landing state"
    started = time.monotonic()
    record(shared, f"{side}-{prefix}-burning", identity, **initial)
    peaks, last_seen, fade_seconds, gone = initial["lights"], {"seconds": 0., **initial}, None, False
    while (elapsed := time.monotonic() - started) < 217:
        sample = await phase()
        if sample is None:
            gone = True
            break
        assert sample["grounded"], sample
        last_seen = {"seconds": elapsed, **sample}
        lights = sample["lights"]
        peaks = tuple(max(peak, level) for peak, level in zip(peaks, lights, strict=True))
        if fade_seconds is None and all(level <= .95 * peak for level, peak in zip(lights, peaks, strict=True)):
            fade_seconds = elapsed
            record(shared, f"{side}-{prefix}-fading", identity, **last_seen)
        # Sample the early part for premature retirement, then sample more
        # often around stock's 180 game-second fade.
        await asyncio.sleep(2 if elapsed < 145 else .15)
    record(shared, f"{side}-{prefix}-expired", identity,
           seconds=time.monotonic() - started, observed_at=time.monotonic(),
           fade_seen=fade_seconds is not None, last_seen=last_seen, gone=gone)
    peer = "a" if side == "b" else "b"
    await witness(shared, f"{peer}-{prefix}-expired", identity,
                  timeout=max(12, 225 - (time.monotonic() - started)))
    assert gone and fade_seconds is not None, ("Incomplete stock flare fade", last_seen, fade_seconds)


async def read_launcher_payload(fixture, kind):
    raw = await fixture_reply(fixture, 194, f"payload-read|{kind}", retry=(b"dock_payload_fixture_waiting_",))
    tag, expected, reference, *position = raw.split(b"\t")
    assert (tag, expected) == (b"stock-dock-payload", kind.encode("ascii")) and len(position) == 3, raw
    return {"reference": int(reference), "position": tuple(map(float, position))}


async def stage_launcher_gas(fixture):
    raw = await fixture_reply(fixture, 194, "payload-launch|gas")
    assert raw == b"stock-dock-payload-launched", raw
    await wait_gas_phase(fixture, b"active", 12)


async def clear_spent_launcher_gas(fixture):
    cleared = await fixture_reply(fixture, 194, "payload-clear|gas")
    assert cleared == b"stock-dock-payload-cleared", cleared


async def verify_spent_launcher_gas(fixture, host):
    guest = await read_launcher_payload(fixture, "gas")
    assert 0 < guest["reference"] <= 65535 and math.dist(guest["position"], host["position"]) < 200, (guest, host)
    await wait_gas_phase(fixture, b"retired", 3)
    return guest


async def stage_active_launcher_effects(fixture):
    await stage_launcher_gas(fixture)
    raw = await fixture_reply(fixture, 194, "payload-launch|flare")
    assert raw == b"stock-dock-payload-launched", raw
    raw = await fixture_reply(fixture, 194, "payload-rest|flare",
                              retry=(b"dock_payload_fixture_waiting_flare_contact",))
    assert raw == b"stock-dock-flare-resting", raw


async def clear_active_launcher_effects(fixture):
    for kind in ("flare", "gas"):
        raw = await fixture_reply(fixture, 194, f"payload-clear|{kind}")
        assert raw == b"stock-dock-payload-cleared", raw


async def observe_active_launcher_effects(shared, fixture, identity, *, host=False):
    side = "b" if host else "a"
    prefix = "stock-rejoin-launcher"
    await wait_gas_phase(fixture, b"active", 6)
    gas = await read_launcher_payload(fixture, "gas")
    flare = await read_launcher_payload(fixture, "flare")
    record(shared, f"{side}-{prefix}-active", identity, observed_at=time.monotonic(), gas=gas, flare=flare)
    if not host:
        before = await witness(shared, f"b-{prefix}-active", identity)
        for kind, local in (("gas", gas), ("flare", flare)):
            assert local["reference"] > 0 and math.dist(before[kind]["position"], local["position"]) < 200, (before, local)
        assert gas["reference"] != flare["reference"]

    # The private bridge exposes one reply slot per game process.
    probe = asyncio.Lock()

    async def action(verb, kind):
        async with probe:
            return await fixture_reply(fixture, 194, f"payload-{verb}|{kind}")

    async def finish_gas():
        inactive_at = None
        async with asyncio.timeout(105):
            while (raw := await action("phase", "gas")) != b"stock-dock-gas-retired":
                if raw == b"stock-dock-gas-inactive":
                    if inactive_at is None:
                        inactive_at = time.monotonic()
                else:
                    assert raw == b"stock-dock-gas-active" and inactive_at is None, raw
                await asyncio.sleep(.1)
        retired_at = time.monotonic()
        async with probe:
            spent = await read_launcher_payload(fixture, "gas")
        record(shared, f"{side}-{prefix}-gas-retired", identity,
               inactive_at=inactive_at, retired_at=retired_at, **spent)
        assert spent["reference"] == gas["reference"], (gas, spent)
        assert inactive_at is not None and retired_at - inactive_at > 1, (inactive_at, retired_at)

    async def flare_action(verb):
        return await action(verb, "flare")

    checks = await asyncio.gather(
        finish_gas(), observe_launcher_flare_lifetime(flare_action, shared, identity, side, prefix=f"{prefix}-flare"),
        return_exceptions=True,
    )
    errors = [check for check in checks if isinstance(check, Exception)]
    if errors:
        raise ExceptionGroup("Launcher rejoin checks did not complete", errors)


async def launcher_payload(shared, fixture, identity, kind, *, host=False, observe_lifetime=False):
    prefix = f"stock-dock-launcher-payload-{kind}"

    async def action(verb, **kwargs):
        return await fixture_reply(fixture, 194, f"payload-{verb}|{kind}", **kwargs)

    if host:
        assert await action("launch") == b"stock-dock-payload-launched"
        try:
            if observe_lifetime:
                resting = await action("rest", retry=(b"dock_payload_fixture_waiting_flare_contact",))
                assert resting == b"stock-dock-flare-resting", resting
            first = await read_launcher_payload(fixture, kind)
            record(shared, f"b-{prefix}-published", identity, **first)
            replica = await witness(shared, f"a-{prefix}-replica", identity)
            last = await read_launcher_payload(fixture, kind)
            assert min(math.dist(replica["position"], pose["position"]) for pose in (first, last)) < 200, (replica, first, last)
            if observe_lifetime:
                await observe_launcher_flare_lifetime(action, shared, identity, "b")
        finally:
            assert await action("clear") == b"stock-dock-payload-cleared"
            record(shared, f"b-{prefix}-cleared", identity)
        await witness(shared, f"a-{prefix}-retired", identity)
    else:
        await witness(shared, f"b-{prefix}-published", identity)
        remote = await read_launcher_payload(fixture, kind)
        assert 0 < remote["reference"] <= 65535, remote
        record(shared, f"a-{prefix}-replica", identity, **remote)
        if observe_lifetime:
            await observe_launcher_flare_lifetime(action, shared, identity, "a")
        await witness(shared, f"b-{prefix}-cleared", identity)
        assert await action("gone", retry=(b"dock_payload_fixture_waiting_retirement",)) == b"stock-dock-payload-gone"
        record(shared, f"a-{prefix}-retired", identity)


async def guest(shared, fixture, client, identity, role_frame):
    from ._native_stock_party_proof_fixture import verify_standing_guest

    current = await guest_leg(shared, fixture, client, identity, ROUTES[0], role_frame, "entry")
    if current is None:
        record(shared, "a-stock-dock-combat-outcome", identity, verified=False, reason="entry-approach")
        return identity
    if os.environ.get(POWER_FLAG) == "1":
        from ._native_stock_zone_travel_fixture import prove_guest_power

        await run_optional(shared, current, "a", warehouse_switch(shared, fixture, current, host=False),
                           name="warehouse-circuit", area=DOCK, timeout=35)
        await run_optional(shared, current, "a", prove_guest_power(
            shared, fixture, client, current, label="warehouse-radio"), name="warehouse-radio", area=DOCK, timeout=38)
    if os.environ.get(DEBRIS_FLAG) == "1":
        await run_optional(shared, current, "a", guest_warehouse_roster(shared, fixture, client, current),
                           name="warehouse-debris", area=DOCK, timeout=40)
        for kind in ("booze", "acid"):
            await run_optional(shared, current, "a", bottle_impact(shared, fixture, current, kind),
                               name=f"bottle-{kind}", area=DOCK, timeout=27)
    if os.environ.get(FLARE_FLAG) == "1":
        await run_optional(shared, current, "a", guest_flare(shared, fixture, client, current),
                           name="dock-flare", area=DOCK, timeout=45)
    if runtime.read_json(shared / SELECTABLE_SETTINGS).get("launcher_throwable_blasts") is True:
        for kind in ("grenadehe", "flashbang", "grenadeauthored"):
            await run_optional(shared, current, "a", dock_throwable_blast(
                shared, fixture, current, kind, client=client),
                name=f"dock-throwable-{kind}", area=DOCK, timeout=25)
    shotgun = os.environ.get(SHOTGUN_FLAG) == "1"
    settings = runtime.read_json(shared / SELECTABLE_SETTINGS)
    machine_defeat = settings.get("stock_machine_defeat") is True
    if settings.get("stock_machine_combat") is True and not machine_defeat:
        await run_optional(shared, current, "a", guest_machine_combat(shared, fixture, client, current,
                           garage=settings.get("stock_machine_garage") is True),
                           name="dock-machine-combat", area=DOCK, timeout=65)
    launcher_checks = not shotgun and os.environ.get(RELOAD_FLAG) == "1"
    if launcher_checks:
        if os.environ.get(PARTY_RECOVERY_FLAG) == "1":
            await verify_standing_guest(shared, fixture, current, "dock-reload")
        for family in RELOAD_FAMILIES:
            await run_optional(shared, current, "a", guest_reload_family(shared, fixture, client, current, family),
                               name=f"dock-reload-{family}", area=DOCK, timeout=145 if family == "grenade-launcher-gas" else 40)
        natural_flare = runtime.read_json(shared / SELECTABLE_SETTINGS).get("launcher_flare_lifetime") is True
        for kind in ("flare", "gas"):
            observe = natural_flare and kind == "flare"
            await run_optional(shared, current, "a", launcher_payload(shared, fixture, current, kind, observe_lifetime=observe),
                               name=f"dock-launcher-payload-{kind}", area=DOCK, timeout=232 if observe else 32)
    async def encounter(fight_visit):
        if launcher_checks and os.environ.get(PARTY_RECOVERY_FLAG) == "1":
            await verify_standing_guest(shared, fixture, fight_visit, "dock-encounter")
        fight = (guest_shotgun(shared, fixture, client, fight_visit) if shotgun else
                 guest_fight(shared, fixture, client, fight_visit, seed_baseline=launcher_checks))
        await run_optional(shared, fight_visit, "a", fight,
                           name="dock-shotgun" if shotgun else "dock-combat", area=DOCK, timeout=FIGHT_TIMEOUT)
        if settings.get("stock_machine_combat") is True and machine_defeat:
            await run_optional(shared, fight_visit, "a", guest_machine_combat(shared, fixture, client, fight_visit, defeat=True),
                               name="dock-machine-combat", area=DOCK, timeout=65)

    if not launcher_checks:
        await encounter(current)
    if settings.get("stock_wallet_debt") is True:
        await run_optional(shared, current, "a", dock_wallet_debt(shared, fixture, current, client=client),
                           name="dock-wallet-debt", area=DOCK, timeout=33)
    if settings.get("equipped_guest_grenades") is True:
        for kind in ("flashbang", "grenadehe"):
            await run_optional(shared, current, "a", guest_equipped_grenade(shared, fixture, client, current, kind),
                               name=f"dock-equipped-{kind}", area=DOCK, timeout=29)
    returned = await guest_leg(shared, fixture, client, current, ROUTES[1], role_frame, "return")
    if os.environ.get(DEBRIS_FLAG) == "1":
        def current_roster():
            confirmed = client.gameplay_snapshots._confirmed
            return (confirmed is not None and confirmed.scope[:2] == (returned["visit"], OBSERVATORY)
                    and client.gameplay.get(native_destructibles.KEY, {}).get("map") in (None, OBSERVATORY))

        await wait_for(current_roster, "a fresh snapshot baseline after the Dock roster's visit", timeout=12)
        record(shared, "a-stock-warehouse-roster-new-visit", returned, verified=True, previous_visit=current["visit"])
    if os.environ.get(PARTY_RECOVERY_FLAG) == "1":
        await verify_standing_guest(shared, fixture, returned, "dock-return")
    if os.environ.get(RELOAD_FLAG) == "1" or settings.get("stock_dock_repeat_travel") is True:
        entered = await guest_leg(shared, fixture, client, returned, ROUTES[0], role_frame, "repeat-entry")
        assert entered is not None
        if launcher_checks:
            # Start the worker fight in a fresh visit after the launcher checks.
            await encounter(entered)
        returned = await guest_leg(shared, fixture, client, entered, ROUTES[1], role_frame, "repeat-return")
        assert returned is not None
    return returned


async def host(shared, fixture, engine, worker, host_identity, identity, pawn, checkpoint, bound):
    from ._native_stock_party_proof_fixture import prepare_standing_guest

    arrived = await host_leg(shared, fixture, engine, worker, host_identity, identity, pawn, ROUTES[0],
                             checkpoint, bound, "entry")
    if arrived is None:
        record(shared, "b-stock-dock-combat-outcome", identity, verified=False, reason="entry-approach")
        return pawn
    current, current_pawn = arrived
    if os.environ.get(POWER_FLAG) == "1":
        from ._native_stock_zone_travel_fixture import prove_host_power

        await run_optional(shared, current, "b", warehouse_switch(shared, fixture, current, host=True),
                           name="warehouse-circuit", area=DOCK, timeout=35)
        await run_optional(shared, current, "b", prove_host_power(
            shared, fixture, engine, worker, current, checkpoint, label="warehouse-radio", actor=WAREHOUSE_RADIO),
            name="warehouse-radio", area=DOCK, timeout=38)
    if os.environ.get(DEBRIS_FLAG) == "1":
        await run_optional(shared, current, "b", host_warehouse_roster(shared, fixture, engine, worker, current, checkpoint),
                           name="warehouse-debris", area=DOCK, timeout=40)
        for kind in ("booze", "acid"):
            await run_optional(shared, current, "b", bottle_impact(shared, fixture, current, kind, host=True),
                               name=f"bottle-{kind}", area=DOCK, timeout=27)
    if os.environ.get(FLARE_FLAG) == "1":
        await run_optional(shared, current, "b", host_flare(shared, fixture, engine, worker, current, current_pawn, checkpoint),
                           name="dock-flare", area=DOCK, timeout=45)
    if runtime.read_json(shared / SELECTABLE_SETTINGS).get("launcher_throwable_blasts") is True:
        for kind in ("grenadehe", "flashbang", "grenadeauthored"):
            await run_optional(shared, current, "b", dock_throwable_blast(shared, fixture, current, kind),
                               name=f"dock-throwable-{kind}", area=DOCK, timeout=25)
    shotgun = os.environ.get(SHOTGUN_FLAG) == "1"
    settings = runtime.read_json(shared / SELECTABLE_SETTINGS)
    machine_defeat = settings.get("stock_machine_defeat") is True
    if settings.get("stock_machine_combat") is True and not machine_defeat:
        await run_optional(shared, current, "b", host_machine_combat(shared, fixture, engine, worker, current,
                           current_pawn, checkpoint, garage=settings.get("stock_machine_garage") is True),
                           name="dock-machine-combat", area=DOCK, timeout=65)
    launcher_checks = not shotgun and os.environ.get(RELOAD_FLAG) == "1"
    if launcher_checks:
        # Stage the party outside the encounter before waiting for reload animations.
        await stage_exit_approach(fixture, current_pawn)
        if os.environ.get(PARTY_RECOVERY_FLAG) == "1":
            await prepare_standing_guest(shared, fixture, worker, current, current["character"],
                                         current_pawn, "dock-reload")
        for family in RELOAD_FAMILIES:
            await run_optional(shared, current, "b", host_reload_family(shared, fixture, engine, worker,
                                                                       current, current_pawn, checkpoint, family),
                               name=f"dock-reload-{family}", area=DOCK, timeout=145 if family == "grenade-launcher-gas" else 40)
        natural_flare = runtime.read_json(shared / SELECTABLE_SETTINGS).get("launcher_flare_lifetime") is True
        for kind in ("flare", "gas"):
            observe = natural_flare and kind == "flare"
            await run_optional(shared, current, "b", launcher_payload(shared, fixture, current, kind, host=True,
                               observe_lifetime=observe), name=f"dock-launcher-payload-{kind}", area=DOCK,
                               timeout=232 if observe else 32)
    async def encounter(fight_visit, fight_pawn):
        if launcher_checks and os.environ.get(PARTY_RECOVERY_FLAG) == "1":
            await prepare_standing_guest(shared, fixture, worker, fight_visit, fight_visit["character"],
                                         fight_pawn, "dock-encounter")
        fight = (host_shotgun(shared, fixture, engine, worker, fight_visit, fight_pawn, checkpoint) if shotgun else
                 host_fight(shared, fixture, engine, worker, fight_visit, fight_pawn, checkpoint,
                            seed_baseline=launcher_checks))
        await run_optional(shared, fight_visit, "b", fight,
                           name="dock-shotgun" if shotgun else "dock-combat", area=DOCK, timeout=FIGHT_TIMEOUT)
        if settings.get("stock_machine_combat") is True and machine_defeat:
            await run_optional(shared, fight_visit, "b", host_machine_combat(shared, fixture, engine, worker, fight_visit,
                               fight_pawn, checkpoint, defeat=True), name="dock-machine-combat", area=DOCK, timeout=65)

    if not launcher_checks:
        await encounter(current, current_pawn)
    if settings.get("stock_wallet_debt") is True:
        await run_optional(shared, current, "b", dock_wallet_debt(shared, fixture, current,
                           checkpoint=lambda: checkpoint(engine)["revision"]), name="dock-wallet-debt", area=DOCK, timeout=33)
    if settings.get("equipped_guest_grenades") is True:
        await stage_exit_approach(fixture, current_pawn)
        for kind in ("flashbang", "grenadehe"):
            await run_optional(shared, current, "b", host_equipped_grenade(
                shared, fixture, engine, worker, current, current_pawn, checkpoint, kind),
                name=f"dock-equipped-{kind}", area=DOCK, timeout=29)
    returned, returned_pawn = await host_leg(shared, fixture, engine, worker, host_identity, current, current_pawn,
                                             ROUTES[1], checkpoint, bound, "return")
    if os.environ.get(PARTY_RECOVERY_FLAG) == "1":
        await prepare_standing_guest(shared, fixture, worker, returned, returned["character"], returned_pawn, "dock-return")
    if os.environ.get(RELOAD_FLAG) == "1" or settings.get("stock_dock_repeat_travel") is True:
        repeated = await host_leg(shared, fixture, engine, worker, host_identity, returned, returned_pawn,
                                  ROUTES[0], checkpoint, bound, "repeat-entry")
        assert repeated is not None
        entered, entered_pawn = repeated
        if launcher_checks:
            # Start the worker fight in a fresh visit after the launcher checks.
            await encounter(entered, entered_pawn)
        returned, returned_pawn = await host_leg(shared, fixture, engine, worker, host_identity, entered, entered_pawn,
                                                 ROUTES[1], checkpoint, bound, "repeat-return")
    return returned_pawn

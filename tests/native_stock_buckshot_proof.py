"""Verify stock SG-71 A buckshot on an already bound Observatory NPC."""

import asyncio
import math
import time
import uuid

from tools.silverfish import native_resident_combat as combat, runtime
from tools.silverfish.travel import OBSERVATORY

from ._native_resident_host_detached_save_fixture import fingerprint, message, wait_for


FLAG = "SILVERFISH_COOP_NATIVE_STOCK_BUCKSHOT_PROOF"
PROOF = "b-stock-buckshot-proof.json"
SHELLS, PELLETS = 2, 9


def witness(shared, identity, key, name, **fields):
    runtime.write_json(shared / f"{name}.json", {**identity, "key": key, **fields})


async def receive(shared, identity, key, name, *, timeout=7):
    names = ("session", "visit", "scope", "map", "pawn", "character")
    return await message(shared / f"{name}.json", lambda row: row.get("key") == key and all(
        row.get(field) == identity[field] for field in names), timeout=timeout)


def require_prior_shot(shared, identity):
    for seat in ("a", "b"):
        row = runtime.read_json(shared / f"{seat}-stock-npc-ballistic-outcome.json")
        assert row.get("verified") and (row["session"], row["visit"]) == (identity["session"], identity["visit"]), (
            "The exact NPC did not pass the preceding stock projectile check", row)


async def action(fixture, key, verb, guid="", *, host=False, retry=()):
    payload = f"{key}|buckshot-{verb}" + (f"|{guid}" if guid else "")
    try:
        async with asyncio.timeout(2.5):
            while True:
                raw = (await fixture.action(77 if host else 76, payload)).decode("ascii")
                if raw not in retry:
                    return raw
                await asyncio.sleep(.05)
    except TimeoutError as error:
        raise AssertionError(("Stock buckshot fixture action remained pending", verb, retry)) from error


async def magazine(fixture, key, guid, *, host=False):
    raw = await action(fixture, key, "read", guid, host=host, retry=("stock_buckshot_fixture_waiting_held",))
    tag, *values = raw.split("\t")
    assert tag == "stock-buckshot-magazine" and len(values) == 3, raw
    return tuple(map(int, values))


async def select(fixture, key, guid, slot, rounds):
    result = await action(fixture, key, "equip" if slot == 0 else "sidearm", guid)
    assert result in ("stock-buckshot-selection-dispatched", "stock-buckshot-selection-pending"), result
    expected = rounds, slot, rounds if slot == 0 else -1
    async with asyncio.timeout(2.5):
        while (observed := await magazine(fixture, key, guid)) != expected:
            assert observed[0] == rounds, (expected, observed)
            await asyncio.sleep(.05)
    return expected


async def target_health(fixture, key):
    row = (await action(fixture, key, "health", host=True, retry=("stock_buckshot_fixture_target_binding_lost",))).split("\t")
    assert len(row) == 4 and row[0] == "stock-buckshot-health" and all(value in ("0", "1") for value in row[2:]), row
    health = float(row[1])
    assert math.isfinite(health), row
    return health, row[2] == "1", row[3] == "1"


def pellet_effects(receipts, shot, guid, target):
    settled = {}
    valid_ordinals = {f"#{n}" for n in range(PELLETS)}
    for proof in receipts:
        shell, item, *entries = proof["contact"].split("|", 2)
        effect = proof["effect"]
        assert (shell, item) == (str(shot), guid) and len(entries) == 1 and effect.startswith("pellets:"), proof
        impacts = entries[0].split(";")
        effects = effect.removeprefix("pellets:")
        assert len(impacts) == len(effects) and len(impacts) <= PELLETS, proof
        for impact, result in zip(impacts, effects, strict=True):
            ordinal, actor, *_ = impact.split("|")
            assert ordinal in valid_ordinals and ordinal not in settled and result in "dkx", proof
            settled[ordinal] = {"target": actor, "effect": result, "operation": proof["operation_id"]}
    return settled, sum(row["target"] == target and row["effect"] == "d" for row in settled.values())


def stock_receipts(host, identity, pawn, guid, shot):
    visit, history = host.resident_combat.completed.get(identity["character"], (None, {}))
    if visit is None or (visit.session, visit.epoch, visit.area, visit.pawn) != (
            identity["session"], identity["visit"], OBSERVATORY, pawn):
        return None, []
    round_proof = history.get(shot, (None, {}))[1].get(combat.ShotInput.result_key)
    if round_proof is None:
        return None, []
    assert round_proof["shot"] == f"{guid}|2|1" and round_proof["sequence"] == shot, round_proof
    debits = [row for _, result in history.values() if (row := result.get(combat.ShotInput.result_key))
              and row["shot"].startswith(f"{guid}|")]
    assert debits == [round_proof], debits
    prefix = f"{shot}|{guid}|#"
    contacts = [proof for _, result in history.values() if (proof := result.get(combat.ContactInput.result_key))
                and proof["contact"].startswith(prefix)]
    return round_proof, contacts


async def verify_guest(shared, fixture, client, identity, key):
    require_prior_shot(shared, identity)
    before = fingerprint(client.bridge.process.profile)
    setup = await receive(shared, identity, key, "b-stock-buckshot-staged")
    guid = setup["guid"]
    staged = False
    primary = False
    try:
        staged = True
        assert await action(fixture, key, "seed", guid) == "stock-buckshot-seeded"
        primary = True
        await select(fixture, key, guid, 0, SHELLS)
        fired = (await action(fixture, key, "fire", guid)).split("\t")
        assert len(fired) == 5 and fired[0] == "stock-buckshot-fired", fired
        shot, loaded, spent, births = map(int, fired[1:])
        assert shot > 0 and (loaded, spent, births) == (SHELLS, SHELLS - 1, PELLETS), fired
        assert await magazine(fixture, key, guid) == (spent, 0, spent)
        witness(shared, identity, key, "a-stock-buckshot-fired", guid=guid, shot=shot,
                before=loaded, after=spent, projectile_births=births)

        settled = await receive(shared, identity, key, "b-stock-buckshot-contact")
        assert (settled["guid"], settled["shot"]) == (guid, shot), settled
        _, damaging = pellet_effects(settled["contacts"], shot, guid, settled["target"])
        assert damaging >= 2, settled
        replays = []
        for entry in settled["contacts"]:
            requested = f"{identity['session']}@{identity['visit']}@{entry['sequence']}@{entry['contact']}"
            replay = await client.gameplay_action(combat.CONTACT, entry["operation_id"], requested)
            assert replay[combat.ContactInput.result_key] == entry, replay
            replays.append(entry["operation_id"])
        first = await select(fixture, key, guid, 1, spent)
        second = await select(fixture, key, guid, 0, spent)
        third = await select(fixture, key, guid, 1, spent)
        primary = False
        witness(shared, identity, key, "a-stock-buckshot-replayed", guid=guid, shot=shot, replays=replays,
                stored_and_mounted_after_swap=[first, second, third])
        confirmation = await receive(shared, identity, key, "b-stock-buckshot-replay-verified")
        assert (confirmation["guid"], confirmation["shot"]) == (guid, shot), confirmation
    finally:
        if staged:
            if primary:
                rounds, _, _ = await magazine(fixture, key, guid)
                await select(fixture, key, guid, 1, rounds)
            cleared = await action(fixture, key, "clear", guid)
            assert cleared in ("stock-buckshot-cleared", "stock-buckshot-empty"), cleared
            witness(shared, identity, key, "a-stock-buckshot-cleared", guid=guid, result=cleared)
    assert fingerprint(client.bridge.process.profile) == before


async def verify_host(shared, fixture, host, engine, identity, pawn, key, checkpoint):
    require_prior_shot(shared, identity)
    before = fingerprint(engine.profile, engine.session_directory)
    revision = checkpoint(engine)["revision"]
    health_before = await target_health(fixture, key)
    assert health_before[0] > 0 and health_before[1], health_before
    guid = uuid.uuid4().hex.upper()
    target = f"npc:{int(key[-4:], 16)}"
    try:
        assert await action(fixture, key, "seed", f"{guid}|{pawn}", host=True) == "stock-buckshot-seeded"
        witness(shared, identity, key, "b-stock-buckshot-staged", guid=guid)
        fired = await receive(shared, identity, key, "a-stock-buckshot-fired")
        shot = fired["shot"]
        assert (fired["guid"], fired["before"], fired["after"], fired["projectile_births"]) == (guid, 2, 1, 9), fired

        previous, unchanged_since = (), time.monotonic()

        def settled():
            nonlocal previous, unchanged_since
            debit, contacts = stock_receipts(host, identity, pawn, guid, shot)
            ordinals, damaging = pellet_effects(contacts, shot, guid, target)
            signature = tuple(row["operation_id"] for row in contacts)
            now = time.monotonic()
            if signature != previous:
                previous, unchanged_since = signature, now
            if debit and damaging >= 2 and now - unchanged_since >= .20:
                return debit, contacts, ordinals, damaging
            return None

        debit, contacts, ordinals, damaging = await wait_for(settled, "two exact stock buckshot pellet impacts", timeout=4)
        health_after = await target_health(fixture, key)
        assert health_after[0] < health_before[0] and health_after[2], (health_before, health_after, contacts)
        witness(shared, identity, key, "b-stock-buckshot-contact", guid=guid, shot=shot, target=target, contacts=contacts)
        replayed = await receive(shared, identity, key, "a-stock-buckshot-replayed")
        assert replayed["replays"] == [row["operation_id"] for row in contacts], replayed
        assert replayed["stored_and_mounted_after_swap"] == [[1, 1, -1], [1, 0, 1], [1, 1, -1]], replayed
        assert (await magazine(fixture, key, guid, host=True))[0] == 1
        assert await target_health(fixture, key) == health_after and stock_receipts(host, identity, pawn, guid, shot) == (debit, contacts)
        witness(shared, identity, key, "b-stock-buckshot-replay-verified", guid=guid, shot=shot)
        cleanup = await receive(shared, identity, key, "a-stock-buckshot-cleared")
        assert cleanup["guid"] == guid and cleanup["result"] == "stock-buckshot-cleared", cleanup
    finally:
        assert await action(fixture, key, "clear", guid, host=True,
                            retry=("stock_buckshot_fixture_waiting_sidearm",)) in ("stock-buckshot-cleared", "stock-buckshot-empty")
    assert fingerprint(engine.profile, engine.session_directory) == before and checkpoint(engine)["revision"] == revision
    witness(shared, identity, key, PROOF.removesuffix(".json"), verified=True, guid=guid, target=target, shot=shot,
            projectile_births=fired["projectile_births"], magazine_before=2, magazine_after=1, damage_count=damaging,
            health_before=health_before, health_after=health_after, debit=debit, contacts=contacts, ordinals=ordinals,
            pellets_per_report=[len(row["effect"].removeprefix("pellets:")) for row in contacts],
            replayed=replayed, checkpoint_unchanged=True)

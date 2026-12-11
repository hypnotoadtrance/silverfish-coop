"""Verify two stock multi-projectile loads on an already bound Observatory NPC."""

import asyncio
from dataclasses import dataclass
import math
import time
import uuid

from tools.silverfish import native_resident_combat as combat, runtime
from tools.silverfish.travel import OBSERVATORY

from ._native_resident_host_detached_save_fixture import fingerprint, message, wait_for
from ._native_stock_zone_travel_fixture import lose_stock_combat_reply


FLAG = "SILVERFISH_COOP_NATIVE_STOCK_BUCKSHOT_PROOF"
PROOF = "b-stock-buckshot-proof.json"
SHELLS = 2
HYPERBALL_WAITING_HEALTH = "stock_hyperball_target_waiting_health"


@dataclass(frozen=True)
class ShotCase:
    name: str
    projectiles: int
    minimum_damage: int
    allow_defeat: bool = False

    def path(self, seat, stage):
        return f"{seat}-stock-{self.name}-{stage}"


BUCKSHOT = ShotCase("buckshot", 9, 2)
HYPERBALL = ShotCase("hyperball", 3, 1, allow_defeat=True)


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


async def action(fixture, key, case, verb, guid="", *, host=False, retry=()):
    prefix = "buckshot-" if case == BUCKSHOT else "buckshot-hyperball-"
    payload = f"{key}|{prefix}{verb}" + (f"|{guid}" if guid else "")
    last_reply = None
    try:
        async with asyncio.timeout(2.5):
            while True:
                last_reply = (await fixture.action(77 if host else 76, payload)).decode("ascii")
                if last_reply not in retry:
                    return last_reply
                await asyncio.sleep(.05)
    except TimeoutError as error:
        raise AssertionError(("Stock multi-projectile fixture action remained pending", case.name, verb, last_reply)) from error


async def magazine(fixture, key, case, guid, *, host=False):
    raw = await action(fixture, key, case, "read", guid, host=host, retry=("stock_buckshot_fixture_waiting_held",))
    tag, *values = raw.split("\t")
    assert tag == "stock-buckshot-magazine" and len(values) == 3, raw
    return tuple(map(int, values))


async def select(fixture, key, case, guid, slot, rounds):
    result = await action(fixture, key, case, "equip" if slot == 0 else "sidearm", guid)
    assert result in ("stock-buckshot-selection-dispatched", "stock-buckshot-selection-pending"), result
    expected = rounds, slot, rounds if slot == 0 else -1
    async with asyncio.timeout(2.5):
        while (observed := await magazine(fixture, key, case, guid)) != expected:
            assert observed[0] == rounds, (expected, observed)
            await asyncio.sleep(.05)
    return expected


async def target_health(fixture, key, case):
    row = (await action(fixture, key, case, "health", host=True, retry=("stock_buckshot_fixture_target_binding_lost",))).split("\t")
    assert len(row) == 4 and row[0] == "stock-buckshot-health" and all(value in ("0", "1") for value in row[2:]), row
    health = float(row[1])
    assert math.isfinite(health), row
    return health, row[2] == "1", row[3] == "1"


def pellet_effects(receipts, shot, guid, target, case):
    settled = {}
    valid_ordinals = {f"#{n}" for n in range(case.projectiles)}
    for proof in receipts:
        shell, item, *entries = proof["contact"].split("|", 2)
        effect = proof["effect"]
        assert (shell, item) == (str(shot), guid) and len(entries) == 1 and effect.startswith("pellets:"), proof
        impacts = entries[0].split(";")
        effects = effect.removeprefix("pellets:")
        assert len(impacts) == len(effects) and len(impacts) <= case.projectiles, proof
        for impact, result in zip(impacts, effects, strict=True):
            ordinal, actor, *_ = impact.split("|")
            assert ordinal in valid_ordinals and ordinal not in settled and result in "dkx", proof
            settled[ordinal] = {"target": actor, "effect": result, "operation": proof["operation_id"]}
    damage_effects = ("d", "k") if case.allow_defeat else ("d",)
    return settled, sum(row["target"] == target and row["effect"] in damage_effects for row in settled.values())


def stock_receipts(host, identity, pawn, guid, shot):
    (visit, _, _), history = host.resident_combat.completed.get(identity["character"], ((None, None, None), {}))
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


async def verify_guest_case(shared, fixture, client, identity, key, case):
    before = fingerprint(client.bridge.process.profile)
    setup = await receive(shared, identity, key, case.path("b", "staged"))
    guid = setup["guid"]
    staged = False
    primary = False
    try:
        staged = True
        assert await action(fixture, key, case, "seed", guid) == "stock-buckshot-seeded"
        primary = True
        await select(fixture, key, case, guid, 0, SHELLS)
        fired = (await action(fixture, key, case, "fire", guid)).split("\t")
        assert len(fired) == 5 and fired[0] == "stock-buckshot-fired", fired
        shot, loaded, spent, births = map(int, fired[1:])
        assert shot > 0 and (loaded, spent, births) == (SHELLS, SHELLS - 1, case.projectiles), fired
        assert await magazine(fixture, key, case, guid) == (spent, 0, spent)
        witness(shared, identity, key, case.path("a", "fired"), guid=guid, shot=shot,
                before=loaded, after=spent, projectile_births=births)

        settled = await receive(shared, identity, key, case.path("b", "contact"))
        assert (settled["guid"], settled["shot"]) == (guid, shot), settled
        _, damaging = pellet_effects(settled["contacts"], shot, guid, settled["target"], case)
        assert damaging >= case.minimum_damage, settled
        replays = []
        for entry in settled["contacts"]:
            requested = f"{identity['session']}@{identity['visit']}@{entry['sequence']}@{entry['contact']}"
            replay = await client.gameplay_action(combat.CONTACT, entry["operation_id"], requested)
            assert replay[combat.ContactInput.result_key] == entry, replay
            replays.append(entry["operation_id"])
        if case == HYPERBALL:
            # Ordinal 3 is legal on the shared wire and outside this exact three-projectile receipt.
            entry = settled["contacts"][-1]
            shell, item, impacts = entry["contact"].split("|", 2)
            first_impact = impacts.split(";", 1)[0]
            _, _, geometry = first_impact.partition("|")
            outside_real_shot = entry["sequence"] + case.projectiles
            invalid = f"{identity['session']}@{identity['visit']}@{outside_real_shot}@{shell}|{item}|#3|{geometry}"
            try:
                await client.gameplay_action(combat.CONTACT, uuid.uuid4().hex, invalid)
            except ValueError as error:
                assert str(error) == "native_weapon_contact_payload", str(error)
            else:
                raise AssertionError("Host accepted an ordinal outside the stock HyperBall shot")
        first = await select(fixture, key, case, guid, 1, spent)
        second = await select(fixture, key, case, guid, 0, spent)
        third = await select(fixture, key, case, guid, 1, spent)
        primary = False
        witness(shared, identity, key, case.path("a", "replayed"), guid=guid, shot=shot, replays=replays,
                stored_and_mounted_after_swap=[first, second, third],
                refused_out_of_range_ordinal=case == HYPERBALL)
        confirmation = await receive(shared, identity, key, case.path("b", "replay-verified"))
        assert (confirmation["guid"], confirmation["shot"]) == (guid, shot), confirmation
    finally:
        if staged:
            if primary:
                rounds, _, _ = await magazine(fixture, key, case, guid)
                await select(fixture, key, case, guid, 1, rounds)
            cleared = await action(fixture, key, case, "clear", guid)
            assert cleared in ("stock-buckshot-cleared", "stock-buckshot-empty"), cleared
            witness(shared, identity, key, case.path("a", "cleared"), guid=guid, result=cleared)
    assert fingerprint(client.bridge.process.profile) == before


async def verify_host_case(shared, fixture, host, engine, identity, pawn, key, checkpoint, case, *, target_key=None):
    before = fingerprint(engine.profile, engine.session_directory)
    revision = checkpoint(engine)["revision"]
    health_before = await target_health(fixture, key, case)
    assert health_before[0] > 0 and health_before[1], health_before
    guid = uuid.uuid4().hex.upper()
    target = f"npc:{int((target_key or key)[-4:], 16)}"
    try:
        assert await action(fixture, key, case, "seed", f"{guid}|{pawn}", host=True) == "stock-buckshot-seeded"
        with lose_stock_combat_reply(engine.bridge, combat.CONTACT,
                                     lambda body: f"|{guid}|#" in body and ";" in body):
            witness(shared, identity, key, case.path("b", "staged"), guid=guid)
            fired = await receive(shared, identity, key, case.path("a", "fired"))
            shot = fired["shot"]
            assert (fired["guid"], fired["before"], fired["after"], fired["projectile_births"]) == (
                guid, SHELLS, SHELLS - 1, case.projectiles), fired

            previous, unchanged_since = (), time.monotonic()

            def settled():
                nonlocal previous, unchanged_since
                debit, contacts = stock_receipts(host, identity, pawn, guid, shot)
                ordinals, damaging = pellet_effects(contacts, shot, guid, target, case)
                signature = tuple(row["operation_id"] for row in contacts)
                now = time.monotonic()
                if signature != previous:
                    previous, unchanged_since = signature, now
                if debit and damaging >= case.minimum_damage and now - unchanged_since >= .20:
                    return debit, contacts, ordinals, damaging
                return None

            debit, contacts, ordinals, damaging = await wait_for(settled, f"stock {case.name} projectile contact", timeout=4)
        health_after = await target_health(fixture, key, case)
        assert health_after[0] < health_before[0] and health_after[2], (health_before, health_after, contacts)
        witness(shared, identity, key, case.path("b", "contact"), guid=guid, shot=shot, target=target, contacts=contacts)
        replayed = await receive(shared, identity, key, case.path("a", "replayed"))
        assert replayed["replays"] == [row["operation_id"] for row in contacts], replayed
        assert replayed["stored_and_mounted_after_swap"] == [[1, 1, -1], [1, 0, 1], [1, 1, -1]], replayed
        if case == HYPERBALL:
            assert replayed["refused_out_of_range_ordinal"] is True, replayed
        assert (await magazine(fixture, key, case, guid, host=True))[0] == 1
        assert await target_health(fixture, key, case) == health_after and stock_receipts(host, identity, pawn, guid, shot) == (debit, contacts)
        witness(shared, identity, key, case.path("b", "replay-verified"), guid=guid, shot=shot)
        cleanup = await receive(shared, identity, key, case.path("a", "cleared"))
        assert cleanup["guid"] == guid and cleanup["result"] == "stock-buckshot-cleared", cleanup
    finally:
        assert await action(fixture, key, case, "clear", guid, host=True,
                            retry=("stock_buckshot_fixture_waiting_sidearm",)) in ("stock-buckshot-cleared", "stock-buckshot-empty")
    assert fingerprint(engine.profile, engine.session_directory) == before and checkpoint(engine)["revision"] == revision
    return dict(verified=True, guid=guid, target=target, shot=shot, projectile_births=fired["projectile_births"],
                magazine_before=SHELLS, magazine_after=SHELLS - 1, damage_count=damaging,
                health_before=health_before, health_after=health_after, debit=debit, contacts=contacts,
                ordinals=ordinals, pellets_per_report=[len(row["effect"].removeprefix("pellets:")) for row in contacts],
                replayed=replayed, checkpoint_unchanged=True, read_only_recovery=True)


def hyperball_target(raw, original):
    fields = raw.split("\t")
    assert len(fields) == 3 and fields[0] == "stock-hyperball-target", raw
    target_key, health = fields[1], float(fields[2])
    assert (len(target_key) == len(original) and target_key[:-4] == original[:-4] and target_key != original
            and 0 < int(target_key[-4:], 16) <= 0xFFFF and math.isfinite(health) and health > 0), raw
    return target_key, health


async def verify_guest(shared, fixture, client, identity, key):
    require_prior_shot(shared, identity)
    await verify_guest_case(shared, fixture, client, identity, key, BUCKSHOT)
    ready = await receive(shared, identity, key, "b-stock-hyperball-target")
    target_key, health = hyperball_target(await action(fixture, key, HYPERBALL, "target-observe", ready["target_key"],
        retry=("stock_hyperball_target_waiting_replica", "stock_hyperball_target_waiting_marker",
               HYPERBALL_WAITING_HEALTH)), key)
    assert target_key == ready["target_key"], ready
    witness(shared, identity, key, "a-stock-hyperball-target-observed", target_key=target_key, guest_health=health)
    await verify_guest_case(shared, fixture, client, identity, key, HYPERBALL)
    retired = await receive(shared, identity, key, "b-stock-hyperball-target-retired")
    assert retired["target_key"] == target_key, retired
    assert await action(fixture, key, HYPERBALL, "target-observe-retired", target_key,
        retry=("stock_hyperball_target_waiting_retirement",)) == "stock-hyperball-target-retired"
    witness(shared, identity, key, "a-stock-hyperball-target-retired", target_key=target_key)


async def verify_host(shared, fixture, host, engine, identity, pawn, key, checkpoint):
    require_prior_shot(shared, identity)
    buckshot = await verify_host_case(shared, fixture, host, engine, identity, pawn, key, checkpoint, BUCKSHOT)
    target_key = None
    try:
        target_key, host_health = hyperball_target(await action(fixture, key, HYPERBALL, "target-ready", host=True,
            retry=("stock_npc_identity_waiting_marker", "stock_npc_identity_waiting_roster",
                   "stock_hyperball_target_waiting_marker", HYPERBALL_WAITING_HEALTH)), key)
        witness(shared, identity, key, "b-stock-hyperball-target", target_key=target_key, host_health=host_health)
        observed = await receive(shared, identity, key, "a-stock-hyperball-target-observed")
        assert observed["target_key"] == target_key and observed["guest_health"] > 0, observed
        hyperball = await verify_host_case(
            shared, fixture, host, engine, identity, pawn, key, checkpoint, HYPERBALL, target_key=target_key)
    finally:
        assert await action(fixture, key, HYPERBALL, "target-retire", host=True,
            retry=("stock_hyperball_target_waiting_retirement",)) == "stock-hyperball-target-retired"
        if target_key:
            witness(shared, identity, key, "b-stock-hyperball-target-retired", target_key=target_key)
    retired = await receive(shared, identity, key, "a-stock-hyperball-target-retired")
    assert retired["target_key"] == target_key, retired
    hyperball.update(target_key=target_key, initial_host_health=host_health, initial_guest_health=observed["guest_health"],
                     target_retired_on_both=True)
    witness(shared, identity, key, PROOF.removesuffix(".json"), **buckshot, hyperball=hyperball)

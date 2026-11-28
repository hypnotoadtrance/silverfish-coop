"""Verify a resident guest's stock first-open and the shared typed loot outcome."""

import asyncio
from hashlib import sha256
import re

from tools.silverfish import native_crate_outcome, native_loot, native_world_loot, party, runtime
from tools.silverfish.travel import OBSERVATORY

from ._native_resident_host_detached_save_fixture import fingerprint, message, wait_for, worker_events
from ._native_stock_door_live_fixture import PRESSED, RETRY, run_optional as run_stock_optional


FLAG = "SILVERFISH_COOP_NATIVE_STOCK_CRATE_PROOF"
CLAIM_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_CRATE_CLAIM_PROOF"
CRATE = f"LootCrate_Small_BP_C {OBSERVATORY}.Observitory_P:PersistentLevel.LootCrate_Small_BP_C_1"
COMPLETE = "b-stock-crate-proof.json"
CLAIM_COMPLETE = "b-stock-crate-claim-proof.json"


async def wait_message(shared, name, identity, *, timeout=12):
    return await message(shared / name, lambda row: (row.get("session"), row.get("visit"), row.get("map")) == (
        identity["session"], identity["visit"], OBSERVATORY), timeout=timeout)


async def run_optional(shared, identity, side, run, *, name="crate", area=OBSERVATORY):
    if name == "crate-claim":
        try:
            blocked = [seat for seat in ("a", "b") if not (
                await wait_message(shared, f"{seat}-stock-crate-outcome.json", identity))["verified"]]
        except BaseException:
            run.close()
            raise
        if blocked:
            run.close()
            runtime.write_json(shared / f"{side}-stock-crate-claim-outcome.json", {
                **identity, "verified": False, "blocked_by": "stock-crate-first-open", "failed_seats": blocked,
            })
            peer = {"a": "b", "b": "a"}[side]
            await wait_message(shared, f"{peer}-stock-crate-claim-outcome.json", identity)
            return
    await run_stock_optional(shared, identity, side, run, name=name, area=area)


def local_roll(control, operation=None):
    rows = [row for row in worker_events(control) if row.get("event") == "native_loot_locally_rolled"
            and row.get("crate") == CRATE and (operation is None or operation == row.get("operation_id"))]
    assert len(rows) <= 1, rows
    return rows[0] if rows else None


def check_roll(roll, character):
    assert (roll["map"], roll["crate"], roll["opener"]) == (OBSERVATORY, CRATE, character), roll
    assert party.REQUEST_ID.fullmatch(roll["id"]) and isinstance(roll["lucky_looter"], bool)
    assert native_loot.valid_loot_trait_calls(CRATE, roll["trait_calls"]), roll
    assert 0 < len(roll["items"]) <= native_loot.loot_capacity(CRATE), roll
    ids = {row["guid"] for row in roll["items"]}
    assert len(ids) == len(roll["items"]) and all(native_loot.valid_guid(key) for key in ids), roll


async def guest(shared, fixture, client, identity):
    initial = fingerprint(client.bridge.process.profile)
    assert await fixture.action(9) == b"crate\t0\t0"
    assert local_roll(client.control) is None
    runtime.write_json(shared / "a-stock-crate-ready.json", identity)
    for side in (1, 2):
        await wait_message(shared, f"b-stock-crate-stage-{side}.json", identity)
        for _ in range(15):
            pressed = await fixture.action(12)
            if pressed not in RETRY:
                break
            await asyncio.sleep(.1)
        assert pressed == PRESSED or pressed in RETRY, pressed
        runtime.write_json(shared / f"a-stock-crate-press-{side}.json",
                           {**identity, "result": pressed.decode("ascii")})
        if pressed == PRESSED:
            break
    assert pressed == PRESSED, pressed
    rolled = await wait_for(lambda: local_roll(client.control), "the exact stock local crate roll")
    host = await wait_message(shared, "b-stock-crate-adopted.json", identity, timeout=14)
    roll = await wait_for(lambda: client.gameplay.get(native_loot.STATE_KEY, {}).get(CRATE),
                          "the authenticated local crate outcome")
    check_roll(roll, identity["character"])
    assert roll == host["roll"]
    assert (rolled["operation_id"], rolled["item_count"]) == (roll["id"], len(roll["items"])), rolled
    assert rolled["outcome_source"] in {"memory_input", "bridge_command"}, rolled
    assert (await fixture.action(9)).startswith(b"crate\t1\t")
    assert fingerprint(client.bridge.process.profile) == initial
    runtime.write_json(shared / "a-stock-crate-adopted.json", {**identity, "roll": roll, "local_event": rolled})


async def host(shared, fixture, engine, host, identity, character, pawn, checkpoint):
    initial = fingerprint(engine.profile, engine.session_directory)
    revision = checkpoint(engine)["revision"]
    assert await fixture.action(9) == b"crate\t0\t0"
    assert CRATE not in host.party.get(native_loot.STATE_KEY, {})
    await wait_message(shared, "a-stock-crate-ready.json", identity)
    for side, action in ((1, 10), (2, 11)):
        result = await fixture.action(action, pawn)
        assert result == b"stock_crate_approach_positioned", (action, result, pawn)
        runtime.write_json(shared / f"b-stock-crate-stage-{side}.json",
                           {**identity, "action": action, "result": result.decode("ascii")})
        pressed = await wait_message(shared, f"a-stock-crate-press-{side}.json", identity)
        if pressed["result"] == PRESSED.decode():
            break
    assert pressed["result"] == PRESSED.decode(), pressed
    retained = await wait_for(lambda: host.party.get(native_loot.STATE_KEY, {}).get(CRATE),
                              "the authenticated guest crate report")
    roll = native_loot.public_roll(retained)
    check_roll(roll, character)
    receipt, = [row for row in host.party["receipts"][character] if row["id"] == roll["id"]]
    assert receipt["request"][:2] == [native_crate_outcome.REPORT, CRATE], receipt
    request_hash, = receipt["request"][2:]
    assert re.fullmatch("[0-9a-f]{64}", request_hash)
    assert receipt["result"]["native_loot_roll"] == roll
    assert retained["escrow"]["pending"] and retained["escrow"]["map"] == OBSERVATORY
    adopted, = [row for row in worker_events(host.control)
                if row.get("event") == "native_loot_roll_accepted" and row.get("id") == roll["id"]]
    assert adopted["origin"] == "player" and adopted["opener"] == character, adopted
    assert (await fixture.action(9)).startswith(b"crate\t1\t")
    runtime.write_json(shared / "b-stock-crate-adopted.json", {**identity, "roll": roll})
    peer = await wait_message(shared, "a-stock-crate-adopted.json", identity)
    assert peer["roll"] == roll
    assert checkpoint(engine)["revision"] == revision and fingerprint(engine.profile, engine.session_directory) == initial
    runtime.write_json(shared / COMPLETE, {**identity, "pid": engine.pid, "verified": True, "roll": roll,
                                         "accepted": adopted, "local_event": peer["local_event"],
                                         "request_hash": request_hash, "checkpoint_unchanged": True})


def select_claim(roll):
    item = min(roll["items"], key=lambda candidate: candidate["class_path"] in native_loot.CASH_RANGES)
    return item, native_world_loot.crate_identity(roll["id"], item["guid"])


async def guest_claim(shared, fixture, client, identity):
    roll = runtime.read_json(shared / "a-stock-crate-adopted.json")["roll"]
    item, projected = select_claim(roll)
    original = fingerprint(client.bridge.process.profile)
    scope = (identity["session"], identity["visit"], OBSERVATORY, identity["pawn"])
    seat = ("connected", OBSERVATORY, identity["pawn"])

    def current_scope():
        return (client.stock_interaction_scope() == scope and client.last_game.get("save_scope") == identity["scope"]
                and client.world_loot.seat == seat)

    replica = await wait_for(lambda: client.last_game.get(native_world_loot.KEY, {}).get(projected),
                             "the actual guest stock crate item", timeout=12)
    projection_epoch = client.world_loot.epoch
    assert current_scope() and party.REQUEST_ID.fullmatch(projection_epoch or ""), (scope, projection_epoch)
    assert (replica["map"], replica["epoch"], replica["pawn"], replica["class_path"], replica["id"]) == (
        OBSERVATORY, projection_epoch, identity["pawn"], item["class_path"], projected), replica
    pressed = await fixture.action(13, replica["actor"])
    assert pressed == PRESSED, pressed
    applied = await wait_message(shared, "b-stock-crate-claim-accepted.json", identity, timeout=12)
    claim = applied["claim"]
    assert claim["guid"] == item["guid"] and claim["claimed_by"] == identity["character"]

    def retired():
        assert current_scope() and client.world_loot.epoch == projection_epoch, (scope, projection_epoch)
        current = client.gameplay.get(native_loot.STATE_KEY, {}).get(CRATE, {})
        if projected not in client.last_game.get(native_world_loot.KEY, {}) and any(
                row["guid"] == item["guid"] and row.get("claimed_by") == identity["character"]
                for row in current.get("items", ())):
            return True
        return None

    await wait_for(retired, "the claimed stock item retired on the guest", timeout=12)
    evidence = {"projected_actor": replica["actor"], "projection_epoch": projection_epoch, "retired": True}
    if guid := applied.get("inventory_guid"):
        def pickup_event():
            return next((row for row in worker_events(client.control)
                         if row.get("event") == "native_pickup_inventory_applied"
                         and row.get("operation_id") == claim["operation_id"] and row.get("guid") == guid), None)

        event = await wait_for(pickup_event, "the exact typed guest stock pickup result", timeout=8)
        assert event["outcome"] in {"added", "present", "merged"}
        tag, _, text = (await fixture.action(14, guid)).partition(b"\t")
        assert tag == b"inventory" and text.startswith(b"(") and text.endswith(b")"), (tag, text)
        assert sha256(text).hexdigest() == applied["inventory_sha256"]
        evidence.update(inventory_sha256=applied["inventory_sha256"], applied=event)
    assert fingerprint(client.bridge.process.profile) == original
    runtime.write_json(shared / "a-stock-crate-claim-applied.json", {**identity, **evidence})


async def host_claim(shared, fixture, engine, host, identity, character, pawn, checkpoint):
    roll = runtime.read_json(shared / COMPLETE)["roll"]
    item, projected = select_claim(roll)
    original = fingerprint(engine.profile, engine.session_directory)
    initial_revision = checkpoint(engine)["revision"]

    def accepted():
        rows = [row for row in worker_events(host.control) if row.get("event") == "native_loot_claim_accepted"
                and row.get("guid") == item["guid"] and row.get("claimed_by") == character]
        assert len(rows) <= 1, rows
        return rows[0] if rows else None

    claim = await wait_for(accepted, "one authenticated guest stock pickup", timeout=19)
    receipt, = [row for row in host.party["receipts"][character] if row["id"] == claim["operation_id"]]
    assert receipt["result"]["native_loot_crate"] == CRATE and receipt["result"]["native_loot_claim"]["guid"] == item["guid"]
    assert receipt["request"] == [native_loot.CLAIM, item["guid"], CRATE]
    assert any(row["guid"] == item["guid"] and row.get("claimed_by") == character
               for row in host.party[native_loot.STATE_KEY][CRATE]["items"])
    proof = {"claim": claim, "identity": projected}
    if not claim.get("wallet_credit"):
        guid = claim.get("inventory_guid", item["guid"])
        body = await engine.bridge.capture_guest_inventory(host.control.generation, host.zone_epoch, OBSERVATORY,
                                                           character, pawn)
        rows = [line.split(b"\t", 5) for line in body.splitlines() if line.startswith(b"item\tbackpack\t")]
        row, = [row for row in rows if row[3] == guid.encode("ascii") and row[4] == item["class_path"].encode("ascii")]
        proof.update(inventory_guid=guid, inventory_sha256=sha256(row[5]).hexdigest())
    runtime.write_json(shared / "b-stock-crate-claim-accepted.json", {**identity, **proof})
    peer = await wait_message(shared, "a-stock-crate-claim-applied.json", identity, timeout=15)
    assert peer["retired"] and peer.get("inventory_sha256") == proof.get("inventory_sha256")
    assert checkpoint(engine)["revision"] == initial_revision
    assert fingerprint(engine.profile, engine.session_directory) == original
    runtime.write_json(shared / CLAIM_COMPLETE, {**identity, **proof, "guest": peer, "pid": engine.pid,
                                                "checkpoint_unchanged": True, "verified": True})

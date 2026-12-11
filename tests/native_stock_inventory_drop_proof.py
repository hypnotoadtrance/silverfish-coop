"""Verify stock backpack and equipment drops and Nearby reclaim on the same native pair."""

import asyncio
from contextlib import ExitStack, contextmanager
from dataclasses import dataclass
import json
import math
import uuid
from unittest.mock import patch

from tools.silverfish import link, native_guest_drop, native_resident_inventory_drop, native_world_loot, runtime
from tools.silverfish.native_gold import valid_guid
from tools.silverfish.travel import OBSERVATORY

from ._native_resident_host_detached_save_fixture import fingerprint, message, wait_for, worker_events
from ._native_selectable_recovery_fixture import _replace, drop_guest_datagrams
from ._native_stock_door_live_fixture import run_optional


@dataclass(frozen=True)
class DropCase:
    kind: str
    owner: str
    class_path: str
    quantity: int
    rounds: int
    remainder: int = 0
    interrupt_receipt: bool = False
    drawn: bool = False
    retire_original: bool = False
    grip: bool = False
    retire_bound: bool = False

    @property
    def seed_quantity(self):
        return self.rounds + self.remainder

    @property
    def stackable(self):
        return self.kind.startswith("ammo")

    @property
    def claimant(self):
        return "a" if self.owner == "b" else "b"


CASES = (
    DropCase("rifle", "b", "/Game/Classes/Weapons/Wep_Obrez_01.Wep_Obrez_01_C", 1, 4),
    DropCase("ammo", "a", "/Game/Classes/Items/Ammo_Pistol_BP.Ammo_Pistol_BP_C", 9, 9, interrupt_receipt=True),
    DropCase("ammo-large", "b", "/Game/Classes/Items/Ammo_Pistol_BP.Ammo_Pistol_BP_C", 203, 203),
    DropCase("ammo-split-host", "b", "/Game/Classes/Items/Ammo_Pistol_BP.Ammo_Pistol_BP_C", 3, 3, remainder=6),
    DropCase("ammo-split-guest", "a", "/Game/Classes/Items/Ammo_Pistol_BP.Ammo_Pistol_BP_C", 201, 201, remainder=6),
    DropCase("rifle-quick", "a", "/Game/Classes/Weapons/Wep_Obrez_01.Wep_Obrez_01_C", 1, 4),
    DropCase("head", "b", "/Game/Classes/Armor_Items/Helm_FaceMask.Helm_FaceMask_C", 1, 0),
    DropCase("body", "a", "/Game/Classes/Armor_Items/Armor_Contractor.Armor_Contractor_C", 1, 0),
    DropCase("utility", "a", "/Game/Classes/Equipment/Eqp_Flashlight.Eqp_Flashlight_C", 1, 0),
    DropCase("sidearm-held-host", "b", "/Game/Classes/Weapons/Wep_RustyPistol.Wep_RustyPistol_C", 1, 4, drawn=True),
    DropCase("sidearm-held-guest", "a", "/Game/Classes/Weapons/Wep_RustyPistol.Wep_RustyPistol_C", 1, 4, drawn=True),
    DropCase("ammo-retire-host", "b", "/Game/Classes/Items/Ammo_Pistol_BP.Ammo_Pistol_BP_C", 9, 9, retire_original=True),
    DropCase("ammo-retire-guest", "a", "/Game/Classes/Items/Ammo_Pistol_BP.Ammo_Pistol_BP_C", 9, 9, retire_original=True),
    DropCase("ammo-retire-bound", "a", "/Game/Classes/Items/Ammo_Pistol_BP.Ammo_Pistol_BP_C", 9, 9,
             retire_original=True, retire_bound=True),
    DropCase("rifle-grip-host", "b", "/Game/Classes/Weapons/Wep_Obrez_01.Wep_Obrez_01_C", 1, 4, grip=True),
    DropCase("rifle-grip-guest", "a", "/Game/Classes/Weapons/Wep_Obrez_01.Wep_Obrez_01_C", 1, 4, grip=True),
)
PUBLISHED = "native_resident_inventory_drop_published"
CLAIMED = "native_resident_inventory_drop_claimed"


class NearbyFloorActorMissing(AssertionError):
    pass


def _write(shared, identity, case, stage, **fields):
    runtime.write_json(shared / f"stock-inventory-drop-{case.kind}-{stage}.json", {**identity, **fields})


async def _read(shared, identity, case, stage):
    return await message(shared / f"stock-inventory-drop-{case.kind}-{stage}.json",
                         lambda row: all(row.get(key) == identity[key] for key in
                                         ("session", "visit", "map", "character", "scope", "pawn")),
                         timeout=46 if case.interrupt_receipt else 14)


async def _action(fixture, number, argument, tag, *, timeout=7, reapproach=False):
    clock = asyncio.get_running_loop().time
    started = clock()
    deadline = started + timeout
    while True:
        raw = await fixture.action(number, argument)
        fields = raw.decode("utf-8").split("\t")
        if fields[0] == tag:
            return fields[1:]
        assert raw.startswith(b"stock_drop_waiting_") or raw == b"zone_fixture_pause_lease_unavailable", raw
        now = clock()
        if (reapproach and fields[0] == "stock_drop_waiting_nearby_floor_actor"
                and now - started >= .65):
            raise NearbyFloorActorMissing(raw)
        if now >= deadline:
            raise AssertionError(f"Stock drop action {number} stalled at {raw!r}")
        await asyncio.sleep(.075)


async def _inventory(fixture, case, owner="local", *, seed=None):
    raw = await _action(fixture, 115 if seed is None else 114,
                        f"{case.kind}|{owner}" if seed is None else f"{case.kind}|{seed}|{owner}", "stock-drop-backpack")
    assert len(raw) == 1, raw
    rows = {}
    if raw[0] != "-":
        for item in raw[0].split(","):
            guid, rounds = item.split(":")
            assert valid_guid(guid) and guid not in rows and rounds.isdigit(), raw
            rows[guid] = int(rounds)
    return rows


async def _menu(fixture, verb):
    assert await _action(fixture, 116, verb, "stock-drop-menu") == [verb]


def _position(fields):
    assert len(fields) == 3, fields
    result = list(map(float, fields))
    assert all(math.isfinite(value) for value in result), fields
    return result


async def _world(fixture, actor):
    view = await _action(fixture, 118, f"world|{actor}", "stock-drop-world")
    if view == ["absent"]:
        return None
    assert view[0] == "visible", view
    return _position(view[1:])


async def _projected(worker, identity, case, drop_id, *, actor=None):
    expected = native_world_loot.player_drop_identity(drop_id)

    def projection():
        game = worker.last_game
        area = game.get("map")
        pawn = game.get("pawns", {}).get("local", {}).get("name")
        view = worker.world_loot
        if (worker.zone_epoch != identity["visit"] or area != identity["map"] or not pawn or not view.epoch
                or view.seat != (game.get("state"), area, pawn)):
            return None
        row = game.get(native_world_loot.KEY, {}).get(expected)
        if row and (actor is None or row.get("actor") == actor) and (
                row.get("epoch"), row.get("map"), row.get("pawn"), row.get("class_path")) == (
            view.epoch, area, pawn, case.class_path,
        ):
            return row
        return None

    return await wait_for(projection, f"the {case.kind} drop projected through the resident world loot frame",
                          timeout=40 if case.interrupt_receipt else 8)


async def _settled_world(fixture, actor, birth):
    prior = None
    try:
        async with asyncio.timeout(7):
            while True:
                current = await _world(fixture, actor)
                if current is not None and prior is not None and birth[2] - current[2] >= 3 and math.dist(prior, current) <= 1:
                    return current
                prior = current
                await asyncio.sleep(.16)
    except TimeoutError as error:
        raise AssertionError(f"The stock drop did not fall and settle from {birth} to {prior}: {actor}") from error


async def _retired(fixture, actor):
    try:
        async with asyncio.timeout(8):
            while await _world(fixture, actor) is not None:
                await asyncio.sleep(.1)
    except TimeoutError as error:
        raise AssertionError(f"The claimed stock drop remained visible: {actor}") from error


def _drop_delta(before, after, guid, case):
    assert before.get(guid) == case.seed_quantity, (before, guid, case.seed_quantity)
    expected = ({**before, guid: case.remainder} if case.remainder
                else {key: value for key, value in before.items() if key != guid})
    assert after == expected, (before, after, guid)


def _pickup_delta(before, after, receipt, case):
    guid = receipt["inventory_guid"]
    assert valid_guid(guid), receipt
    if receipt["merged"]:
        assert case.stackable and guid in before
        expected = {**before, guid: before[guid] + case.rounds}
    else:
        assert guid == receipt["guid"] and guid not in before, receipt
        expected = {**before, guid: case.rounds}
    assert after == expected, (before, after, receipt)
    return expected


async def _receipt(worker, event, case, owner, guid):
    def find():
        rows = [row for row in worker_events(worker.control) if row["event"] == event and row.get("guid") == guid]
        assert len(rows) <= 1, rows
        return rows[0] if rows else None

    proof = await wait_for(find, f"the single {event} receipt for {guid}", timeout=11)
    assert (proof["owner"], proof["class_path"], proof["quantity"], proof["map"]) == (
        owner, case.class_path, case.quantity, OBSERVATORY,
    ), proof
    if event == PUBLISHED:
        assert proof["magazine"] == case.rounds, proof
    return proof


def _typed_body_probe(shared, case):
    settings = runtime.read_json(shared / "native-selectable-role-settings.json")
    return (case.kind in ("rifle", "rifle-quick", "utility", "ammo-split-guest", "ammo-retire-bound")
            and settings.get("stock_typed_drop_body") is True)


async def _inspect_typed_body(shared, identity, fixture, case, worker):
    staged = await _read(shared, identity, case, "typed-body-replica")
    reference = staged["reference"]
    actor, item_class, rounds, physics, hidden, collision = await _action(
        fixture, 118, f"inspect-body|{reference}", "stock-drop-replica")
    assert item_class == case.class_path
    observation = dict(reference=reference, item_class=item_class, magazine=int(rounds), actor=actor,
                       physics=physics == "true", hidden=hidden == "true", collision=collision == "true")
    await _projected(worker, identity, case, staged["drop_id"], actor=actor)
    _write(shared, identity, case, "typed-body-readback", **observation)
    assert observation["physics"] and not observation["hidden"] and observation["collision"], observation
    await _action(fixture, 118, f"approach-body|{reference}", "stock-drop-positioned")
    assert not await _action(fixture, 118, f"grab-body|{reference}", "stock-drop-grip-held")
    try:
        accepted = await _read(shared, identity, case, "typed-body-grip-accepted")
        assert accepted["reference"] == reference
    finally:
        assert not await _action(fixture, 118, f"release-body|{reference}", "stock-drop-grip-released")
    _write(shared, identity, case, "typed-body-observed", **observation, lease=accepted["lease"])
    return actor


async def _confirm_typed_body_carry(shared, identity, bridge, host, case, actor, pawn, reference, drop_id, guid):
    def action(edge, lease=None):
        return next((event for event in worker_events(host.control)
                     if event["event"] == "native_prop_carry_action" and event["edge"] == edge
                     and event.get("runtime") == reference and event["actor"] == actor
                     and event["pawn"] == pawn and (lease is None or event["lease"] == lease)), None)

    grabbed = await wait_for(lambda: action("grab"), "host stock grip for the same escrow body", timeout=8)
    lease = grabbed["lease"]
    await wait_for(lambda: host.resident_drops.motion.get(drop_id, (None, None))[1] ==
                   native_resident_inventory_drop.Motion.HELD, "the shared drop to publish its active grip", timeout=5)
    host_pawn = host.last_game["pawns"]["local"]["name"]
    try:
        await bridge.command(native_resident_inventory_drop.COMMAND, "claim", "host", host_pawn,
                             drop_id, f"SFCoop_{drop_id}", guid, uuid.uuid4().hex, timeout=2, update_status=False)
    except native_resident_inventory_drop.DropRefused as error:
        assert str(error) == "native_drop_held", error
    else:
        raise AssertionError("A claim acquired the shared item while the guest held its physics body")
    _write(shared, identity, case, "typed-body-grip-accepted", reference=reference, lease=lease)
    released = await wait_for(lambda: action("drop", lease), "host stock release for the same escrow body", timeout=8)
    assert grabbed["sequence"] < released["sequence"], (grabbed, released)
    return grabbed, released


async def _origin(shared, identity, fixture, worker, case, seed, before, *, local_settled=None, recovery=None):
    held_actor = None
    if case.drawn:
        assert not await _action(fixture, 116, "select-sidearm", "stock_sidearm_started")
        held_actor, = await _action(fixture, 118, f"selected|{seed}", "stock-drop-sidearm-selected")
    await _menu(fixture, "open")
    try:
        guid, actor, *position = await _action(fixture, 117, f"{case.kind}|{seed}", "stock-drop-pressed")
        assert valid_guid(guid) and (guid != seed if case.remainder else guid == seed), (guid, seed)
        birth = _position(position)
        _drop_delta(before, await _inventory(fixture, case), seed, case)
    finally:
        await _menu(fixture, "close")
    if case.drawn:
        assert not await _action(fixture, 118, f"released|{seed}", "stock-drop-sidearm-released")
    settled = await _settled_world(fixture, actor, birth)
    if local_settled is not None:
        local_settled.set()
    projected_actor = actor
    if case.kind == "rifle" and _typed_body_probe(shared, case):
        receipt = await _receipt(worker, PUBLISHED, case, "host", guid)
        key = receipt["drop_id"]
        await _action(fixture, 119, f"nearby-0|{actor}", "stock-drop-positioned")
        assert not await _action(fixture, 118, f"grab-original|{actor}", "stock-drop-grip-held")
        try:
            observed = worker.resident_drops.motion
            await wait_for(lambda: observed.get(key, (None, None))[1] == native_resident_inventory_drop.Motion.HELD,
                           "the original stock grip to reach the drop ledger", timeout=5)
            await asyncio.sleep(native_resident_inventory_drop.BODY_SETTLE_DELAY + .15)
            assert key not in worker.resident_drops.bodies
            _write(shared, identity, case, "local-grip-preserved", drop_id=key, actor=actor)
        finally:
            assert not await _action(fixture, 118, f"release-original|{actor}", "stock-drop-grip-released")
    # The host case uses the same fixture mailbox as a host-origin drop. Wait
    # until local grip input has finished before starting its next fixture action.
    _write(shared, identity, case, "born", guid=guid, actor=actor, birth=birth, settled=settled, held_actor=held_actor)
    if case.owner == "a" and _typed_body_probe(shared, case):
        projected_actor = await _inspect_typed_body(shared, identity, fixture, case, worker)
        assert projected_actor != actor
        await _retired(fixture, actor)
    published = await _read(shared, identity, case, "published")
    projection = await _projected(worker, identity, case, published["drop_id"])
    assert projection["actor"] == projected_actor, (projected_actor, projection)
    _write(shared, identity, case, "origin-adopted", drop_id=published["drop_id"], actor=projected_actor)
    if case.grip:
        await _read(shared, identity, case, "observer-ready")
        await _action(fixture, 119, f"nearby-0|{actor}", "stock-drop-positioned")
        assert not await _action(fixture, 118, f"grab-original|{actor}", "stock-drop-grip-held")
        try:
            observed = await _read(shared, identity, case, "grip-observed")
            assert observed["drop_id"] == published["drop_id"]
        finally:
            assert not await _action(fixture, 118, f"release-original|{actor}", "stock-drop-grip-released")
        _write(shared, identity, case, "grip-released", drop_id=published["drop_id"])
    if case.retire_original:
        visible = await _read(shared, identity, case, "other-visible")
        assert visible["drop_id"] == published["drop_id"]
        if case.retire_bound:
            await _retired(fixture, projected_actor)
            _write(shared, identity, case, "other-retired", drop_id=published["drop_id"], verified=True)
        else:
            assert not await _action(fixture, 118, f"destroy-original|{actor}", "stock-drop-original-destroyed")
            await _retired(fixture, actor)
        _drop_delta(before, await _inventory(fixture, case), seed, case)
        return
    await _read(shared, identity, case, "claim")
    if recovery is not None:
        await wait_for(lambda: recovery.get("replayed"), "the original drop receipt after reconnect", timeout=38)
    await _retired(fixture, actor)


async def _refused_preview(fixture, worker, actor, drop_id, visit, current_actor):
    resolved = asyncio.Event()
    pressed = asyncio.Event()
    pending = asyncio.Event()
    send = worker.gameplay_action
    command = worker.bridge.command
    expected_item = native_world_loot.player_drop_identity(drop_id)
    clock = asyncio.get_running_loop().time

    async def refuse(action, operation_id, target, **kwargs):
        if action == native_resident_inventory_drop.CLAIM and target == f"{visit}@{drop_id}":
            pending.set()
            await pressed.wait()
            raise ValueError("interaction_refused")
        return await send(action, operation_id, target, **kwargs)

    async def check_sequence(action, *args, **kwargs):
        if action != native_world_loot.CANCEL_PREVIEW or args[1] != expected_item:
            return await command(action, *args, **kwargs)
        projected = await current_actor()
        assert await _world(fixture, projected) is None
        await command(action, *args[:-1], str(int(args[-1]) + 1), **kwargs)
        assert await _world(fixture, projected) is None, "A different press restored the active pickup preview"
        receipt = await command(action, *args, **kwargs)
        resolved.set()
        return receipt

    started = clock()
    try:
        with (patch.object(worker, "gameplay_action", refuse),
              patch.object(worker.bridge, "command", check_sequence)):
            assert not await _action(fixture, 118, f"pickup|{actor}", "stock-drop-pickup-pressed")
            # The test mailbox holds one result. Read the input result before the reconciliation probes.
            await asyncio.wait_for(pending.wait(), 1.2)
            await asyncio.sleep(1.7)
            projected = await current_actor()
            assert await _world(fixture, projected) is None, "The local pickup preview expired while the claim was pending"
            rejected = clock()
            pressed.set()
            await asyncio.wait_for(resolved.wait(), 1.2)
            assert await _world(fixture, projected) is not None
            elapsed_ms = (clock() - started) * 1000
            assert clock() - rejected < 1.2, "The exact refusal did not restore the pickup promptly"
    finally:
        pressed.set()
    return round(elapsed_ms, 1), projected


async def _claim(shared, identity, fixture, worker, case, before):
    published = await _read(shared, identity, case, "published")
    drop_id = published["drop_id"]
    adopted = await _read(shared, identity, case, "origin-adopted")
    assert adopted["drop_id"] == drop_id
    projection = await _projected(worker, identity, case, drop_id)
    actor = projection["actor"]
    try:
        async with asyncio.timeout(8):
            while True:
                local_position = await _world(fixture, actor)
                if local_position is not None and math.dist(local_position, published["settled"]) <= 25:
                    break
                await asyncio.sleep(.1)
    except TimeoutError as error:
        raise AssertionError(f"Drop {drop_id} projected at {local_position}, expected {published['settled']}") from error
    if case.retire_original:
        _write(shared, identity, case, "other-visible", drop_id=drop_id, actor=actor, world_position=local_position)
        await _retired(fixture, actor)
        assert await _inventory(fixture, case) == before
        _write(shared, identity, case, "other-retired", drop_id=drop_id, verified=True)
        return
    if case.grip:
        async def wait_collision(expected):
            async with asyncio.timeout(7):
                while True:
                    result, = await _action(fixture, 118, f"pickup-collision|{actor}", "stock-drop-collision")
                    if result == expected:
                        break
                    await asyncio.sleep(.08)

        _write(shared, identity, case, "observer-ready", drop_id=drop_id, actor=actor)
        await wait_collision("held")
        # Verify it stays unavailable through a stationary grip beyond one report's lease.
        await asyncio.sleep(native_resident_inventory_drop.HOLD_TIMEOUT + .25)
        assert await _action(fixture, 118, f"pickup-collision|{actor}", "stock-drop-collision") == ["held"]
        assert await _inventory(fixture, case) == before
        _write(shared, identity, case, "grip-observed", drop_id=drop_id, actor=actor)
        await _read(shared, identity, case, "grip-released")
        await wait_collision("claimable")
    approaches = []
    check_approaches = not case.stackable
    try:
        for candidate in range(4 if check_approaches else 1):
            approach = f"nearby-{candidate}" if check_approaches else "local"
            position = _position(await _action(fixture, 119, f"{approach}|{actor}", "stock-drop-positioned"))
            if any(math.dist(position, prior["position"]) <= 35 for prior in approaches):
                continue
            attempt = {"position": position}
            approaches.append(attempt)
            await _menu(fixture, "open")
            try:
                guid, shown = await _action(fixture, 118, f"nearby|{actor}", "stock-drop-nearby",
                                            reapproach=check_approaches)
            except NearbyFloorActorMissing as error:
                attempt["result"] = error.args[0].decode("ascii")
                await _menu(fixture, "close")
                continue
            attempt["result"] = "stock-drop-nearby"
            break
        else:
            raise AssertionError(f"Drop {drop_id} ({actor}) absent from Nearby at floor-checked approaches {approaches!r}")
        assert valid_guid(guid) and (not case.stackable or int(shown) == case.quantity), (guid, shown)
        if _typed_body_probe(shared, case):
            assert int(shown) == case.rounds, (case.kind, actor, shown, case.rounds)
        preview_before_host = False
        rebound_before_receipt = False
        refusal_preview_ms = None
        heard_before_host = None
        if case.kind == "rifle" and not _typed_body_probe(shared, case):
            async def current_actor():
                return (await _projected(worker, identity, case, drop_id))["actor"]

            refusal_preview_ms, restored_actor = await _refused_preview(
                fixture, worker, actor, drop_id, identity["visit"], current_actor)
            assert await _inventory(fixture, case) == before
            if restored_actor != actor:
                rebound_before_receipt = True
                actor = restored_actor
                await _menu(fixture, "close")
                await _menu(fixture, "open")
                guid, shown = await _action(fixture, 118, f"nearby|{actor}", "stock-drop-nearby")
                assert valid_guid(guid)
            # Keep the exact claim off the wire until the guest has observed the local preview.
            reached_wire = asyncio.Event()
            release_claim = asyncio.Event()
            send = worker.gameplay_action

            async def hold_claim(action, operation_id, target, **kwargs):
                nonlocal heard_before_host
                if (action == native_resident_inventory_drop.CLAIM and
                        target == f"{identity['visit']}@{drop_id}"):
                    assert operation_id in worker.pickup_playback.seen, "The guest pickup sound still needed the host"
                    heard_before_host = operation_id
                    reached_wire.set()
                    await release_claim.wait()
                return await send(action, operation_id, target, **kwargs)

            try:
                with patch.object(worker, "gameplay_action", hold_claim):
                    assert not await _action(fixture, 118, f"pickup|{actor}", "stock-drop-pickup-pressed")
                    await asyncio.wait_for(reached_wire.wait(), 1.2)
                    assert await _world(fixture, actor) is None, "The stock pickup still needed the host to hide the item"
                    preview_before_host = True
            finally:
                release_claim.set()
        else:
            assert not await _action(fixture, 118, f"pickup|{actor}", "stock-drop-pickup-pressed")
        _write(shared, identity, case, "pressed", drop_id=drop_id, actor=actor, nearby_guid=guid,
               nearby_rounds=int(shown), world_position=local_position, approaches=approaches,
               preview_before_host=preview_before_host, refusal_preview_ms=refusal_preview_ms,
               rebound_before_receipt=rebound_before_receipt, heard_before_host=heard_before_host)
        claim = await _read(shared, identity, case, "claim")
        assert claim["drop_id"] == drop_id
        deadline = asyncio.get_running_loop().time() + 8
        while True:
            after = await _inventory(fixture, case)
            if after != before:
                _pickup_delta(before, after, claim, case)
                break
            if asyncio.get_running_loop().time() >= deadline:
                raise AssertionError(f"The stock {case.kind} pickup never reached {case.claimant}: {claim}")
            await asyncio.sleep(.1)
        await _retired(fixture, actor)
        guid = claim["inventory_guid"]
        assert await _action(fixture, 118, f"backpack|{case.kind}|{guid}", "stock-drop-backpack-card") == [
            guid, str(after[guid]),
        ]
    finally:
        await _menu(fixture, "close")
    _write(shared, identity, case, "reclaimed", verified=True, backpack=after, claim=claim)


@contextmanager
def _interrupt_guest_receipt(guest, identity, guid, local_settled):
    transport = guest.transport
    original_request = transport.request
    peer = guest.invite["host"], guest.invite["port"]
    interrupted = None
    proof = {}

    async def request(payload, *, timeout):
        nonlocal interrupted
        reply = await original_request(payload, timeout=timeout)
        if (payload.get("action") != native_resident_inventory_drop.REPORT
                or json.loads(payload["target"])["guid"] != guid or reply.get("ok") is not True):
            return reply
        scope = identity["session"], identity["visit"], identity["map"], identity["pawn"]
        if interrupted is not None:
            original_payload, original_reply, original_link = interrupted
            assert payload == original_payload and reply == original_reply
            assert transport._protocol is not original_link and original_link.terminated
            assert guest.stock_interaction_scope() == scope and guest.last_game["save_scope"] == identity["scope"]
            proof["replayed"] = True
            return reply
        assert guest.stock_interaction_scope() == scope
        receipt = reply[native_guest_drop.RESULT]
        assert receipt["state"] == "dropped" and receipt["guid"] == guid
        operation = payload["operation_id"]
        assert receipt["drop_id"] == operation
        original_link = transport._protocol
        interrupted = payload, reply, original_link
        # Preserve the lost-reply check without interrupting the local physics readback.
        await asyncio.wait_for(local_settled.wait(), timeout=8)
        with drop_guest_datagrams(transport, peer) as dropped:
            await wait_for(lambda: original_link.terminated and not transport.connected,
                           "the guest link to expire before the stock worker receives its drop receipt", timeout=24)
            assert dropped["send"] > 0 and original_link.session_end is None
            proof.update(operation_id=operation, drop_id=receipt["drop_id"], dropped=dict(dropped))
        raise link.LinkError("test interruption before guest drop receipt delivery")

    with ExitStack() as restore:
        _replace(restore, transport, "request", request)
        yield proof


async def _guest_case(shared, fixture, guest, identity, case):
    before = fingerprint(guest.bridge.process.profile)
    stage = await _read(shared, identity, case, "stage")
    try:
        async with asyncio.timeout(6):
            while True:
                position = _position(await _action(fixture, 119, "read", "stock-drop-positioned"))
                if math.dist(position, stage["guest_position"]) <= 50:
                    break
                await asyncio.sleep(.1)
    except TimeoutError as error:
        raise AssertionError(f"Guest stock pose at {position} missed staging point {stage['guest_position']}") from error
    if case.owner == "a":
        seeded = await _inventory(fixture, case, seed=stage["guid"])
        assert seeded == stage["owner_before"], (seeded, stage)
        if case.interrupt_receipt:
            local_settled = asyncio.Event()
            with _interrupt_guest_receipt(guest, identity, stage["guid"], local_settled) as recovery:
                await _origin(shared, identity, fixture, guest, case, stage["guid"], seeded,
                              local_settled=local_settled, recovery=recovery)
            _write(shared, identity, case, "recovery", verified=True, **recovery)
        else:
            await _origin(shared, identity, fixture, guest, case, stage["guid"], seeded)
    else:
        backpack = await _inventory(fixture, case)
        assert backpack == stage["claimant_before"], (backpack, stage)
        if _typed_body_probe(shared, case):
            await _inspect_typed_body(shared, identity, fixture, case, guest)
        await _claim(shared, identity, fixture, guest, case, backpack)
    assert fingerprint(guest.bridge.process.profile) == before, "Stock inventory drop changed the guest save files"
    _write(shared, identity, case, "guest-proof", verified=True, guest_files_unchanged=True)


async def _host_case(shared, fixture, engine, host, identity, character, pawn, checkpoint, no_save, case):
    revision = checkpoint(engine)["revision"]
    before = fingerprint(engine.profile, engine.session_directory)
    seed = uuid.uuid4().hex.upper()
    origin = "local" if case.owner == "b" else pawn
    owner = "host" if case.owner == "b" else character
    claimant = character if case.owner == "b" else "host"
    recipient = pawn if case.claimant == "a" else "local"
    await _action(fixture, 119, "local|campfire", "stock-drop-positioned")
    guest_position = _position(await _action(fixture, 119, f"{pawn}|campfire", "stock-drop-positioned"))
    seeded = await _inventory(fixture, case, origin, seed=seed)
    assert seeded.get(seed) == case.seed_quantity, seeded
    receiver = await _inventory(fixture, case, recipient)
    _write(shared, identity, case, "stage", guid=seed, owner_before=seeded, claimant_before=receiver,
           guest_position=guest_position)

    origin_job = claim_job = None
    async with asyncio.TaskGroup() as tasks:
        if case.owner == "b":
            origin_job = tasks.create_task(_origin(shared, identity, fixture, host, case, seed, seeded))
        born = await _read(shared, identity, case, "born")
        dropped = born["guid"]
        assert valid_guid(dropped) and (dropped != seed if case.remainder else dropped == seed), born
        published = await _receipt(host, PUBLISHED, case, owner, dropped)
        assert published["actor"] == born["actor"] and math.dist(published["location"], born["birth"]) <= 8, (
            published, born,
        )
        _drop_delta(seeded, await _inventory(fixture, case, origin), seed, case)
        settled = born["settled"]
        if _typed_body_probe(shared, case):
            drop_id = published["drop_id"]
            if case.kind == "rifle":
                preserved = await _read(shared, identity, case, "local-grip-preserved")
                assert preserved["drop_id"] == drop_id
            _, reference = await wait_for(lambda: host.resident_drops.bodies.get(drop_id),
                                          "the ordinary host tick to bind the settled drop body", timeout=9)
            actor, item_class, rounds, *_ = await _action(
                fixture, 118, f"inspect-body|{reference}", "stock-drop-replica")
            assert (item_class, int(rounds)) == (case.class_path, case.rounds)
            assert (actor == born["actor"]) == (case.owner == "b")
            await _projected(host, identity, case, drop_id, actor=actor)
            _write(shared, identity, case, "typed-body-replica", reference=reference, drop_id=drop_id)
            grabbed, released = await _confirm_typed_body_carry(
                shared, identity, engine.bridge, host, case, actor, pawn, reference, drop_id, dropped)
            replica = await _read(shared, identity, case, "typed-body-observed")
            assert (replica["reference"], replica["lease"]) == (reference, grabbed["lease"])
            await wait_for(lambda: host.resident_drops.motion.get(drop_id, (None, None))[1] ==
                           native_resident_inventory_drop.Motion.SETTLED, "the shared drop body to settle", timeout=7)
            settled = await _world(fixture, actor)
            assert settled is not None
            _drop_delta(seeded, await _inventory(fixture, case, origin), seed, case)
            _write(shared, identity, case, "typed-body", actor=actor, guid=dropped, item_class=item_class,
                   magazine=int(rounds), held_claim_refused=True, replica=replica, grabbed=grabbed, released=released)

        _write(shared, identity, case, "published", drop_id=published["drop_id"], settled=settled)
        if case.retire_bound:
            adopted = await _read(shared, identity, case, "origin-adopted")
            assert adopted["drop_id"] == published["drop_id"]
            _write(shared, identity, case, "other-visible", drop_id=published["drop_id"], actor=actor)
            # Hold the worker's retirement so a delayed pickup still reaches native with a live escrow.
            with patch.object(host.resident_drops, "retire_original", return_value=False):
                assert not await _action(fixture, 118, f"destroy-bound|{reference}", "stock-drop-bound-destroyed")
                try:
                    await engine.bridge.command(native_resident_inventory_drop.COMMAND, "claim", "host",
                        host.last_game["pawns"]["local"]["name"], drop_id, f"SFCoop_{drop_id}", dropped,
                        uuid.uuid4().hex, timeout=2, update_status=False)
                except native_resident_inventory_drop.DropRefused as error:
                    assert str(error) == "native_drop_unavailable", error
                else:
                    raise AssertionError("The destroyed stock body still had a claimable escrow")
                await _retired(fixture, actor)
        elif case.claimant == "b":
            claim_job = tasks.create_task(_claim(shared, identity, fixture, host, case, receiver))
        if case.retire_original:
            def retired():
                matches = [row for row in worker_events(host.control)
                           if row["event"] == "native_resident_inventory_drop_retired" and row.get("guid") == dropped]
                assert len(matches) <= 1, matches
                return matches[0] if matches else None

            event = await wait_for(retired, "the original drop retirement on the host", timeout=11)
            assert (event["drop_id"], event["owner"]) == (published["drop_id"], owner), event
            observed = await _read(shared, identity, case, "other-retired")
            assert observed["verified"] and observed["drop_id"] == event["drop_id"], observed
            assert (await _read(shared, identity, case, "guest-proof"))["verified"]
            assert published["drop_id"] not in host.resident_drops.view(host, owner)
            assert await _inventory(fixture, case, recipient) == receiver
            no_save(engine, checkpoint, revision, before)
            _write(shared, identity, case, "host-proof", verified=True, birth=born, published=published,
                   retired=event, projection=observed, checkpoint_unchanged=True)
            return
        pressed = await _read(shared, identity, case, "pressed")
        claim = await _receipt(host, CLAIMED, case, owner, dropped)
        assert (claim["drop_id"], claim["claimed_by"]) == (published["drop_id"], claimant), claim
        assert pressed["drop_id"] == claim["drop_id"], pressed
        _write(shared, identity, case, "claim", **{key: value for key, value in claim.items() if key not in identity})
        if origin_job is not None:
            await origin_job
        if claim_job is not None:
            await claim_job
        reclaimed = await _read(shared, identity, case, "reclaimed")
        final = await _inventory(fixture, case, recipient)
        _pickup_delta(receiver, final, claim, case)
        assert reclaimed["verified"] and reclaimed["backpack"] == final, reclaimed
        assert (await _read(shared, identity, case, "guest-proof"))["verified"]
        if case.interrupt_receipt:
            recovery = await _read(shared, identity, case, "recovery")
            assert (recovery["verified"], recovery["operation_id"], recovery["drop_id"]) == (
                True, published["operation_id"], published["drop_id"],
            ), recovery
        no_save(engine, checkpoint, revision, before)
        assert await _receipt(host, PUBLISHED, case, owner, dropped) == published
        assert await _receipt(host, CLAIMED, case, owner, dropped) == claim
        if _typed_body_probe(shared, case):
            local = host.last_game["pawns"]["local"]["name"]
            try:
                await engine.bridge.command(native_resident_inventory_drop.COMMAND, "claim", "host", local,
                                            claim["drop_id"], f"SFCoop_{claim['drop_id']}", dropped,
                                            uuid.uuid4().hex, timeout=2, update_status=False)
            except native_resident_inventory_drop.DropRefused as error:
                assert str(error) == "native_drop_already_claimed", error
            else:
                raise AssertionError("The native escrow allowed a second claim of an already collected drop")
        heard_on_host = None
        if case.kind == "rifle":
            operation = claim["operation_id"]
            if not _typed_body_probe(shared, case):
                assert pressed["heard_before_host"] == operation

            def heard():
                cues = [row for row in worker_events(host.control) if row.get("event") == "native_pickup_sound_played"
                        and row.get("operation_id") == operation]
                assert len(cues) <= 1, cues
                return cues[0] if cues else None

            heard_on_host = await wait_for(heard, "the host's committed rifle pickup sound", timeout=4)
        _write(shared, identity, case, "host-proof", verified=True, birth=born, published=published,
               nearby=pressed, claim=claim, backpack=final, checkpoint_unchanged=True, heard_on_host=heard_on_host)


async def _run(shared, identity, side, run):
    outcomes = []
    for case in CASES:
        if case.retire_bound and not _typed_body_probe(shared, case):
            continue
        name = f"inventory-drop-{case.kind}"
        await run_optional(shared, identity, side, run(case), name=name, area=OBSERVATORY, timeout=55)
        outcome = await message(shared / f"{side}-stock-{name}-outcome.json",
                                lambda row: row.get("visit") == identity["visit"])
        outcomes.append(outcome)
    verified = all(outcome["verified"] for outcome in outcomes)
    runtime.write_json(shared / f"{side}-stock-inventory-drop-proof.json",
                       {**identity, "verified": verified, "cases": outcomes})
    assert verified, outcomes


async def prove_guest_inventory_drop(shared, fixture, guest, identity):
    assert identity["map"] == OBSERVATORY and guest.host_session == identity["session"]
    await _run(shared, identity, "a", lambda case: _guest_case(shared, fixture, guest, identity, case))


async def prove_host_inventory_drop(shared, fixture, engine, host, identity, character, pawn, checkpoint, no_save):
    assert identity["map"] == OBSERVATORY and host.resident_native_host
    await _run(shared, identity, "b",
               lambda case: _host_case(shared, fixture, engine, host, identity, character, pawn, checkpoint, no_save, case))

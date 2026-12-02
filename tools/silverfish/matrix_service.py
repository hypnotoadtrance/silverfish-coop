"""Coordinate an exact reusable Regression Matrix charge and party transfer."""

import math
import time
import uuid

from . import native_matrix, native_resident_transport, native_zone_lease
from .native_gold import valid_guid


RESULTS = {
    "record": {"recorded"}, "inspect": {"present"}, "qualify": {"qualified"}, "charge": {"charged"},
    "restore-remainder": {"restored"}, "place": {"placed"}, "seed": {"seeded", "present"},
    "equip": {"equipped"}, "fuel": {"fueled", "present"},
    "probe": {"matrix_record_queued", "matrix_activate_queued"},
}


def _native_number(value: float) -> str:
    return format(value, ".17g")


def _native_eather(snapshot: dict) -> tuple[str, ...]:
    exact = native_matrix.stock_eather(snapshot)
    arguments = [_native_number(exact["remainder"])]
    for guid, canister in exact["canisters"].items():
        arguments.extend((guid, str(canister["ammo"]), str(canister["value"])))
    return tuple(arguments)


async def _command(bridge, game: dict, operation: str, guid: str, *arguments: str) -> tuple[dict, dict]:
    source = game.get("map")
    pawn = game.get("pawns", {}).get("local", {}).get("name")
    if game.get("state") != "hosting" or source not in native_matrix.MAPS or not pawn:
        raise RuntimeError("The authoritative Matrix host is unavailable")
    native_zone_lease.renew(bridge)
    snapshot = await bridge.command(f"native-matrix-{operation}", source, pawn, guid, *arguments, timeout=6)
    proof = snapshot.get("native_matrix", {})
    if (snapshot.get("state") != "hosting" or snapshot.get("map") != source
            or proof.get("source") != source or proof.get("pawn") != pawn or proof.get("guid") != guid
            or proof.get("operation") != operation or proof.get("result") not in RESULTS[operation]):
        raise RuntimeError("The native Matrix command was not verified")
    return snapshot, proof


async def stock_command(host, bridge, operation: str, guid: str, *, trip: str = "-",
                        expected: dict | None = None, charge: int | None = None,
                        anchor: dict | None = None) -> tuple[dict, dict]:
    before = host.last_game
    scope, area, pawn = native_resident_transport._host_scope(host, before)
    if area not in native_matrix.MAPS or not valid_guid(guid):
        raise RuntimeError("The authoritative Matrix host is unavailable")
    if anchor is not None:
        pose = "\t".join(map(_native_number, anchor["position"] + anchor["rotation"]))
        body = f"{anchor['map']}\n{pose}\n".encode("ascii")
    else:
        body = native_matrix.stock_body(expected, charge=charge) if expected is not None else None
    proof = await bridge.command(native_matrix.STOCK_COMMAND, scope, area, pawn, operation, guid, trip,
                                 timeout=4, update_status=False, catalog_body=body)
    return native_resident_transport._observed_host(bridge, scope, area, pawn, before), proof


async def control_action(host, bridge, operation: str, request: dict) -> dict:
    guid = request.get("target")
    if not valid_guid(guid) or not host.matrix_supported:
        raise ValueError("A staged Matrix and an exact item GUID are required")
    if host.resident_native_host:
        if operation != "inspect":
            raise ValueError("The native Matrix fixture action is unavailable")
        snapshot, proof = await stock_command(host, bridge, operation, guid)
        host.last_game, host.last_seen = snapshot, time.monotonic()
        return {"native_matrix": proof, "anchor": native_matrix.anchor(host.party, guid)}
    arguments = ()
    if operation != "inspect" and not host.fixtures:
        raise ValueError("This Matrix action requires the isolated fixture host")
    if operation == "fuel":
        canister = request.get("item_guid")
        if not valid_guid(canister) or canister == guid:
            raise ValueError("Supply a distinct exact canister GUID")
        arguments = (canister,)
    elif operation == "probe":
        verb = request.get("entrance")
        if verb not in ("record", "activate"):
            raise ValueError("Choose a Matrix record or activate input")
        arguments = (verb,)
    snapshot, proof = await _command(bridge, host.last_game, operation, guid, *arguments)
    host.last_game, host.last_seen = snapshot, time.monotonic()
    return {"native_matrix": proof, "anchor": native_matrix.anchor(host.party, guid)}


async def place(bridge, game: dict, guid: str, anchor: dict) -> dict:
    arguments = tuple(_native_number(axis) for axis in anchor["position"] + anchor["rotation"])
    snapshot, proof = await _command(bridge, game, "place", guid, *arguments)
    pose = proof.get("anchor", {})
    if (not pose or snapshot["map"] != anchor["map"]
            or math.dist(pose["position"], anchor["position"]) > 250):
        raise RuntimeError("The stock Matrix anchor placement could not be verified")
    return snapshot


async def activate(host, bridge, transport, request: native_matrix.MatrixRequest) -> dict:
    if (not host.native_zones or host.native_profile is None or not host.matrix_supported
            or host.transitioning or host.stopping or host.last_game.get("state") != "hosting"
            or host.last_game.get("map") != request.source or request.source not in native_matrix.MAPS
            or host.last_game.get("pawns", {}).get("local", {}).get("name") != request.pawn):
        return {"ok": False, "error": "matrix_scope_unavailable"}
    if host.party["players"]["host"]["downed"]:
        return {"ok": False, "error": "actor_downed"}
    if host.item_travel_pending():
        return {"ok": False, "error": "item_travel_pending"}
    anchor = None
    if request.action != "record":
        anchor = native_matrix.anchor(host.party, request.guid)
        if not anchor:
            return {"ok": False, "error": "matrix_anchor_required"}
        if (transport is not None and host.resident_native_host
                and not await host.settle_checkpoint_reports(bridge, transport, host.roles(), kind="matrix")):
            return {"ok": False, "error": "native_departure_reports_pending"}

    host.transitioning = True
    try:
        if request.action == "record":
            if host.resident_native_host:
                snapshot, proof = await stock_command(host, bridge, "record", request.guid)
            else:
                snapshot, proof = await _command(bridge, host.last_game, "record", request.guid)
            anchor = proof.get("anchor")
            if not anchor:
                raise RuntimeError("The native Matrix did not report its stock anchor transform")
            host.last_game, host.last_seen = snapshot, time.monotonic()
            candidate = native_matrix.record(host.party, request.guid, request.source,
                                             anchor["position"], anchor["rotation"])
            if candidate is not host.party:
                if not host.resident_native_host:
                    await host.checkpoint_native(bridge, candidate)
                host.party = candidate
            return {"ok": True, "anchor": native_matrix.anchor(host.party, request.guid)}

        destination = anchor["map"]
        if refusal := host.travel_refusal(destination, host.roles(), staying=destination == request.source):
            return refusal
        operation_id = uuid.uuid4().hex.upper()
        if host.resident_native_host:
            await stock_command(host, bridge, "place-check", request.guid, trip=operation_id, anchor=anchor)
            snapshot, proof = await stock_command(host, bridge, "qualify", request.guid)
        else:
            snapshot, proof = await _command(bridge, host.last_game, "qualify", request.guid)
        quote = proof.get("quote", {})
        before = proof.get("eather", {}).get("before")
        if (not before or quote.get("nominal_cost") != native_matrix.NOMINAL_COST
                or not 0 <= quote.get("charged", -1) <= native_matrix.NOMINAL_COST
                or quote.get("available", -1) < native_matrix.NOMINAL_COST
                or not 0 <= quote.get("after_remainder", -1) < 1):
            raise RuntimeError("The native Matrix did not verify a stock Eather quote")
        host.last_game, host.last_seen = snapshot, time.monotonic()
        if refusal := host.travel_refusal(destination, host.roles(), staying=destination == request.source):
            return refusal
        proposal = {"nominal_cost": native_matrix.NOMINAL_COST, "charged": quote["charged"], "before": before, "after": None}
        candidate = native_matrix.begin(host.party, operation_id, request.guid, request.source, anchor["revision"], proposal)
        await host.checkpoint_native(bridge, candidate)
        host.party = candidate
        return await resume(host, bridge, transport, recovery=False)
    finally:
        host.transitioning = False


async def resume(host, bridge, transport, *, recovery: bool) -> dict:
    trip = native_matrix.pending(host.party)
    if (not trip or not host.matrix_supported or host.native_profile is None
            or host.last_game.get("map") != trip["source"]):
        raise RuntimeError("The pending Matrix trip has no qualified stock host")
    guid, destination, operation_id = trip["guid"], trip["destination"], trip["id"]
    anchor = native_matrix.anchor(host.party, guid)
    if host.resident_native_host:
        return await _resume_stock(host, bridge, transport, trip, anchor, recovery=recovery)
    host.native_checkpoint_unsafe = True
    try:
        if trip["phase"] == "planned":
            snapshot, proof = await _command(bridge, host.last_game, "charge", guid, *_native_eather(trip["debit"]["before"]))
            receipt = {**proof.get("charge", {}), **proof.get("eather", {})}
            candidate = native_matrix.commit_native_debit(host.party, operation_id, receipt)
            host.last_game, host.last_seen = snapshot, time.monotonic()
            await host.checkpoint_native(bridge, candidate)
            host.party = candidate
            trip = native_matrix.pending(host.party)
        else:
            after = trip["debit"]["after"]
            snapshot, proof = await _command(bridge, host.last_game, "restore-remainder", guid, *_native_eather(after))
            if native_matrix.debit_status(host.party, operation_id, proof.get("eather", {}).get("current")) != "after":
                raise RuntimeError("The restored Matrix charge could not be verified")
            host.last_game, host.last_seen = snapshot, time.monotonic()

        if destination == trip["source"]:
            observed = await place(bridge, host.last_game, guid, anchor)
            await host.place_party_in_zone(bridge, host.roles(), observed)
            candidate = native_matrix.arrive(host.party, operation_id, destination)
            revision = await host.checkpoint_native(bridge, candidate)
            host.party = candidate
            result = {"ok": True, "map": destination, "entrance": "Matrix", "in_zone": True,
                      "revision": revision, "travel_epoch": host.zone_epoch}
        else:
            result = await host.switch_zone(bridge, transport, destination, "Matrix", host.roles(), matrix_plan=trip)
        host.native_checkpoint_unsafe = False
    except (OSError, RuntimeError, ValueError):
        host.stopping = True
        raise
    host.control.event("native_matrix_recovered" if recovery else "native_matrix_completed",
                       id=operation_id, guid=guid, charged=trip["debit"]["charged"], **result)
    return result


async def _resume_stock(host, bridge, transport, trip: dict, anchor: dict, *, recovery: bool) -> dict:
    guid, operation_id, area = trip["guid"], trip["id"], trip["source"]
    same_map = trip["destination"] == area
    uncertain = host.resident_matrix_mutating == operation_id
    awaiting_native_mutation = False
    try:
        await stock_command(host, bridge, "place-check", guid, trip=operation_id, anchor=anchor)
        if trip["phase"] == "planned":
            host.resident_matrix_mutating = operation_id
            host.native_checkpoint_unsafe = True
            awaiting_native_mutation = True
            debit = trip["debit"]
            snapshot, proof = await stock_command(host, bridge, "charge", guid, trip=operation_id,
                                                  expected=debit["before"], charge=debit["charged"])
            receipt = {**proof["charge"], **proof["eather"]}
            candidate = native_matrix.commit_native_debit(host.party, operation_id, receipt)
            host.last_game, host.last_seen = snapshot, time.monotonic()
            if same_map:
                await host.checkpoint_native(bridge, candidate)
            host.party = candidate
            trip = native_matrix.pending(host.party)
            host.resident_matrix_mutating = None
            host.native_checkpoint_unsafe = False
        else:
            snapshot, proof = await stock_command(host, bridge, "restore-remainder", guid, trip=operation_id,
                                                  expected=trip["debit"]["after"])
            if native_matrix.debit_status(host.party, operation_id, proof["eather"]["current"]) != "after":
                raise RuntimeError("matrix_restored_carry_mismatch")
            host.last_game, host.last_seen = snapshot, time.monotonic()

        if same_map:
            host.resident_matrix_mutating = operation_id
            host.native_checkpoint_unsafe = True
            awaiting_native_mutation = True
            snapshot, proof = await stock_command(host, bridge, "place", guid, trip=operation_id)
            if math.dist(proof["anchor"]["position"], anchor["position"]) > 26:
                raise RuntimeError("mutation_unverified_matrix_party_arrival")
            host.last_game, host.last_seen = snapshot, time.monotonic()
            candidate = native_matrix.arrive(host.party, operation_id, area)
            revision = await host.checkpoint_native(bridge, candidate)
            host.party = candidate
            result = {"ok": True, "map": area, "entrance": "Matrix", "in_zone": True,
                      "revision": revision, "travel_epoch": host.zone_epoch}
        else:
            host._resident_travel_source = host.zone_epoch, area
            try:
                result = await host.switch_zone(bridge, transport, trip["destination"], "Matrix", host.roles(), matrix_plan=trip)
            finally:
                host._resident_travel_source = None
            if not result["ok"]:
                return {**result, "pending": True}
    except (OSError, RuntimeError, ValueError) as error:
        if str(error).startswith("mutation_unverified_"):
            host.resident_matrix_mutating = operation_id
            host.native_checkpoint_unsafe = True
        elif not uncertain and awaiting_native_mutation and isinstance(error, native_matrix.MatrixStockRefused):
            host.resident_matrix_mutating = None
            host.native_checkpoint_unsafe = False
        return {"ok": False, "error": str(error), "pending": True}
    host.resident_matrix_mutating = None
    host.native_checkpoint_unsafe = False
    host.control.event("native_resident_matrix_recovered" if recovery else "native_resident_matrix_completed",
                       id=operation_id, guid=guid, charged=trip["debit"]["charged"], **result)
    return result

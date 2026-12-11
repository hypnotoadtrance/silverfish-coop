"""Rest the listen host at a verified stock checkpoint."""

import math
import time

from . import native_blue, native_host_dig_live, native_resident_bags, party
from .local_bridge import LocalCommandNotSubmitted, LocalCommandReplyUnavailable
from .travel import OBSERVATORY


LEVEL = OBSERVATORY.rsplit("/", 1)[1]
BED = native_blue.BED_IDS[OBSERVATORY]
ACTOR = f"SavePoint_BP_C {OBSERVATORY}.{LEVEL}:PersistentLevel.SavePoint_BP_C_3"
RESIDENT_INSPECT = "native-resident-rest-inspect"
RESIDENT_APPLY = "native-resident-rest-apply"
RESIDENT_ACTIONS = (RESIDENT_INSPECT, RESIDENT_APPLY)
SELECTION = "native-resident-rest-selection"


class RestRefused(party.RuleError):
    """The exact native selection was declined before changing the world."""


def parse_row(fields):
    def number(value):
        if value == "-":
            return None
        value = float(value)
        if not math.isfinite(value):
            raise ValueError("Invalid stock rest number")
        return value

    if len(fields) != 19 or fields[0] != "native-rest" or fields[6] not in ("0", "1") or fields[11] not in ("0", "1"):
        raise ValueError("Invalid stock rest receipt")
    return {
        "map": fields[1], "pawn": fields[2], "actor": fields[3], "bed": fields[4], "level": fields[5],
        "eligible": fields[6] == "1", "reason": fields[7], "points": int(fields[8]),
        "distance": number(fields[9]), "range": number(fields[10]), "insomnia": fields[11] == "1",
        "location": [number(value) for value in fields[12:15]], "hours": None if fields[15] == "-" else int(fields[15]),
        "before": number(fields[16]), "after": number(fields[17]), "ping": fields[18],
    }


def parse_resident_reply(raw, fields):
    inspect = fields[1] == RESIDENT_INSPECT
    rows = raw[:-1].split("\n") if raw.endswith("\n") and len(raw) <= 4096 else []
    row = rows[0].split("\t") if rows else []
    if (len(row) != 10 or tuple(row[:8]) != ("native-resident-rest-reply", "1", fields[0],
            "inspect" if inspect else "apply", *fields[2:5], "-" if inspect else fields[5])):
        raise RuntimeError("The stock rest receipt did not match the requested bed")
    outcome, reason = row[8:10]
    if len(rows) == 1 and outcome == "refused":
        raise RestRefused(reason or "native_rest_denied")
    if len(rows) == 1 and outcome == "unverified":
        raise RuntimeError(reason or "mutation_unverified_native_rest")
    if len(rows) != 2 or outcome != ("inspected" if inspect else "applied") or reason != "-":
        raise RuntimeError("The stock rest did not confirm its result")
    proof = parse_row(rows[1].split("\t"))
    if (proof["map"], proof["pawn"], proof["actor"]) != fields[2:5]:
        raise RuntimeError("The stock rest receipt named another bed")
    return proof


def site(map_name: str) -> tuple[str, str, str] | None:
    bed = native_blue.BED_IDS.get(map_name)
    if not bed:
        return None
    level = map_name.rsplit("/", 1)[1]
    actor = f"SavePoint_BP_C {map_name}.{level}:PersistentLevel.{bed.split('-', 1)[0]}"
    return level, bed, actor


async def checked(host, bridge, action: str, *arguments: str, selection: int | None = None,
                  actor: str | None = None, expected_marker: str | None = None) -> dict:
    area = host.last_game.get("map")
    resident = getattr(host, "resident_native_host", False)
    checkpoint = native_blue.bed_actor(area, actor) if resident and actor else site(area)
    pawn = host.last_game.get("pawns", {}).get("local", {}).get("name")
    if (not host.native_zones or host.native_profile is None or not pawn
            or host.last_game.get("state") != "hosting" or area not in host.allowed_maps or not checkpoint):
        raise party.RuleError("native_rest_unavailable")
    level, bed, actor = checkpoint
    if resident:
        if action == "native-rest-inspect":
            proof = await bridge.command(RESIDENT_INSPECT, area, pawn, actor, timeout=3, update_status=False)
        elif action == "native-rest" and selection:
            selected = (str(selection), arguments[0], "1" if len(arguments) == 2 else "0")
            async def apply(timeout):
                return await bridge.command(RESIDENT_APPLY, area, pawn, actor, *selected, timeout=timeout, update_status=False)

            try:
                for timeout in (1.5, 4):
                    try:
                        proof = await apply(timeout)
                        break
                    except LocalCommandNotSubmitted:
                        continue
                else:
                    raise RestRefused("native_rest_bridge_busy")
            except (TimeoutError, LocalCommandReplyUnavailable):
                # The stock selection retains its outcome after application.
                try:
                    proof = await apply(4)
                except (RestRefused, LocalCommandNotSubmitted) as error:
                    raise LocalCommandReplyUnavailable("native_rest_selection_receipt_unavailable") from error
        else:
            raise RestRefused("native_rest_selection_unavailable")
    else:
        snapshot = await bridge.command(action, pawn, actor, *arguments, timeout=5)
        if (snapshot.get("state"), snapshot.get("map")) != ("hosting", area):
            raise RuntimeError("The exact stock rest was not verified")
        proof = snapshot.get("native_rest", {})
    marker = proof.get("bed")
    valid_marker = marker == (expected_marker or bed)
    if resident and action == "native-rest-inspect" and native_blue.rest_start_name(marker):
        valid_marker = bool(native_blue.bed_name(area, marker))
    if ((proof.get("map"), proof.get("pawn"), proof.get("actor"), proof.get("level"))
            != (area, pawn, actor, level) or not valid_marker
            or len(proof.get("location", ())) != 3 or any(axis is None for axis in proof["location"])):
        raise RuntimeError("The exact stock rest was not verified")
    if not resident:
        host.last_game, host.last_seen = snapshot, time.monotonic()
    return proof


async def perform(host, bridge, operation_id: str, hours: int, *, insomnia: bool = False,
                  sequence: int | None = None, transport=None, actor: str | None = None) -> dict:
    if not isinstance(operation_id, str) or not party.REQUEST_ID.fullmatch(operation_id):
        raise party.RuleError("invalid_operation_id")
    if type(hours) is not int or not 0 <= hours <= 10:
        raise party.RuleError("Choose a whole number of rest hours from zero through ten")
    area = host.last_game.get("map")
    checkpoint = native_blue.bed_actor(area, actor) if host.resident_native_host and actor else site(area)
    if not checkpoint or host.stopping or host.transitioning or host.native_checkpoint_unsafe:
        raise party.RuleError("native_rest_unavailable")
    fingerprint = ["native-rest", checkpoint[2], hours]
    if insomnia:
        fingerprint.append("insomnia")
    for receipt in host.party["receipts"].get("host", []):
        if receipt["id"] == operation_id:
            if receipt["request"] != fingerprint:
                raise party.RuleError("operation_id_conflict")
            return receipt["result"]
    if (transport is not None and host.resident_native_host
            and not await host.settle_checkpoint_reports(bridge, transport, host.roles(), kind="rest")):
        raise RestRefused("native_rest_reports_pending")
    if (host.stopping or host.transitioning or host.item_travel_pending() or host.native_checkpoint_unsafe
            or host.party["wipe"] or host.party["pending_spawns"] or host.party["players"]["host"]["downed"]
            or host.last_game.get("map") != area):
        raise party.RuleError("native_rest_unavailable")
    if host.resident_bags.pending:
        raise party.RuleError(native_resident_bags.PENDING)
    inspected = await checked(host, bridge, "native-rest-inspect", actor=actor)
    if insomnia and (hours == 0 or inspected["reason"] != "insomnia_requires_stock_sleep_selection"):
        raise party.RuleError("native_rest_insomnia_selection_unavailable")
    if not insomnia and not inspected["eligible"]:
        raise party.RuleError(inspected["reason"] or "native_rest_denied")
    if native_host_dig_live.checkpoint_pending(host):
        raise party.RuleError(native_host_dig_live.WAITING)

    host.native_checkpoint_unsafe = True
    try:
        selection = (str(hours), "insomnia") if insomnia else (str(hours),)
        proof = await checked(host, bridge, "native-rest", *selection, selection=sequence, actor=actor,
                              expected_marker=inspected["bed"])
        before, after = proof.get("before"), proof.get("after")
        if (proof.get("hours") != hours or before is None or after is None or insomnia and proof.get("insomnia") is not True
                or not math.isclose(after - before, hours * 3600, rel_tol=0, abs_tol=.25)):
            raise RuntimeError("The rest did not advance the exact stock game clock")
        if host.world_flush_supported:
            await host.flush_native_world(bridge)
        candidate = party.load_party(host.party)
        candidate["checkpoint"] = {"map": area, "location": list(proof["location"])}
        result = {"native_rest": proof}
        receipts = candidate["receipts"].setdefault("host", [])
        receipts.append({"id": operation_id, "request": fingerprint, "result": result})
        del receipts[:-party.RECENT_ACTIONS]
        revision = await host.checkpoint_native(bridge, candidate)
    except RestRefused:
        host.native_checkpoint_unsafe = False
        raise
    except (OSError, RuntimeError, ValueError):
        host.stopping = True
        raise
    host.party = candidate
    host.native_checkpoint_unsafe = False
    host.control.event("native_rest_checkpoint", revision=revision, operation_id=operation_id, **proof)
    return result

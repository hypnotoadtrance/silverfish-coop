"""Bridge and verification for coordinated item travel in the native listener."""

from dataclasses import dataclass
import math
import re

from . import native_blue, native_gold, native_green, native_purple, native_red
from .content_paths import named_actor
from .local_bridge import LocalCommandReplyUnavailable
from .native_map_preflight import valid_campaign_package
from .travel import (BEACH, BLACK_MARKET, BOROUGH, CISTERN, CROSSROADS, DEAD_BRIDGE, DOCKS, FOREST, GOLD_NEXUS,
                     NORTHEAST_RAIL, OBSERVATORY, RAIL_YARD, REFINERY, SCIENTIST_SHOP, SHOPKEEP, SLUMS, TRASH_PIT)


INPUT = b"native-resident-transport-input\t"
STOCK = "native-resident-transport-stock"
REPLY = STOCK + "-reply"
TRAVEL = "native-resident-host-scripted-travel"
REST_ROUTE = "native-resident-host-rest-travel"
GREEN_OPTIONS = "native-resident-green-options"
DRAW_CUBES = {"red": native_red, "green": native_green, "purple": native_purple}
SUPPORTED = frozenset(("gold", "blue", *DRAW_CUBES))
KINDS = frozenset(("gold", "red", "blue", "green", "purple", "stardust", "fruiting-stardust", "matrix"))
STACK_PAYLOADS = {"stardust": "stock-default-v1", "fruiting-stardust": "stock-fruiting-default-v1"}
_TOKEN = re.compile(r"[0-9a-f]{32}")
_SEQUENCE = re.compile(r"[1-9][0-9]{0,15}")
_COUNT = re.compile(r"0|[1-9][0-9]{0,9}")
_STATUS = re.compile(r"[a-z][a-z0-9_]{0,95}")
_GREEN_FACTIONS = (2, 8, 4, 5)
_DRAW_STARTS = {
    **dict.fromkeys((SHOPKEEP, BLACK_MARKET, BEACH, DOCKS, NORTHEAST_RAIL, SLUMS, TRASH_PIT, CISTERN, REFINERY),
                    "PlayerStart_1"),
    **dict.fromkeys((SCIENTIST_SHOP, FOREST, CROSSROADS, RAIL_YARD), "PlayerStart_2"),
}
_REST_ALTERNATE = {
    BOROUGH: "LevelExit_Spawn_BP_C_1",
    OBSERVATORY: "LevelExit_Spawn_BP_C_1",
    DEAD_BRIDGE: "LevelExit_Spawn_BP_C_4",
}


def _token(text):
    return isinstance(text, str) and bool(_TOKEN.fullmatch(text)) and text != "0" * 32


def parse_input(raw, game):
    """Return a stock transport request from the exact current host seat."""
    if not raw.startswith(INPUT) or len(raw) > 1536 or not raw.endswith(b"\n"):
        return None
    try:
        _, scope, area, pawn, sequence, kind, guid, entry, x, y, z = raw[:-1].decode("ascii").split("\t")
        location = tuple(float(value) for value in (x, y, z))
    except (UnicodeError, ValueError, OverflowError):
        return None
    if (not _token(scope) or not valid_campaign_package(area) or not named_actor(area, pawn, "Player_FP_C")
            or (scope, area, pawn, game.get("state")) != (game.get("save_scope"), game.get("map"),
                game.get("pawns", {}).get("local", {}).get("name"), "hosting")
            or kind not in KINDS or not native_gold.valid_guid(guid)
            or not _SEQUENCE.fullmatch(sequence) or int(sequence) >= 2**53
            or not all(math.isfinite(axis) and abs(axis) <= 1e8 for axis in location)):
        return None
    entries = ("record", "activate") if kind == "matrix" else native_gold.INVENTORY_ENTRIES
    if entry not in entries:
        return None
    return kind, native_gold.GoldRequest(int(sequence), area, pawn, guid, entry, location)


def parse_reply(raw, request):
    fields = raw[:-1].split("\t") if len(raw) <= 1536 and raw.endswith("\n") and "\n" not in raw[:-1] else ()
    if len(request) != 10 or len(fields) != 13 or tuple(fields[:9]) != (REPLY, "1", request[0], *request[2:8]):
        raise LocalCommandReplyUnavailable("The stock transport receipt did not match its exact host request")
    result, status, count, payload = fields[9:]
    if not _STATUS.fullmatch(status) or not _COUNT.fullmatch(count) or int(count) >= 2**31:
        raise LocalCommandReplyUnavailable("The stock transport receipt was malformed")
    if result == "error" and payload == "-":
        raise RuntimeError(status)
    kind, operation = request[5:7]
    states = {
        "inspect": ("present", "absent"), "debit": ("removed", "absent", "decremented", "already_debited"),
        "restore": ("present", "restored"),
    }
    amount = int(count)
    stack = kind in STACK_PAYLOADS
    if (result != "accepted" or status not in states.get(operation, ())
            or payload not in ("-", STACK_PAYLOADS.get(kind))
            or (payload != "-" and (operation != "inspect" or status != "present"))
            or (status in ("removed", "absent") and amount != 0)
            or (status in ("present", "restored", "decremented") and amount <= 0)
            or (not stack and (status == "present" and amount != 1 or status in ("decremented", "already_debited", "restored")))
            or (operation == "debit" and stack and (status == "absent" or amount != int(request[8]) - 1))
            or (operation == "restore" and (not stack or amount != int(request[8])))):
        raise LocalCommandReplyUnavailable("The stock transport receipt did not verify the requested operation")
    _, _, _, scope, area, pawn, _, _, guid = fields[:9]
    return {"scope": scope, "operation": operation, "map": area, "pawn": pawn, "guid": guid,
            "state": status, "quantity": amount, "payload": "" if payload == "-" else payload}


def _host_scope(host, before):
    scope = before.get("save_scope")
    area = before.get("map")
    pawn = before.get("pawns", {}).get("local", {}).get("name")
    if (not host.resident_native_host or not _token(scope) or scope != host.native_profile.id
            or not named_actor(area, pawn, "Player_FP_C")
            or before.get("state") != "hosting"):
        raise RuntimeError("The resident stock transport scope is unavailable")
    return scope, area, pawn


def _observed_host(bridge, scope, area, pawn, before):
    observed = bridge.snapshot()
    if (not observed or observed.get("sequence", 0) < before.get("sequence", 0)
            or (observed.get("save_scope"), observed.get("map"), observed.get("state")) != (scope, area, "hosting")
            or observed.get("pawns", {}).get("local", {}).get("name") != pawn):
        raise RuntimeError("The resident stock transport host changed")
    return observed


async def operate(host, bridge, kind, operation, guid, *, quantity=0, payload=""):
    before = host.last_game
    scope, area, pawn = _host_scope(host, before)
    if kind not in KINDS or not native_gold.valid_guid(guid):
        raise RuntimeError("The resident stock transport item is unavailable")
    outcome = await bridge.command(STOCK, scope, area, pawn, kind, operation, guid, str(quantity), payload or "-",
                                   timeout=4, update_status=False)
    return _observed_host(bridge, scope, area, pawn, before), outcome


def parse_rest_reply(raw, request):
    fields = raw[:-1].split("\t") if len(raw) <= 1536 and raw.endswith("\n") and "\n" not in raw[:-1] else ()
    if (len(request) != 5 or len(fields) != 9
            or tuple(fields[:6]) != (REST_ROUTE + "-reply", "1", request[0], *request[2:])):
        raise RuntimeError("The stock rest receipt did not match its exact host request")
    status, destination, bed = fields[6:]
    if status.startswith("scripted_travel_rest_") and _STATUS.fullmatch(status) and destination == bed == "-":
        raise RuntimeError(status)
    source, pawn = request[3:]
    bed = "" if bed == "-" else bed
    if status != "ready" or not native_blue.valid_rest(source, destination, bed):
        raise RuntimeError("The stock rest receipt did not identify a canonical saved bed")
    return {"source": source, "pawn": pawn, "destination": destination, "bed": bed}


async def saved_rest(host, bridge):
    before = host.last_game
    scope, area, pawn = _host_scope(host, before)
    outcome = await bridge.command(REST_ROUTE, scope, area, pawn, timeout=4, update_status=False)
    return _observed_host(bridge, scope, area, pawn, before), outcome


def parse_green_options(raw, request):
    fields = raw[:-1].split("\t") if len(raw) <= 1536 and raw.endswith("\n") and "\n" not in raw[:-1] else ()
    if (len(request) != 5 or len(fields) != 11
            or tuple(fields[:6]) != (GREEN_OPTIONS + "-reply", "1", request[0], *request[2:])):
        raise RuntimeError("The Green Cube reputation receipt did not match its exact host request")
    if fields[6] == "scripted_travel_green_reputation_unavailable" and fields[7:] == ["-"] * 4:
        raise RuntimeError(fields[6])
    if fields[6] != "ready" or any(rank not in "0123456" or len(rank) != 1 for rank in fields[7:]):
        raise RuntimeError("The Green Cube did not receive stock faction ranks")
    return native_green.candidates(dict(zip(_GREEN_FACTIONS, map(int, fields[7:]), strict=True)))


async def green_options(host, bridge):
    before = host.last_game
    scope, area, pawn = _host_scope(host, before)
    receipt = await bridge.command(GREEN_OPTIONS, scope, area, pawn, timeout=4, update_status=False)
    return _observed_host(bridge, scope, area, pawn, before), receipt


@dataclass(frozen=True)
class Travel:
    kind: str
    guid: str
    source: str
    destination: str
    entrance: str
    bed: str = ""

    @property
    def stays_in_world(self):
        return self.source == self.destination

    def arguments(self, scope, generation):
        marker = (self.bed or "-") if self.kind == "blue" else self.entrance
        return [scope, self.source, self.destination, marker, self.kind, self.guid, generation]

    def verify_arrival(self, observed):
        proof = observed.get("native_authored_arrival", {})
        actor, placement = proof.get("actor"), proof.get("placement")
        coordinates = proof.get("location", ())
        if (observed.get("state"), observed.get("map"), proof.get("destination")) != (
                "hosting", self.destination, self.destination):
            raise RuntimeError("The scripted stock arrival belongs to the wrong world")
        if (len(coordinates) != 3 or any(type(axis) not in (int, float) or not math.isfinite(axis) for axis in coordinates)
                or not isinstance(actor, str) or len(actor) > 512):
            raise RuntimeError("The scripted stock arrival did not include a verified position")
        if self.kind in ("gold", "dream"):
            level = self.destination.rsplit("/", 1)[-1]
            if placement != "player_start" or actor != f"PlayerStart {self.destination}.{level}:PersistentLevel.{self.entrance}":
                raise RuntimeError("The scripted stock arrival did not use the exact Player Start")
        elif self.kind in ("blue", "green", "purple"):
            level = self.destination.rsplit("/", 1)[-1]
            prefix = f"{self.destination}.{level}:PersistentLevel."
            start = _DRAW_STARTS.get(self.destination) if self.kind != "blue" else None
            bed_id = self.bed if self.kind == "blue" and self.bed else native_blue.BED_IDS.get(self.destination)
            alternate = _REST_ALTERNATE.get(self.destination)
            if start:
                valid = placement == "player_start" and actor == f"PlayerStart {prefix}{start}"
            elif self.kind == "blue" and self.bed:
                if placement == "arrow":
                    checkpoint = native_blue.bed_actor(self.destination, actor)
                    valid = checkpoint is not None and checkpoint[1] == self.bed
                elif placement == "fallback_start":
                    valid = native_blue.fallback_start_actor(self.bed, actor, destination=self.destination)
                else:
                    valid = placement == "alternate" and native_blue.alternate_actor(self.destination, self.bed, actor)
            else:
                bed = native_blue.bed_name(self.destination, bed_id)
                valid = ((bed and placement == "arrow" and actor == f"SavePoint_BP_C {prefix}{bed}")
                         or (alternate and placement == "alternate" and actor == f"LevelExit_Spawn_BP_C {prefix}{alternate}"))
            if not valid:
                raise RuntimeError(f"The {self.kind.title()} Cube did not arrive at its exact stock marker")
        elif placement not in ("arrow", "streamed-arrow") or not actor.startswith("LevelExit_Spawn_BP_C "):
            raise RuntimeError("The Red Cube did not arrive at its exact stock entrance")


async def preflight_same_map(bridge, scope, route):
    checked = await bridge.command(TRAVEL, *route.arguments(scope, "-"), timeout=4, update_status=False)
    if checked.get("ack", {}).get("message") != f"stock {route.kind} cube party warp ready":
        raise RuntimeError(f"The game did not verify the same-map {route.kind.title()} Cube route")


def committed_route(state, source, destination, entrance, *, gold_guid=None, blue_plan=None, random_plan=None):
    if gold_guid:
        entry = native_gold.ledger(state)["pending"]
        if (entry and source in native_gold.SOURCES and destination == GOLD_NEXUS and entrance == native_gold.ARRIVAL
                and entry == {"guid": gold_guid, "source": source, "destination": destination, "entrance": entrance}):
            return Travel("gold", gold_guid, source, destination, entrance)
    if blue_plan:
        entry = native_blue.ledger(state)["pending"]
        if (entry and entry == blue_plan and source == entry["source"] and destination == entry["destination"]
                and entrance == "Bed"):
            return Travel("blue", entry["guid"], source, destination, entrance, entry["bed"])
    if random_plan and (module := DRAW_CUBES.get(random_plan[0])):
        entry = module.ledger(state)["pending"]
        if (entry and entry == random_plan[1] and source == entry["source"]
                and destination == entry["destination"] and entrance == module.ARRIVAL):
            return Travel(random_plan[0], entry["guid"], source, destination, entrance)
    return None

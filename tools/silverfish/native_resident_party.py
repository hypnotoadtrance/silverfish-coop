"""Scoped stock down and revive state for the resident co-op runtime."""

import asyncio
from contextlib import nullcontext
from dataclasses import dataclass
import math
import time
import uuid

from . import party
from .content_paths import actor_package
from .native_map_preflight import valid_campaign_package
from .resident_projection_retry import projection_binding


VISIT_ROW = "native-resident-party-visit"
GUEST_ROW = "native-resident-party-guest"
CASUALTY_ROW = "native-resident-party-casualty"
CASUALTIES = "native_resident_party_casualties"
FATAL = b"native-resident-party-fatal\t"
PRESS = b"native-resident-party-revive-input\t"
FRAME = "native_resident_party"
HOST_PROJECT = "native-resident-party-host-project"
GUEST_PROJECT = "native-resident-party-guest-project"
MARKERS = "native-resident-party-markers"
PROJECT_REPLY = "native-resident-party-reply"
REVIVE = "native-resident-party-revive"
RETRY_DELAY = .25
MARKER_HEARTBEAT = .65
MARKER_LIMIT = 4


def serial(value):
    if not isinstance(value, str) or not value.isdecimal() or len(value) > 16:
        return None
    number = int(value)
    return number if 0 < number < 2**53 and str(number) == value else None


def token(value):
    return isinstance(value, str) and party.REQUEST_ID.fullmatch(value) is not None


def character(value):
    if value == "host":
        return True
    try:
        return isinstance(value, str) and str(uuid.UUID(value)) == value
    except ValueError:
        return False


def body(value, area=None):
    if not isinstance(value, str) or not value.startswith("Player_FP_C "):
        return False
    package = actor_package(value.partition(" ")[2])
    return package is not None and (area is None or package == area)


def player_id(value):
    return type(value) is int and 0 <= value <= 2**31 - 1


def parse_player_id(value):
    if value.isascii() and value.isdecimal() and len(value) <= 10:
        number = int(value)
        if str(number) == value and player_id(number):
            return number
    return None


def parse_casualty(fields, area):
    if len(fields) != 3 or not valid_campaign_package(area) or not body(fields[1], area):
        return None
    value = parse_player_id(fields[2])
    return (fields[1], value) if value is not None else None


def _fields(raw, name, count):
    try:
        fields = raw.decode("utf-8").split("\t")
    except UnicodeDecodeError:
        return None
    return fields[1:] if len(fields) == count and fields[0] == name.decode().rstrip("\t") else None


def parse_press(raw):
    fields = _fields(raw, PRESS, 8)
    if fields:
        area, save, visit, sequence, pawn, target, injury = fields
        if (body(pawn, area) and token(save) and (serial(visit) or token(visit)) and serial(sequence)
                and (player := parse_player_id(target)) is not None and serial(injury)):
            return area, save, visit, sequence, pawn, player, injury
    return None


def parse_fatal(raw):
    fields = _fields(raw, FATAL, 7)
    if fields:
        area, save, visit, sequence, owner, pawn = fields
        if body(pawn, area) and token(save) and serial(visit) and serial(sequence) and character(owner):
            return area, save, visit, sequence, owner, pawn
    return None


def parse_reply(raw, request):
    fields = raw[:-1].split("\t") if raw.endswith("\n") and len(raw) <= 1024 else []
    if len(fields) != 6 or fields[:4] != [PROJECT_REPLY, "1", request[0], request[1]]:
        raise RuntimeError("The native party projection receipt did not identify its command")
    if fields[4] != "applied":
        raise RuntimeError(fields[5] or "The native party projection did not verify the stock state")
    if request[1] == HOST_PROJECT and tuple(request[7:10]) == ("0", "carry", "0"):
        if serial(fields[5]):
            return fields[5]
        raise RuntimeError("The native carry receipt did not identify the casualty")
    if fields[5] != "-":
        raise RuntimeError("The native party projection receipt contained an unexpected result")
    return True


@dataclass
class Casualty:
    pawn: str
    serial: str
    applied: str | None = None
    retry_at: float = 0.0


class HostRecovery:
    def __init__(self):
        self.visit = None
        self.casualties = {}
        self.carry_retry = {}

    @staticmethod
    def current(host):
        game = host.last_game
        area, scope, visit = game.get("map"), game.get("save_scope"), game.get(VISIT_ROW)
        if (host.resident_native_host and not host.stopping and not host.transitioning
                and game.get("state") == "hosting" and valid_campaign_package(area) and token(scope) and serial(visit)):
            return area, scope, visit

    @staticmethod
    def pawns(host):
        return {"host": host.last_game.get("pawns", {}).get("local", {}).get("name"),
                **{owner: row["pawn"] for owner, row in host.native_recipients().items() if row.get("connected")}}

    @staticmethod
    def _operation(bridge, visit, kind, sequence):
        return uuid.uuid5(bridge.input_namespace, ":".join((*visit, kind, sequence))).hex

    @staticmethod
    def _carry_allowed(host):
        return not (host.party["wipe"] or host.party["pending_spawns"])

    def capture(self, host, bridge, rows):
        visit = self.current(host)
        if visit != self.visit:
            self.visit, self.casualties = visit, {}
            self.carry_retry.clear()
        if not visit:
            return
        pawns = self.pawns(host)
        for parsed in map(parse_fatal, rows):
            if not parsed or parsed[:3] != visit:
                continue
            *_, sequence, owner, pawn = parsed
            if pawns.get(owner) != pawn:
                continue
            prior = self.casualties.get(owner)
            if prior and prior.pawn == pawn and int(prior.serial) >= int(sequence):
                continue
            if host.party["players"].get(owner, {}).get("downed"):
                if self._carry_allowed(host):
                    self.casualties[owner] = Casualty(pawn, sequence)
                continue
            try:
                host.act("host", self._operation(bridge, visit, "down", sequence), "native-down", owner, 1000)
            except party.RuleError as error:
                host.control.event("native_resident_party_fatal_refused", reason=str(error), character=owner)
                continue
            self.casualties[owner] = Casualty(pawn, sequence)

    async def carry(self, host, bridge):
        visit = self.current(host)
        if visit is None or visit != self.visit or not self._carry_allowed(host):
            return
        downed = [owner for owner, player in host.party["players"].items() if player["downed"]]
        if not downed:
            return
        now = time.monotonic()
        pawns = self.pawns(host)
        for owner in sorted(downed, key=lambda owner: self.carry_retry.get(owner, (None, 0.0))[1]):
            pawn = pawns.get(owner)
            if not body(pawn, visit[0]):
                continue
            injury = self.casualties.get(owner)
            previous, retry_at = self.carry_retry.get(owner, (None, 0.0))
            if (injury and injury.pawn == pawn) or (previous == pawn and now < retry_at):
                continue
            self.carry_retry[owner] = pawn, now + RETRY_DELAY
            try:
                sequence = await bridge.command(HOST_PROJECT, *visit, owner, pawn, "0", "carry", "0",
                                                timeout=1, update_status=False)
                if not serial(sequence):
                    raise RuntimeError("The native carry receipt did not identify the casualty")
            except (OSError, RuntimeError, ValueError) as error:
                host.control.event("native_resident_party_carry_deferred", character=owner, reason=str(error))
                return
            if (self.current(host) == visit and self._carry_allowed(host)
                    and self.pawns(host).get(owner) == pawn and host.party["players"].get(owner, {}).get("downed")):
                self.casualties[owner] = Casualty(pawn, sequence, applied="downed")
                self.carry_retry.pop(owner, None)
                host.control.event("native_resident_party_carried", character=owner, map=visit[0],
                                   pawn=pawn, sequence=int(sequence))
            return

    async def project(self, host, bridge):
        visit = self.current(host)
        if visit is None or visit != self.visit:
            return
        pawns = self.pawns(host)
        for owner, injury in tuple(self.casualties.items()):
            player = host.party["players"].get(owner)
            if not player or pawns.get(owner) != injury.pawn:
                continue
            state = "downed" if player["downed"] else "standing"
            now = time.monotonic()
            if injury.applied == state or now < injury.retry_at:
                continue
            injury.retry_at = now + RETRY_DELAY
            health = 0 if player["downed"] else player["health"]
            try:
                await bridge.command(HOST_PROJECT, *visit, owner, injury.pawn, injury.serial, state, str(health),
                                     timeout=1, update_status=False)
            except (OSError, RuntimeError, ValueError) as error:
                host.control.event("native_resident_party_projection_deferred", character=owner, reason=str(error))
                continue
            if self.current(host) == visit:
                injury.applied = state

    def frame(self, host):
        if self.visit is None or self.current(host) != self.visit:
            return None
        rows = []
        observers = {}
        native_ids = host.last_game.get(CASUALTIES, {})
        pawns = self.pawns(host)
        for owner, wound in self.casualties.items():
            player = host.party["players"].get(owner)
            if player and pawns.get(owner) == wound.pawn:
                state = "downed" if player["downed"] else "standing"
                if wound.applied == state:
                    rows.append([owner, wound.pawn, int(wound.serial), player["downed"], player["health"]])
                    if player["downed"] and player_id(value := native_ids.get(wound.pawn)):
                        observers[owner] = value
        return {"session": host.control.generation, "epoch": host.zone_epoch, "map": self.visit[0],
                "rows": rows, "observers": observers}

    def revive(self, host, actor, operation, epoch, target, casualty_serial):
        visit = self.current(host)
        if visit is None or visit != self.visit or epoch != host.zone_epoch:
            raise party.RuleError("native_resident_party_visit_unavailable")
        if not character(target) or not serial(casualty_serial):
            raise party.RuleError("target_not_revivable")
        if not token(operation):
            raise party.RuleError("invalid_operation_id")
        prior = next((entry for entry in host.party["receipts"].get(actor, [])
                      if entry["id"] == operation), None)
        if prior:
            chosen = prior["request"][1]
            if prior["result"].get("effect") != "revive" or target != chosen:
                raise party.RuleError("operation_id_conflict")
            return host.act(actor, operation, "interact", chosen)
        pawns = host.authoritative_pawns(host.roles())
        names = self.pawns(host)
        origin = pawns.get(actor)
        if not origin or not names.get(actor):
            raise party.RuleError("actor_unavailable")
        injury, position = self.casualties.get(target), pawns.get(target)
        if (target == actor or injury is None or injury.serial != casualty_serial or position is None
                or names.get(target) != injury.pawn or position["map"] != origin["map"]
                or injury.applied != "downed" or not host.party["players"].get(target, {}).get("downed")
                or math.dist(position["location"], origin["location"]) > party.INTERACT_RANGE):
            raise party.RuleError("no_downed_teammate_in_range")
        return host.act(actor, operation, "interact", target)

    def host_presses(self, host, bridge, records):
        visit = self.current(host)
        if not visit or visit != self.visit:
            return
        host_pawn = self.pawns(host)["host"]
        observers = self.frame(host)["observers"]
        for row in map(parse_press, records):
            if row and row[:3] == visit and row[4] == host_pawn:
                targets = [owner for owner, player in observers.items() if player == row[5]]
                if len(targets) != 1:
                    continue
                target, = targets
                operation = self._operation(bridge, visit, "revive", row[3])
                try:
                    self.revive(host, "host", operation, host.zone_epoch, target, row[6])
                except party.RuleError:
                    continue


class GuestRecovery:
    def __init__(self):
        self.applied = None
        self.retry = None
        self.markers = None
        self.markers_retry_at = 0.0
        self.pending_revives = {}

    async def close(self):
        pending = tuple(self.pending_revives.values())
        self.pending_revives.clear()
        for task in pending:
            task.cancel()
        await asyncio.gather(*pending, return_exceptions=True)

    @staticmethod
    def current(client):
        visit = client.stock_interaction_scope()
        frame = client.gameplay.get(FRAME)
        save = client.last_game.get("save_scope")
        if (not visit or not client.last_game.get(GUEST_ROW) or not token(save) or not isinstance(frame, dict)
                or (frame.get("session"), frame.get("epoch"), frame.get("map")) != visit[:3]
                or time.monotonic() - client.gameplay_seen >= 3):
            return None
        rows = frame.get("rows")
        if not isinstance(rows, list) or len(rows) > 5:
            return None
        parsed = []
        for row in rows:
            if not isinstance(row, list) or len(row) != 5:
                return None
            owner, pawn, sequence, downed, health = row
            if (not character(owner) or not body(pawn, visit[2]) or type(sequence) is not int or not 0 < sequence < 2**53
                    or type(downed) is not bool or type(health) not in (int, float) or not 0 <= health <= 1e6
                    or downed != (health == 0) or any(item[0] == owner for item in parsed)):
                return None
            parsed.append((owner, pawn, sequence, downed, health))
        return (*visit, save), parsed

    @staticmethod
    def observers(client, rows):
        observers = client.gameplay[FRAME].get("observers", {})
        downed = {owner for owner, _, _, injured, _ in rows if injured}
        if (not isinstance(observers, dict) or observers.keys() - downed or
                not all(player_id(value) for value in observers.values()) or
                len(set(observers.values())) != len(observers)):
            return {}
        return observers

    async def project(self, client):
        current = self.current(client)
        if current is None:
            return
        (session, epoch, area, pawn, save), rows = current
        local = next((row for row in rows if row[0] == client.invite.get("character_id")), None)
        if local is None:
            return
        _, _, sequence, downed, health = local
        visit = session, epoch, area, pawn
        binding = projection_binding(client, visit)
        if binding is None:
            return
        key = binding, sequence, downed
        now = time.monotonic()
        if self.applied == key or (self.retry and self.retry[0] == binding and now < self.retry[1]):
            return
        self.retry = binding, now + RETRY_DELAY
        try:
            await client.bridge.command(GUEST_PROJECT, session, epoch, area, save, pawn, str(sequence),
                                        "downed" if downed else "standing", str(health), timeout=1, update_status=False)
        except (OSError, RuntimeError, ValueError) as error:
            if projection_binding(client, visit) == binding:
                client.control.event("native_resident_party_projection_deferred", reason=str(error))
            return
        if projection_binding(client, visit) == binding:
            self.applied = key

    async def observe_casualties(self, client):
        current = self.current(client)
        if current is None:
            self.markers = None
            return
        visit, rows = current
        viewer = client.invite.get("character_id")
        observers = self.observers(client, rows)
        players = tuple(sorted((observers[owner], sequence) for owner, _, sequence, injured, _ in rows
                               if injured and owner in observers and owner != viewer))
        if len(players) > MARKER_LIMIT:
            return
        binding = projection_binding(client, visit[:4])
        if binding is None:
            return
        key = binding, players
        now = time.monotonic()
        if self.markers is None and not players:
            return
        if self.markers == key and (not players or now < self.markers_retry_at):
            return
        if self.markers is not None and self.markers[0] != binding and not players:
            self.markers = None
            return
        # Publish immediately on change and refresh the lease only while anyone is down.
        self.markers = key
        self.markers_retry_at = now + MARKER_HEARTBEAT
        session, epoch, area, pawn, save = visit
        try:
            await client.bridge.command(MARKERS, session, epoch, area, save, pawn,
                                        ",".join(f"{player}:{injury}" for player, injury in players) or "-", timeout=.18,
                                        update_status=False, skip_if_busy=True)
        except (OSError, RuntimeError, ValueError):
            if not players and self.markers == key:
                # Native expiry will remove a marker if the clear was missed.
                self.markers = None

    async def presses(self, client, read_presses, *, retryable):
        for key, task in tuple(self.pending_revives.items()):
            if task.done():
                del self.pending_revives[key]
                await task
        # Keep completed holds in the native queue while the pawn or the
        # authoritative casualty frame is briefly unavailable.
        current = self.current(client)
        if current is None:
            return
        (session, epoch, area, pawn, save), rows = current
        viewer = client.invite.get("character_id")
        observers = self.observers(client, rows)
        targets = {observers[owner]: (owner, sequence) for owner, _, sequence, downed, _ in rows
                   if downed and owner in observers and owner != viewer}
        if not targets:
            return
        for press in map(parse_press, read_presses()):
            if not press or press[:3] != (area, save, epoch) or press[4] != pawn:
                continue
            if (matched := targets.get(press[5])) is None:
                continue
            owner, injury = matched
            if press[6] != str(injury):
                continue
            scope = session, epoch, area, pawn
            key = scope, save, owner, injury
            if key in self.pending_revives:
                continue
            if len(self.pending_revives) == MARKER_LIMIT:
                break
            operation = uuid.uuid5(client.bridge.input_namespace, f"{session}:{epoch}:{save}:revive:{press[3]}").hex
            self.pending_revives[key] = asyncio.create_task(
                self.report_revive(client, scope, save, operation, f"{epoch}@{owner}@{injury}", retryable))

    async def report_revive(self, client, scope, save, operation, target, retryable):
        try:
            await client.request_resident_stock_outcome(
                scope, save, REVIVE, operation, target, slots=nullcontext(), retryable=retryable)
        except (OSError, RuntimeError, ValueError) as error:
            if client._same_stock_input_visit(scope, save):
                client.control.event("native_resident_party_revive_refused", reason=str(error))

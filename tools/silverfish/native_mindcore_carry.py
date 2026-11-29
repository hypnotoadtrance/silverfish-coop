"""Transport exact Data Silo carry edges and authenticated carrier samples."""

from contextlib import suppress
from dataclasses import dataclass
import math
import re
import time
import uuid

from . import native_mindcore as core, party
from .native_mindcore_view import valid_pawn


ACTION = "native-mindcore-carry"
RESIDENT = "native-resident-mindcore-carry"
RESIDENT_LEASE = "native-resident-mindcore-guest-lease"
RESIDENT_INPUT = b"native-resident-mindcore-carry-toggle\t"
_AIM_DEFERRED = "native_mindcore_carry_aim_deferred"
FIXTURE = "native-mindcore-guest-carry-fixture"
APPROACH_FIXTURE = "native-mindcore-carry-guest-approach"
AUTHORITY_TAG = "native-mindcore-authority-carry"
AUTHORITY = "native_mindcore_authority_carry"
CAPABILITY_TAG = "native-mindcore-carry-capability"
CAPABILITY = "native_mindcore_carry_capability"
VIEW_TAG = "native-mindcore-guest-carry"
VIEW = "native_mindcore_guest_carry"
VIEW_SCOPE_TAG = "native-mindcore-carry-view-scope"
VIEW_SCOPE = "native_mindcore_carry_view_scope"
AIM_TAG = "native-mindcore-carry-aim"
AIM = "native_mindcore_carry_aim"
INPUT = "native-mindcore-carry-input.tsv"
VIEW_LEASE = "native-mindcore-carry-heartbeat"
AUTHORITY_AIM = "native-mindcore-authority-aim.tsv"
PUBLIC = "native_mindcore_carry"
_TOKEN = re.compile(r"[a-f0-9]{32}")
_SERIAL = re.compile(r"[1-9][0-9]{0,15}")
_ANGLE = re.compile(r"-?(?:0|[1-9][0-9]{0,2})(?:\.[0-9]{1,4})?")
_COORDINATE = re.compile(r"-?(?:0|[1-9][0-9]{0,7})(?:\.[0-9]{1,4})?")
_REASON = re.compile(r"[a-z0-9_]{1,96}")
_STATES = {"held", "released", "mount_released", "failure"}
_GAMEPLAY_FRESH_FOR = 2.0
_NATIVE_HOLD_FOR = 2.0
_GRIP_RANGE = 375.0
_GRIP_OUT_OF_RANGE = "native_mindcore_carry_grip_out_of_range"


def token(value):
    return isinstance(value, str) and _TOKEN.fullmatch(value) is not None and value != "0" * 32


def serial(value):
    if not isinstance(value, str) or not _SERIAL.fullmatch(value) or int(value) >= 2**53:
        raise ValueError("Invalid Core carry sequence")
    return int(value)


def angles(pitch, yaw):
    if not all(isinstance(value, str) and _ANGLE.fullmatch(value) for value in (pitch, yaw)):
        raise ValueError("Invalid Core camera angles")
    pitch, yaw = float(pitch), float(yaw)
    if not -89.9 <= pitch <= 89.9 or not -180 <= yaw <= 180:
        raise ValueError("Core camera angles are out of bounds")
    return pitch, yaw


def _valid_position(position):
    return (isinstance(position, (list, tuple)) and len(position) == 3
            and all(type(value) in (int, float) and -10_000_000 <= value <= 10_000_000 for value in position))


def _grip_position(fields):
    if len(fields) != 3 or not all(isinstance(value, str) and _COORDINATE.fullmatch(value) for value in fields):
        raise ValueError("Invalid Core grip position")
    position = tuple(float(value) for value in fields)
    if not _valid_position(position):
        raise ValueError("Core grip position is out of bounds")
    return position


def parse_authority(fields):
    if len(fields) not in (10, 13):
        raise ValueError("Invalid authoritative Core carry report")
    tag, area, actor, pawn, lease, state, number, reason, pitch, yaw = fields[:10]
    if ((tag, area, actor) != (AUTHORITY_TAG, core.MAP, core.CORE) or not valid_pawn(pawn)
            or not token(lease) or state not in _STATES or not _REASON.fullmatch(reason)):
        raise ValueError("Invalid authoritative Core carry report")
    pitch, yaw = angles(pitch, yaw)
    observed = dict(pawn=pawn, core=actor, lease=lease, state=state, sequence=serial(number), reason=reason,
                    pitch=pitch, yaw=yaw)
    if len(fields) == 13:
        observed["grip_position"] = _grip_position(fields[10:])
    return observed


def _guest_scope(fields):
    area, pawn, actor, session, epoch = fields
    if (area, actor) != (core.MAP, core.CORE) or not valid_pawn(pawn) or not token(session) or not token(epoch):
        raise ValueError("Invalid local Core carry scope")
    return pawn, session, epoch


def parse_view(fields):
    if len(fields) != 7 or fields[0] != VIEW_TAG or fields[6] not in ("ready", "held"):
        raise ValueError("Invalid local Core carry view")
    pawn, session, epoch = _guest_scope(fields[1:6])
    return dict(pawn=pawn, session=session, epoch=epoch, state=fields[6])


def parse_aim(fields):
    if len(fields) not in (9, 12) or fields[0] != AIM_TAG:
        raise ValueError("Invalid local Core camera report")
    pawn, session, epoch = _guest_scope(fields[1:6])
    pitch, yaw = angles(*fields[7:9])
    observed = dict(pawn=pawn, session=session, epoch=epoch, sequence=serial(fields[6]), pitch=pitch, yaw=yaw)
    if len(fields) == 12:
        observed["grip_position"] = _grip_position(fields[9:])
    return observed


def parse_view_scope(fields):
    if (len(fields) != 3 or fields[:2] != [VIEW_SCOPE_TAG, core.MAP]
            or fields[2] not in {"world", "driver", "pawn", "dead", "downed", "loading", "menu", "local_hold", "camera", "replicated_core",
                                 "core_mesh", "cradle", "quiet_cradle", "mounted", "lease", "input", "aim", "bridge_call"}):
        raise ValueError("Invalid local Core carry scope report")
    return fields[2]


def parse_input(fields):
    if (len(fields) != 11 or fields[0] != "native-mindcore-carry-toggle" or fields[7] not in ("grab", "release")
            or fields[8] not in ("interact", "pickup")):
        raise ValueError("Invalid local Core carry input")
    pawn, session, epoch = _guest_scope(fields[2:7])
    return (serial(fields[1]), (pawn, session, epoch), fields[7], fields[8], angles(*fields[9:11]))


def parse_resident_input(record):
    from .native_inventory_layout import scoped_input

    if not (fields := scoped_input(record, RESIDENT_INPUT)):
        return None
    scope, number, body = fields
    parts = body.split("|")
    if (len(parts) != 4 or scope[3] != core.MAP or parts[0] not in ("grab", "release")
            or parts[1] not in ("interact", "pickup")):
        return None
    edge, source, *look = parts
    try:
        return scope, (number, (scope[4], scope[0], scope[1]), edge, source, angles(*look))
    except ValueError:
        return None


def parse_resident_reply(raw, request):
    rows = [line.split("\t") for line in raw[:-1].split("\n")] if len(raw) <= 2048 and raw.endswith("\n") else []
    if (len(request) not in (12, 13) or not rows or len(rows[0]) != 13
            or tuple(rows[0][:11]) != (RESIDENT + "-reply", "1", request[0], *request[2:10])
            or request[3] != core.MAP or not all(map(token, (request[2], request[6], request[7])))
            or not valid_pawn(request[5]) or not _REASON.fullmatch(rows[0][-1])):
        raise RuntimeError("The Core carry receipt did not match the requested stock seat")
    status, reason = rows[0][-2:]
    if status == "error" and len(rows) == 1:
        raise RuntimeError(reason)
    try:
        proof = parse_authority(rows[1]) if status == "accepted" and len(rows) == 2 else {}
        expected_state = {"grab": {"held"}, "hold": {"held"}, "release": {"released", "mount_released"}}
        if ((proof.get("pawn"), proof.get("lease"), proof.get("sequence")) == (request[5], request[7], serial(request[8]))
                and proof.get("state") in expected_state.get(request[9], ())):
            return {"state": "hosting", "map": core.MAP, AUTHORITY: proof}
    except ValueError:
        pass
    raise RuntimeError("The Core carry receipt did not verify the requested stock state")


def parse_capability(fields):
    if fields != [CAPABILITY_TAG, core.MAP, core.CORE]:
        raise ValueError("Invalid stock Core carry capability")
    return core.CORE


STATUS_ROWS = {
    AUTHORITY_TAG: (AUTHORITY, "hosting", parse_authority),
    CAPABILITY_TAG: (CAPABILITY, "hosting", parse_capability),
    VIEW_TAG: (VIEW, "connected", parse_view),
    VIEW_SCOPE_TAG: (VIEW_SCOPE, "connected", parse_view_scope),
    AIM_TAG: (AIM, "connected", parse_aim),
}


async def approach_fixture(host, bridge, character):
    from .native_mosby_tape import _scope

    pawn = _scope(host, character, core.MAP, guest_only=True)
    member = host.native_recipients()[character]
    if not host.fixtures or not host.mindcore_carry or not host.mindcore_carry._available() or host.mindcore_carry.holder:
        raise party.RuleError("The isolated guest Core approach is unavailable")
    alias, binding = host.role_pawn(member.get("role", "guest"))
    if not alias:
        raise party.RuleError("The isolated guest Core approach has no exact roster seat")
    # A floor position qualified by the stock listen-host Core approach in Data Silo.
    location = [714.39, -1467, 134.85]
    frame = await bridge.restore(alias, {"location": location}, binding=binding)
    moved = frame.get("pawns", {}).get(alias, {})
    observed = moved.get("location", ())
    if (frame.get("map") != core.MAP or moved.get("name") != pawn or len(observed) != 3
            or not all(type(axis) in (int, float) and math.isfinite(axis) for axis in observed)
            or math.dist(observed, location) > 15):
        raise RuntimeError("The exact staged guest did not reach the loose Core")
    host.last_game, host.last_seen = frame, time.monotonic()
    return {"pawn": pawn, "map": core.MAP, "location": observed}


@dataclass(frozen=True)
class Request:
    epoch: str
    lease: str
    edge: str
    sequence: int
    aim: tuple[float, float] | None = None
    grip_position: tuple[float, float, float] | None = None

    @classmethod
    def parse(cls, target):
        values = target.split("@") if isinstance(target, str) and len(target) <= 160 else []
        if len(values) not in (4, 6, 9):
            raise ValueError("Invalid Core carry request")
        epoch, lease, edge, number, *payload = values
        if (not token(epoch) or not token(lease)
                or len(payload) not in {"drop": (0,), "grab": (2,), "aim": (2, 5)}.get(edge, ())):
            raise ValueError("Invalid Core carry request")
        aim = angles(*payload[:2]) if payload else None
        grip_position = _grip_position(payload[2:]) if len(payload) == 5 else None
        return cls(epoch, lease, edge, serial(number), aim, grip_position)

    def target(self):
        values = (self.epoch, self.lease, self.edge, str(self.sequence))
        payload = (*(self.aim or ()), *(self.grip_position or ()))
        return "@".join((*values, *(f"{value:.3f}" for value in payload)))


@dataclass
class Holder:
    character: str
    pawn: str
    epoch: str
    token: str
    sequence: int
    renewed_at: float
    revoked: bool = False


class Authority:
    def __init__(self, host):
        self.host, self.bridge = host, None
        self.holder = None
        self.spent = {}
        self.closing = False

    def _available(self):
        host = self.host
        game = host.last_game
        scene = game.get(core.SCENE, {})
        return (self.bridge is not None and not (host.stopping or host.transitioning or host.native_checkpoint_unsafe
                                                 or host.party.get("wipe"))
                and (game.get("state"), game.get("map"), game.get(CAPABILITY)) == ("hosting", core.MAP, core.CORE)
                and (self.resident or game.get(core.REPLICATION, {}).get("state") == "active")
                and (scene.get("status"), scene.get("installed")) == (0, False)
                and time.monotonic() - host.last_seen < 2)

    @property
    def resident(self):
        return getattr(self.host, "resident_native_host", False)

    def _pawn(self, character):
        if not self._available():
            return None
        player = self.host.party["players"].get(character, {})
        member = self.host.native_recipients().get(character, {})
        if (not player or player.get("downed") or character in self.host.party.get("pending_spawns", {})
                or not member.get("connected") or not valid_pawn(member.get("pawn"))):
            return None
        return member["pawn"]

    def public(self):
        if self.host.last_game.get("map") != core.MAP:
            return None
        holder = self.holder
        return {"state": "held" if holder else "ready" if self._available() else "unavailable",
                "holder": holder.character if holder else None}

    def _remove_aim(self):
        if self.bridge is not None and not self.resident:
            with suppress(OSError):
                (self.bridge.directory / AUTHORITY_AIM).unlink(missing_ok=True)

    def _forget(self):
        self.holder = None
        self._remove_aim()

    def close(self):
        self._forget()

    def maintain(self):
        holder = self.holder
        row = self.host.last_game.get(AUTHORITY, {})
        if row.get("state") == "failure":
            if self.resident:
                if holder:
                    self.host.control.event("native_mindcore_carry_release_warning", reason=row["reason"])
                    self._forget()
                return
            self.host.native_checkpoint_unsafe = self.host.stopping = True
            raise RuntimeError("The stock Core carry could not be released safely")
        if not holder or self.closing:
            return
        if row.get("lease") == holder.token and row.get("state") in {"released", "mount_released"}:
            self.host.control.event("native_mindcore_carry_finished", character_id=holder.character,
                                    state=row["state"], reason=row["reason"])
            self._forget()
        elif self.host.zone_epoch != holder.epoch or self.host.last_game.get("map") != core.MAP:
            self._forget()
        elif self.resident and time.monotonic() - holder.renewed_at >= _NATIVE_HOLD_FOR:
            self._forget()
        elif self._pawn(holder.character) != holder.pawn and not holder.revoked:
            holder.revoked = True
            # The native lease has its own deadline even if the coordinator stalls.
            self._remove_aim()

    def aim(self, character, request):
        from .runtime import write_text

        holder = self.holder
        if (not holder or holder.revoked or self.closing or (character, request.epoch, request.lease) !=
                (holder.character, holder.epoch, holder.token) or request.epoch != self.host.zone_epoch
                or self._pawn(character) != holder.pawn or request.sequence <= holder.sequence
                or time.monotonic() - holder.renewed_at >= 1.7):
            return {"ok": False, "error": "native_mindcore_carry_aim_expired"}
        grip = request.grip_position
        if grip is not None:
            alias = self.host.native_recipients().get(character, {}).get("alias")
            pawn = self.host.last_game.get("pawns", {}).get(alias, {})
            origin = pawn.get("location")
            if (pawn.get("name") != holder.pawn or not _valid_position(origin) or not _valid_position(grip)
                    or math.dist(origin, grip) > _GRIP_RANGE):
                return {"ok": False, "error": _GRIP_OUT_OF_RANGE}
        if self.resident:
            if grip is None:
                return {"ok": False, "error": _GRIP_OUT_OF_RANGE}
            return self._resident_aim(holder, request)
        payload = "\t".join(f"{value:.3f}" for value in (*request.aim, *(grip or ())))
        try:
            write_text(self.bridge.directory / AUTHORITY_AIM,
                       f"1\t{holder.token}\t{request.sequence}\t{payload}\n", newline="\n")
        except OSError:
            return {"ok": False, "error": "native_mindcore_carry_aim_unavailable"}
        holder.sequence, holder.renewed_at = request.sequence, time.monotonic()
        return {"ok": True}

    async def _resident_command(self, holder, request, edge, *, replaceable=False):
        scope = self.host.last_game.get("save_scope")
        if not token(scope) or self.host.zone_epoch != holder.epoch or self.host.last_game.get("map") != core.MAP:
            raise RuntimeError("native_mindcore_carry_scope_changed")
        pitch, yaw = request.aim or (0., 0.)
        grip = (",".join(f"{value:.3f}" for value in request.grip_position),) if request.grip_position else ()
        return await self.bridge.command(RESIDENT, scope, core.MAP, holder.character, holder.pawn,
                                         holder.epoch, holder.token, str(request.sequence), edge,
                                         f"{pitch:.3f}", f"{yaw:.3f}", *grip, timeout=.18 if replaceable else 2,
                                         update_status=False, skip_if_busy=replaceable)

    async def _resident_aim(self, holder, request):
        from .local_bridge import LocalCommandNotSubmitted

        try:
            frame = await self._resident_command(holder, request, "hold", replaceable=True)
            self._receipt(frame, holder, request, {"held"})
        except (LocalCommandNotSubmitted, TimeoutError):
            return {"ok": False, "error": _AIM_DEFERRED}
        except (OSError, ValueError, RuntimeError) as error:
            return {"ok": False, "error": str(error)}
        if self.holder is holder and holder.sequence < request.sequence:
            holder.sequence, holder.renewed_at = request.sequence, time.monotonic()
        return {"ok": True}

    async def _grab(self, holder, request):
        if self.resident:
            frame = await self._resident_command(holder, request, "grab")
            return self._receipt(frame, holder, request, {"held"})
        aim = tuple(f"{value:.3f}" for value in request.aim)
        try:
            frame = await self.bridge.command(ACTION, holder.pawn, holder.token, "grab", str(request.sequence), *aim,
                                              timeout=4)
        except RuntimeError as error:
            if str(error).startswith("mutation_unverified_"):
                self.host.native_checkpoint_unsafe = self.host.stopping = True
            raise
        self.host.last_game, self.host.last_seen = frame, time.monotonic()
        return self._receipt(frame, holder, request, {"held"})

    def _receipt(self, frame, holder, request, wanted):
        row = frame.get(AUTHORITY, {})
        if ((frame.get("state"), frame.get("map"), row.get("pawn"), row.get("lease"), row.get("sequence"))
                != ("hosting", core.MAP, holder.pawn, holder.token, request.sequence)
                or row.get("state") not in wanted):
            raise RuntimeError("Stock Core carry did not return the exact authoritative receipt")
        return row

    async def _drop(self, holder, request):
        from .runtime import write_text

        if self.resident:
            frame = await self._resident_command(holder, request, "release")
            return self._receipt(frame, holder, request, {"released", "mount_released"})
        write_text(self.bridge.directory / AUTHORITY_AIM,
                   f"1\t{holder.token}\t{request.sequence}\tdrop\n", newline="\n")
        frame = await self.bridge.wait_for(
            lambda frame: ((row := frame.get(AUTHORITY, {})).get("lease"), row.get("pawn"))
            == (holder.token, holder.pawn) and row.get("state") in {"released", "mount_released", "failure"},
            timeout=2)
        row = frame[AUTHORITY]
        if row["state"] == "failure":
            self.host.native_checkpoint_unsafe = self.host.stopping = True
            raise RuntimeError(row["reason"])
        return self._receipt(frame, holder, request, {"released", "mount_released"})

    async def release_authenticated(self, character, request):
        try:
            return {"ok": True, **await self.operate(character, request)}
        except (OSError, ValueError, RuntimeError) as error:
            return {"ok": False, "error": str(error)}

    async def operate(self, character, request):
        if request.epoch != self.host.zone_epoch or self.closing:
            raise party.RuleError("native_mindcore_carry_scope_changed")
        if request.edge == "grab":
            pawn = self._pawn(character)
            if not pawn or self.holder or request.lease in self.spent:
                raise party.RuleError("native_mindcore_carry_unavailable")
            self.spent[request.lease] = None
            if len(self.spent) > 256:
                self.spent.pop(next(iter(self.spent)))
            holder = Holder(character, pawn, request.epoch, request.lease, request.sequence, time.monotonic())
            row = await self._grab(holder, request)
            holder.renewed_at = time.monotonic()
            self.holder = holder
        else:
            holder = self.holder
            if (not holder or (character, request.lease) != (holder.character, holder.token)
                    or holder.epoch != request.epoch):
                raise party.RuleError("native_mindcore_carry_not_holder")
            if request.sequence <= holder.sequence:
                raise party.RuleError("native_mindcore_carry_stale_sequence")
            self.closing = True
            try:
                row = await self._drop(holder, request)
            finally:
                self.closing = False
                self._forget()
        self.host.control.event("native_mindcore_carry_action", character_id=character, edge=request.edge,
                                sequence=row["sequence"], state=row["state"])
        return {PUBLIC: {"state": row["state"], "sequence": row["sequence"]}}


class GuestInput:
    def __init__(self, client):
        self.client = client
        self.scope = self.lease = None
        self.sequence = self.sample_sequence = self.input_sequence = self.offset = 0
        self.heartbeat_at = self.aim_at = 0.0
        self.held_since = self.last_renewal_at = 0.0
        self.holder_seen = False
        self.heartbeat_state = "ready"

    @property
    def resident(self):
        return getattr(self.client.bridge, "resident_guest_native_status", False)

    def close(self):
        if self.scope and not self.resident:
            with suppress(OSError):
                (self.client.bridge.directory / VIEW_LEASE).unlink(missing_ok=True)
        self.scope = self.lease = None
        self.heartbeat_at = self.last_renewal_at = 0.0
        self.heartbeat_state = "ready"

    def _events(self):
        if self.resident:
            game = self.client.last_game
            for scope, event in self.client.bridge.resident_mindcore_inputs():
                if scope[2] == game.get("save_scope") and event[1] == self.scope:
                    yield event
            return
        try:
            with (self.client.bridge.directory / INPUT).open("rb") as stream:
                stream.seek(self.offset)
                batch = stream.read(4096)
        except OSError:
            return
        end = batch.rfind(b"\n") + 1
        self.offset += end or (len(batch) if len(batch) == 4096 else 0)
        for line in batch[:end].splitlines():
            try:
                event = parse_input(line.decode("ascii").split("\t"))
            except ValueError:
                continue
            if event[0] > self.input_sequence:
                self.input_sequence = event[0]
                yield event

    def _scope(self, active):
        client = self.client
        row = client.gameplay.get(PUBLIC, {})
        pawn = client.last_game.get("pawns", {}).get("local", {}).get("name")
        member = client.gameplay.get("players", {}).get(client.viewer_role, {})
        if (active and client.transport.connected and client.transport.game_access
                and (client.last_game.get("state"), client.last_game.get("map"), client.expected_zone)
                == ("connected", core.MAP, core.MAP)
                and valid_pawn(pawn) and token(client.host_session) and token(client.zone_epoch)
                and row.get("state") in {"ready", "held"} and not client.gameplay.get("wipe")
                and member.get("character_id") == client.invite["character_id"] and member.get("downed") is False
                and row.get("holder") in (None, client.invite["character_id"])):
            return pawn, client.host_session, client.zone_epoch
        return None

    async def _heartbeat(self, now):
        from .runtime import write_text

        pawn, session, epoch = self.scope
        state = "held" if self.lease else "ready"
        if self.resident:
            from .local_bridge import LocalCommandNotSubmitted

            if state == self.heartbeat_state == "ready":
                return
            save = self.client.last_game.get("save_scope")
            if not token(save) or self.client.stock_interaction_scope() != (session, epoch, core.MAP, pawn):
                raise RuntimeError("The Core carry heartbeat belongs to a prior visit")
            try:
                result = await self.client.bridge.command(RESIDENT_LEASE, core.MAP, epoch, f"{session}@{save}@{pawn}",
                                                          state, timeout=.18, update_status=False, skip_if_busy=True)
            except (LocalCommandNotSubmitted, TimeoutError):
                self.heartbeat_at = now + .05
                return
            if result.get("pawn") != pawn or result.get("ack", {}).get("message") != state:
                raise RuntimeError("The Core carry heartbeat did not match the local pawn")
            self.heartbeat_state = state
            self.heartbeat_at = now + .4
            return
        write_text(self.client.bridge.directory / VIEW_LEASE,
                   f"1\t{int(time.time())}\t{session}\t{epoch}\t{pawn}\t{state}\n", newline="\n")
        self.heartbeat_at = now + .65

    async def _input(self, event):
        number, scope, edge, source, aim = event
        if scope != self.scope or self.lease and edge != "release" or not self.lease and edge != "grab":
            return
        client = self.client
        operation = uuid.uuid5(client.bridge.input_namespace, f"mindcore:{scope[1:]}:{number}").hex
        lease = self.lease or operation
        self.sequence = self.sequence + 1 if self.lease else 1
        request = Request(scope[2], lease, "drop" if self.lease else "grab", self.sequence, None if self.lease else aim)
        try:
            reply = await client.gameplay_action(ACTION, operation, request.target())
            result = reply.get(PUBLIC, {})
            if result.get("sequence") != self.sequence:
                raise RuntimeError("The host did not acknowledge the Core carry input")
            if request.edge == "grab" and result.get("state") == "held":
                self.lease = lease
                self.sample_sequence = client.last_game.get(AIM, {}).get("sequence", 0)
                self.held_since = self.last_renewal_at = time.monotonic()
                self.holder_seen = False
            elif request.edge == "drop" and result.get("state") in {"released", "mount_released"}:
                self.lease = None
            else:
                raise RuntimeError("The host did not verify the requested Core carry state")
            self.heartbeat_at = 0
            client.control.event("native_mindcore_guest_carry_input", edge=edge, source=source,
                                 native_sequence=number, result=result["state"])
        except (OSError, ValueError, RuntimeError) as error:
            if request.edge == "drop":
                self.lease = None
                self.heartbeat_at = 0
            client.control.event("native_mindcore_guest_carry_refused", edge=edge, source=source,
                                 native_sequence=number, reason=str(error))

    async def poll(self, active):
        game = self.client.last_game
        current = self._scope(active)
        now = time.monotonic()
        aim = game.get(AIM, {})
        aim_scope = (aim.get("pawn"), aim.get("session"), aim.get("epoch"))
        report = self.client.gameplay.get(PUBLIC, {})
        held = (report.get("state"), report.get("holder")) == ("held", self.client.invite["character_id"])
        gameplay_fresh = now - self.client.gameplay_seen < _GAMEPLAY_FRESH_FOR
        if not gameplay_fresh:
            if (current and current == self.scope and self.lease and self.holder_seen and held
                    and now - self.last_renewal_at < _NATIVE_HOLD_FOR):
                # Wait for fresh gameplay without extending the authority's native deadline.
                self.heartbeat_at = 0.0
                if current == aim_scope:
                    self.sample_sequence = max(self.sample_sequence, aim["sequence"])
                for _ in self._events():
                    pass
                return
            current = None
        if current != self.scope:
            if self.lease:
                self.client.control.event("native_mindcore_guest_carry_scope_ended", active=bool(active),
                                          view_scope=game.get(VIEW_SCOPE),
                                          gameplay_fresh=gameplay_fresh, public_state=report.get("state"))
            self.close()
            self.scope = current
        if self.lease:
            if (now - self.last_renewal_at >= _NATIVE_HOLD_FOR
                    or not held and (self.holder_seen or now - self.held_since > 1.5)):
                self.lease = None
                self.heartbeat_at = 0
            elif held:
                self.holder_seen = True
        try:
            if self.scope and self.heartbeat_at <= now:
                await self._heartbeat(now)
            for event in self._events():
                await self._input(event)
            if (self.lease and self.scope == aim_scope
                    and aim["sequence"] > self.sample_sequence and now >= self.aim_at):
                self.sample_sequence, self.aim_at = aim["sequence"], now + .12
                self.sequence += 1
                request = Request(self.scope[2], self.lease, "aim", self.sequence,
                                  (aim["pitch"], aim["yaw"]), aim.get("grip_position"))
                operation = uuid.uuid5(self.client.bridge.input_namespace, f"mindcore:{self.lease}:aim:{self.sequence}").hex
                try:
                    await self.client.gameplay_action(ACTION, operation, request.target())
                except ValueError as error:
                    if str(error) not in (_GRIP_OUT_OF_RANGE, _AIM_DEFERRED):
                        raise
                    # Let a fresh local sample retry without renewing the rejected pose.
                else:
                    self.last_renewal_at = time.monotonic()
            if self.scope and self.heartbeat_at <= now:
                await self._heartbeat(now)
        except (OSError, ValueError, RuntimeError) as error:
            self.client.control.event("native_mindcore_guest_carry_link_lost", reason=str(error))
            self.close()

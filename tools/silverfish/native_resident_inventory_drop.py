"""Settle whole and split stock inventory drops and reclaims in memory."""

from collections import OrderedDict
import asyncio
from dataclasses import dataclass, field
from enum import IntEnum
from hashlib import sha256
import base64
import json
import math
import re
import time

from . import native_guest_drop_record as record, native_inventory_grant, native_loot, native_pickup_audio, native_world_loot, party
from .authored_loot import valid_item_transform
from .link import DROP_POSE_FIELDS, DROP_POSE_SIZE, DROP_POSE_TAG
from .local_bridge import LocalCommandNotSubmitted


REPORT = "native-resident-inventory-drop"
ENEMY_REPORT = "native-resident-enemy-drop"
BURIED_REPORT = "native-resident-buried-drop"
CLAIM = "native-resident-inventory-reclaim"
RELEASE = "native-resident-inventory-drop-release"
MOTION = "native-resident-inventory-drop-motion"
COMMAND = "native-resident-drop-escrow"
CAPABILITY = "native_resident_stock_inventory_drops"
REPLY = COMMAND + "-reply"
PENDING = "native_resident_inventory_drop_pending"
INPUT = b"native-resident-inventory-drop-guest\t"
HOST_INPUT = b"native-resident-inventory-drop-host\t"
ENEMY_INPUT = b"native-resident-enemy-drop-host\t"
BURIED_INPUT = b"native-resident-buried-drop-host\t"
_HOST_ACTIONS = {HOST_INPUT: REPORT, ENEMY_INPUT: ENEMY_REPORT, BURIED_INPUT: BURIED_REPORT}
HOST_INPUTS = tuple(_HOST_ACTIONS)
_STOCK_BIRTHS = frozenset((ENEMY_REPORT, BURIED_REPORT))
MOTION_INPUT = b"native-resident-drop-motion-guest\t"
HOST_MOTION_INPUT = b"native-resident-drop-motion-host\t"
_POSE_MAX_AGE = .5
HOLD_TIMEOUT = 2.0
BODY_SETTLE_DELAY = .45
BODY_RETRY_DELAY = 1.0
BODY_BIND_ATTEMPTS = 3
MAX_REPORT_BYTES = 16 * 1024
ACTIONS = (REPORT, CLAIM)
_INTEGER = re.compile(r"-?(?:0|[1-9][0-9]{0,9})")


class DropRefused(party.RuleError):
    """The stock game returned an exact, terminal refusal."""


class Motion(IntEnum):
    SETTLED = 0
    MOVING = 1
    HELD = 2
    REPORT_HELD = 3  # In-memory native bridge only.
    REPORT_RELEASE = 4

    def pose(self):
        if self == Motion.REPORT_HELD:
            return Motion.HELD
        if self == Motion.REPORT_RELEASE:
            return Motion.MOVING
        return self


def encode_report(epoch, columns, area, *, buried=False, stock_birth=False):
    actor, guid, item, quantity, ammo, *payload = columns
    if len(payload) not in ((10, 11) if buried else (10, 12)) or not _INTEGER.fullmatch(quantity) or not _INTEGER.fullmatch(ammo):
        raise ValueError("Invalid stock drop capture")
    pose = list(map(float, payload[:9]))
    report = {"epoch": epoch, "actor": actor, "guid": guid, "class_path": item, "quantity": int(quantity),
              "magazine": int(ammo), "transform": {"position": pose[:3], "rotation": pose[3:6], "scale": pose[6:]},
              "typed": payload[9]}
    if len(payload) == 11:
        report["pickup_flag"] = payload[10]
    elif len(payload) == 12:
        source, remaining = payload[10:]
        if not _INTEGER.fullmatch(remaining):
            raise ValueError("Invalid stock split source")
        report["split"] = {"source": source, "remaining": int(remaining)}
    _validate_report(report, area, epoch, buried=buried, stock_birth=stock_birth)
    return json.dumps(report, separators=(",", ":"), ensure_ascii=False)


def _validate_report(report, area, epoch, *, buried=False, stock_birth=False):
    fields = {"epoch", "actor", "guid", "class_path", "quantity", "magazine", "transform", "typed"}
    if type(report) is dict:
        if "pickup_flag" in report and buried:
            fields.add("pickup_flag")
        if "split" in report and not buried:
            fields.add("split")
    if (type(report) is not dict or report.keys() != fields
            or report["epoch"] != epoch or not record.valid_id(epoch)
            or not isinstance(report["actor"], str) or "|" in report["actor"]
            or not record.valid_quantity(report["class_path"], report["quantity"])
            or not record.actor_matches(area, report["actor"], report["class_path"], streamed=stock_birth)
            or report["class_path"] in native_loot.CASH_RANGES
            or type(report["magazine"]) is not int or not -1 <= report["magazine"] < 2**31
            or not valid_item_transform(report["transform"])
            or not isinstance(report["typed"], str)
            or native_inventory_grant.parse_item(
                f'{report["guid"]}@{report["class_path"]}@{report["typed"]}')[3]):
        raise ValueError("Invalid stock drop outcome")
    if "pickup_flag" in fields and not record.pickup_flag_matches(
            area, report["class_path"], report["pickup_flag"], report["actor"]):
        raise ValueError("Invalid stock buried pickup flag")
    if "split" in fields:
        split = report["split"]
        if (type(split) is not dict or split.keys() != {"source", "remaining"}
                or not record.valid_guid(split["source"]) or split["source"] == report["guid"]
                or type(split["remaining"]) is not int or not 1 <= split["remaining"] <= 2**31 - 1 - report["quantity"]
                or report["magazine"] != report["quantity"]):
            raise ValueError("Invalid stock split source")
    return report


def parse_input(raw, area, *, host_epoch=None):
    if not raw.startswith(HOST_INPUTS if host_epoch else INPUT):
        return None
    try:
        tokens = raw.decode("utf-8").removesuffix("\n").split("\t")
        sequence = tokens[4 if host_epoch else 6]
        if not sequence.isascii() or not sequence.isdecimal() or not 0 < int(sequence) < 2**53:
            return None
        if host_epoch:
            _, scope, owner_map, pawn, _, *columns = tokens
            visit = None
        else:
            _, session, epoch, scope, owner_map, pawn, _, *columns = tokens
            if not record.valid_id(session) or not record.valid_id(epoch):
                return None
            visit = (session, epoch, area, pawn)
        if owner_map != area or not record.valid_id(scope) or not record.pawn_matches(area, pawn):
            return None
        report = encode_report(visit[1] if visit else host_epoch, columns, area,
                               buried=bool(host_epoch and raw.startswith(BURIED_INPUT)),
                               stock_birth=bool(host_epoch and raw.startswith((ENEMY_INPUT, BURIED_INPUT))))
        return visit, scope, pawn, int(sequence), report
    except (UnicodeError, ValueError, IndexError, TypeError):
        return None


def parse_host_input(raw, area, epoch):
    outcome = parse_input(raw, area, host_epoch=epoch)
    if outcome is not None:
        _, scope, pawn, sequence, report = outcome
        kind = next(action for prefix, action in _HOST_ACTIONS.items() if raw.startswith(prefix))
        return kind, scope, pawn, sequence, report
    return None


def parse_reply(raw, request):
    rows = [line.split("\t") for line in raw[:-1].split("\n")] if (
        len(raw) <= native_inventory_grant.MAX_ITEM_BYTES + 1024 and raw.endswith("\n")) else []
    if not rows or len(rows[0]) != 9 or len(rows) > 3:
        raise RuntimeError("The stock drop reply was malformed")
    head = rows[0]
    if (head[:4] != [REPLY, "1", request[0], request[2]] or head[5:7] != list(request[5:7])
            or head[7] not in ("accepted", "error")):
        raise RuntimeError("The stock drop reply did not match the request")
    status = head[8]
    if head[7] == "error":
        if (len(rows) != 1 or not status or status.startswith("mutation_unverified_")
                or status == "native_drop_split_waiting_source"):
            raise RuntimeError(status or "The stock drop result was unverified")
        raise DropRefused(status)
    result = {"map": head[4], "status": status}
    if request[2] == "adopt" and status == "adopted" and len(rows) == 1:
        return result
    if request[2] == "bind" and status == "bound" and len(rows) == 2:
        tag, reference = rows[1] if len(rows[1]) == 2 else ("", "")
        if tag == "native-stock-drop-reference" and reference.isascii() and reference.isdecimal() and 0 < int(reference) <= 65535:
            return {**result, "reference": int(reference)}
        raise RuntimeError("The stock drop binding did not return its body reference")
    if (request[2] != "claim" or status not in ("claimed", "already_claimed", "merged") or len(rows) < 2
            or len(rows[1]) != 3 or rows[1][0] != native_inventory_grant.PICKUP_TAG):
        raise RuntimeError("The stock drop claim did not return its exact typed item")
    result[native_inventory_grant.PICKUP] = {"guid": rows[1][1], "text": rows[1][2]}
    if status == "merged" and len(rows) == 3:
        if rows[2][0] != "native-loot-stack-merge":
            raise RuntimeError("The stock drop claim did not verify its merge")
        result["merge"] = native_loot.parse_stack_merge(rows[2][1:])
    elif len(rows) != 2 or status == "merged":
        raise RuntimeError("The stock drop claim did not verify its merge")
    return result


def parse_motion(raw, area, *, host_epoch=None):
    try:
        tokens = raw.decode("ascii").removesuffix("\n").split("\t")
        if host_epoch:
            _, scope, owner_map, pawn, identity, awake, *pose = tokens
            visit, epoch = None, host_epoch
        else:
            _, session, epoch, scope, owner_map, pawn, identity, awake, *pose = tokens
            if not record.valid_id(session):
                return None
            visit = (session, epoch, area, pawn)
        if not (owner_map == area and record.valid_id(identity) and record.valid_id(epoch)
                and record.valid_id(scope) and record.pawn_matches(area, pawn)):
            return None
        if awake == "gone" and not pose:
            return visit, scope, pawn, identity, None, None
        if len(pose) == 9 and awake in ("0", "1", "2", "3", "4"):
            transform = _transform(list(map(float, pose)))
            if valid_item_transform(transform):
                return visit, scope, pawn, identity, Motion(int(awake)), transform
    except (UnicodeError, ValueError, IndexError, TypeError):
        pass
    return None


def _transform(values):
    return {"position": values[:3], "rotation": values[3:6], "scale": values[6:]}


def decode_retirement(body):
    parts = body.split("@") if isinstance(body, str) and len(body) == 70 else []
    if len(parts) != 3 or parts[0] != "gone" or not all(map(record.valid_id, parts[1:])):
        raise ValueError("Invalid stock drop retirement")
    return parts[1], parts[2]


def pack_pose(epoch, identity, sequence, motion, transform):
    fields = ("position", "rotation", "scale")
    return DROP_POSE_TAG + DROP_POSE_FIELDS.pack(bytes.fromhex(epoch), bytes.fromhex(identity), sequence, motion,
                                                 *(axis for group in fields for axis in transform[group]))


def unpack_pose(data):
    if len(data) != DROP_POSE_SIZE or not data.startswith(DROP_POSE_TAG):
        raise ValueError("Invalid stock drop motion")
    epoch, identity, sequence, motion, *axes = DROP_POSE_FIELDS.unpack_from(data, len(DROP_POSE_TAG))
    transform = _transform(axes)
    if not sequence or motion > Motion.HELD or not valid_item_transform(transform):
        raise ValueError("Invalid stock drop motion")
    return epoch.hex(), identity.hex(), sequence, Motion(motion), transform


def encode_reliable_pose(data):
    return base64.b64encode(data).decode("ascii")


def decode_reliable_pose(value):
    if not isinstance(value, str) or len(value) > 112:
        raise ValueError("Invalid stock drop motion")
    return unpack_pose(base64.b64decode(value, validate=True))


class DropMotionView:
    def __init__(self):
        self.visit = None
        self.latest = {}
        self.pending = OrderedDict()

    def apply(self, drops, visit, packets, now):
        if self.visit != visit:
            self.visit = visit
            self.latest.clear()
            self.pending.clear()
        if visit is None or not (self.latest or self.pending or packets):
            return drops
        known = {native_world_loot.player_drop_identity(key): key for key in drops}
        active = {identity: key for identity, key in known.items()
                  if not drops[key].get("local_actor") and not drops[key].get("stock_reference")}
        for identity, sample in tuple(self.latest.items()):
            key = active.get(identity)
            if (key is None or sample[1] <= drops[key].get("pose_sequence", 0)
                    or (sample[2] == Motion.HELD and now - sample[0] >= HOLD_TIMEOUT)):
                del self.latest[identity]
        # A pose can overtake the reliable snapshot that introduces its drop.
        # It stays inert until the same visit publishes a matching remote item.
        for identity, sample in tuple(self.pending.items()):
            if now - sample[0] > _POSE_MAX_AGE:
                del self.pending[identity]
            elif identity in known:
                del self.pending[identity]
                if (key := active.get(identity)) is not None and sample[1] > drops[key].get("pose_sequence", 0):
                    self.latest[identity] = sample
        for received, data in packets:
            if not 0 <= now - received <= _POSE_MAX_AGE:
                continue
            try:
                epoch, identity, sequence, motion, transform = unpack_pose(data)
            except ValueError:
                continue
            if epoch != visit[1]:
                continue
            sample = received, sequence, motion, transform
            if (key := active.get(identity)) is not None:
                if sequence > max(drops[key].get("pose_sequence", 0), self.latest.get(identity, (0, 0))[1]):
                    self.latest[identity] = sample
            elif identity not in known and sequence > self.pending.get(identity, (0, 0))[1]:
                self.pending[identity] = sample
                self.pending.move_to_end(identity)
                if len(self.pending) > record.MAX_DROPS + 1:
                    self.pending.popitem(last=False)
        if not self.latest:
            return drops
        rows = drops.copy()
        for identity, (_, sequence, motion, transform) in self.latest.items():
            key = active[identity]
            row = rows[key]
            if sequence > row.get("pose_sequence", 0):
                rows[key] = dict(row, moving=motion != Motion.SETTLED, held=motion == Motion.HELD, transform=transform)
        return rows


@dataclass(frozen=True)
class Action:
    kind: str
    operation: str
    character: str
    target: str
    epoch: str
    area: str
    pawn: str
    game: dict = field(compare=False, repr=False)


@dataclass(frozen=True)
class DropOrigin:
    drop_id: str
    visit: str
    owner: str
    actor: str
    ammo: int


@dataclass(frozen=True)
class DropPose:
    owner: str
    # An authoritative settled pose can finish a motion sequence at any distance.
    position: tuple[float, float, float] | None
    packet: bytes


def drop_pose_view(samples, character, position):
    return tuple(sample.packet for sample in samples if sample.owner != character
                 and (position is None or sample.position is None
                      or math.dist(position, sample.position) <= native_world_loot.MOTION_VISIBILITY_RADIUS))


class HostDrops:
    def __init__(self):
        self.pending: dict[str, Action] = {}
        self.applying = False
        self.replays = OrderedDict()
        self.origins = {}
        self.motion = {}
        self.outgoing = {}
        self.retired_slots = set()
        self.retired_origins = OrderedDict()
        self.bodies = {}
        self.body_binding = None
        self.body_attempts = {}

    def schedule_stock_body(self, host, bridge):
        if self.body_binding and not self.body_binding[1].done():
            return
        self.body_binding = None
        if (self.applying or self.pending or host.native_checkpoint_unsafe or host.transitioning or host.stopping
                or not any(peer.get("connected") for peer in host.native_recipients().values())):
            return
        now, epoch, area = time.monotonic(), host.zone_epoch, host.last_game.get("map")
        rows = host.party.get(record.STATE, {})
        for drop_id, (_, motion, _, deadline) in self.motion.items():
            if (motion != Motion.SETTLED or now < deadline - HOLD_TIMEOUT + BODY_SETTLE_DELAY
                    or drop_id in self.bodies):
                continue
            origin, row = self.origins.get(native_world_loot.player_drop_identity(drop_id)), rows.get(drop_id)
            if (not origin or origin.visit != epoch or not row or row["map"] != area
                    or row["claim_id"] is not None or row.get("enemy") or not row["escrow"].get("pending")):
                continue
            attempts, retry = self.body_attempts.get(drop_id, (0, 0.))
            if attempts >= BODY_BIND_ATTEMPTS or now < retry:
                continue
            self.body_attempts[drop_id] = attempts + 1, now + BODY_RETRY_DELAY
            self.body_binding = drop_id, asyncio.create_task(self.bind_stock_body(host, bridge, drop_id, epoch))
            break

    async def bind_stock_body(self, host, bridge, drop_id, epoch):
        game = host.last_game
        row = host.party.get(record.STATE, {}).get(drop_id)
        origin = self.origins.get(native_world_loot.player_drop_identity(drop_id))
        if (host.zone_epoch != epoch or self.applying or self.pending or host.transitioning or host.stopping
                or game.get("state") != "hosting"
                or not row or row["map"] != game.get("map") or row["claim_id"] is not None or row.get("enemy")
                or not origin or origin.visit != epoch):
            return None
        if bound := self.bodies.get(drop_id):
            return bound[1] if bound[0] == epoch else None
        sample = self.motion.get(drop_id)
        if not sample or sample[1] != Motion.SETTLED:
            return None
        local = game.get("pawns", {}).get("local", {}).get("name")
        if not local:
            return None
        pose = tuple(str(value) for name in ("position", "rotation", "scale") for value in sample[2][name])
        try:
            reply = await bridge.command(
                COMMAND, "bind", "host", local, drop_id, row["escrow"]["slot"], row["guid"],
                origin.actor if origin.owner == "host" else "-", *pose, native_world_loot.player_drop_identity(drop_id),
                timeout=2, update_status=False,
            )
        except DropRefused:
            return None
        except (OSError, RuntimeError, TimeoutError, ValueError):
            # The native bind is idempotent. A later pass can recover its exact
            # reference if a competing bridge command or a lost reply interrupted this attempt.
            return None
        if (host.zone_epoch, host.last_game.get("map"), reply["map"]) != (epoch, row["map"], row["map"]):
            return None
        current = host.party.get(record.STATE, {}).get(drop_id)
        if not current or current["claim_id"] is not None:
            return None
        reference = reply["reference"]
        self.bodies[drop_id] = epoch, reference
        # The previous reporter may be on a different machine and clock.
        self.motion.pop(drop_id, None)
        self.outgoing.pop(drop_id, None)
        host.control.event("native_resident_inventory_drop_body_bound", drop_id=drop_id, guid=row["guid"],
                           owner=row["owner"], reference=reference)
        return reference

    def retire_original(self, host, character, epoch, identity):
        if (host.zone_epoch != epoch or host.transitioning or host.stopping or host.party["wipe"]
                or host.last_game.get("state") != "hosting"):
            return False
        owner = epoch, character
        if self.retired_origins.get(identity) == owner:
            return True
        if self.applying or self.pending:
            return False
        origin = self.origins.get(identity)
        if origin is None or origin.visit != epoch:
            return False
        drop_id = origin.drop_id
        bound = self.bodies.get(drop_id, (None,))[0] == epoch
        if character != ("host" if bound else origin.owner):
            return False
        if self.body_binding and self.body_binding[0] == drop_id and not self.body_binding[1].done():
            return False
        ledger = host.party.get(record.STATE, {})
        row = ledger.get(drop_id)
        if (not row or row.get("enemy") or row["owner"] != origin.owner or row["claim_id"] is not None
                or row["map"] != host.last_game.get("map")):
            return False
        if bound or row["escrow"].get("pending") is True:
            self.retired_slots.add(row["escrow"]["slot"])
        del ledger[drop_id]
        del self.origins[identity]
        self.motion.pop(drop_id, None)
        self.outgoing.pop(drop_id, None)
        self.bodies.pop(drop_id, None)
        self.body_attempts.pop(drop_id, None)
        self.retired_origins[identity] = owner
        if len(self.retired_origins) > record.MAX_DROPS:
            self.retired_origins.popitem(last=False)
        host.pending_host_save = True
        host.control.event("native_resident_inventory_drop_retired", drop_id=drop_id, owner=origin.owner,
                           guid=row["guid"], map=row["map"])
        return True

    def move(self, host, character, epoch, identity, sequence, motion, transform):
        if host.zone_epoch != epoch or host.transitioning or host.last_game.get("state") != "hosting":
            return False
        origin = self.origins.get(identity)
        if origin is None or origin.visit != epoch:
            return False
        drop_id = origin.drop_id
        bound = self.bodies.get(drop_id, (None,))[0] == epoch
        if character != ("host" if bound else origin.owner):
            return False
        motion = Motion(motion).pose()
        previous = self.motion.get(drop_id)
        if previous and sequence <= previous[0]:
            return previous[:3] == (sequence, motion, transform)
        row = host.party.get(record.STATE, {}).get(drop_id)
        if not row or row["claim_id"] is not None or row["map"] != host.last_game.get("map"):
            return False
        if motion == Motion.HELD and row.get("enemy"):
            return False
        self.motion[drop_id] = (sequence, motion, transform, time.monotonic() + HOLD_TIMEOUT)
        if not bound:
            position = None if motion == Motion.SETTLED else tuple(transform["position"])
            self.outgoing[drop_id] = epoch, DropPose(
                origin.owner, position, pack_pose(epoch, identity, sequence, motion, transform))
        row["transform"] = transform
        return True

    def take_motion(self, epoch):
        samples = tuple(sample for visit, sample in self.outgoing.values() if visit == epoch)
        self.outgoing.clear()
        return samples

    def view(self, host, character):
        from .native_guest_drop import visible_drops

        rows = visible_drops(host.party, host.last_game.get("map"))
        now = time.monotonic()
        for drop_id, row in rows.items():
            origin = self.origins.get(native_world_loot.player_drop_identity(drop_id))
            if origin and origin.visit == host.zone_epoch:
                if origin.owner == character:
                    row["local_actor"] = origin.actor
                if bound := self.bodies.get(drop_id):
                    if bound[0] == host.zone_epoch:
                        row["stock_reference"] = bound[1]
                        row["stock_ammo"] = origin.ammo
                sample = self.motion.get(drop_id)
                if sample is None:
                    row["pose_sequence"], row["moving"] = 0, True
                    continue
                sequence, motion, _, deadline = sample
                row["pose_sequence"] = sequence
                row["moving"] = motion == Motion.MOVING or (motion == Motion.HELD and now < deadline)
                if motion == Motion.HELD and now < deadline:
                    row["held"] = True
        return rows

    async def perform(self, host, bridge, character, kind, target, operation):
        area, epoch = host.last_game.get("map"), host.zone_epoch
        pawn = native_loot._scope(host, character)
        if ((kind not in ACTIONS and (kind not in _STOCK_BIRTHS or character != "host"))
                or not record.valid_id(operation) or not isinstance(target, str)
                or not pawn or not host.resident_native_host or host.stopping or host.transitioning
                or host.last_game.get("state") != "hosting" or host.party["wipe"]):
            raise party.RuleError("native_drop_scope_unavailable")
        action = Action(kind, operation, character, target, epoch, area, pawn, host.last_game)
        if operation in self.pending and self.pending[operation] != action:
            raise party.RuleError("operation_id_conflict")
        return await self._apply(host, bridge, action)

    async def _apply(self, host, bridge, action):
        from . import native_guest_drop

        kind, operation, character, target, epoch, area, pawn = (
            action.kind, action.operation, action.character, action.target, action.epoch, action.area, action.pawn,
        )
        scope = action.game.get("save_scope")
        if (epoch, area, scope) != (host.zone_epoch, host.last_game.get("map"), host.last_game.get("save_scope")):
            raise party.RuleError("native_drop_scope_changed")
        action_key = [kind, sha256(target.encode("utf-8")).hexdigest(), None]
        replay_key = epoch, character, operation
        if replay := self.replays.get(replay_key):
            if replay[0] != action_key:
                raise party.RuleError("operation_id_conflict")
            return replay[1]
        for receipt in host.party["receipts"].get(character, ()):
            if receipt["id"] == operation:
                if receipt["request"] != action_key:
                    raise party.RuleError("operation_id_conflict")
                return receipt["result"]
        # A checkpoint or the host tick can see the pending intent while the
        # first caller still owns the native reply and its ledger commit.
        if self.applying:
            raise party.RuleError(PENDING)

        drops = host.party.get(record.STATE, {})
        stock_birth = kind in _STOCK_BIRTHS
        reporting = kind == REPORT or stock_birth
        reclaimed = None
        if reporting:
            try:
                report = (_validate_report(json.loads(target), area, epoch, buried=kind == BURIED_REPORT,
                                           stock_birth=stock_birth)
                          if len(target.encode("utf-8")) <= MAX_REPORT_BYTES else None)
            except (ValueError, RecursionError, TypeError, OverflowError) as error:
                raise DropRefused("native_drop_invalid_report") from error
            if report is None:
                raise DropRefused("native_drop_invalid_report")
            drop_id, slot = operation, f"SFCoop_{operation}"
            guid, item = report["guid"], report["class_path"]
            pickup_flag = report.get("pickup_flag")
            protected = record.farmhouse_birth(area, item, pickup_flag)
            active = [row for row in drops.values() if row["claim_id"] is None]
            if protected:
                capacity_reached = any(record.farmhouse_birth(row["map"], row["class_path"], row.get("pickup_flag"))
                                       for row in active)
            elif stock_birth:
                capacity = sum(row.get("enemy") is True and row["map"] == area and not
                               record.farmhouse_birth(row["map"], row["class_path"], row.get("pickup_flag"))
                               for row in active)
                capacity_reached = capacity >= record.MAX_ACTIVE_ENEMY_PER_MAP
            else:
                capacity_reached = sum(not row.get("enemy") and row["map"] == area for row in active) >= record.MAX_ACTIVE
            ordinary_count = sum(not record.farmhouse_birth(row["map"], row["class_path"], row.get("pickup_flag"))
                                 for row in drops.values())
            if not protected and not capacity_reached and ordinary_count >= record.MAX_DROPS:
                recent = {entry["id"] for entries in host.party["receipts"].values() for entry in entries}
                settled = [key for key, row in drops.items() if row["claim_id"] is not None]
                # Let the current receipts answer retries independently of the bounded drop history.
                if settled:
                    reclaimed = next((key for key in settled if key not in recent and
                                      drops[key]["claim_id"] not in recent), settled[0])
                else:
                    capacity_reached = True
            if (drop_id in drops or any(row["claim_id"] == operation for row in drops.values()) or capacity_reached
                    or (pickup_flag and any(row.get("pickup_flag") == pickup_flag for row in active))
                    or any(row["guid"] == guid for row in active)):
                raise DropRefused("native_drop_capacity_or_identity")
            arguments = ("adopt", character, pawn, drop_id, slot, guid,
                         str(report["quantity"]), str(report["magazine"]), item, report["typed"])
            if split := report.get("split"):
                if stock_birth:
                    raise DropRefused("native_drop_invalid_report")
                arguments += (split["source"], str(split["remaining"]))
        else:
            visit, _, drop_id = target.partition("@")
            if visit != epoch or not record.valid_id(drop_id):
                raise DropRefused("native_drop_scope_changed")
            original = drops.get(drop_id)
            if not original or original["map"] != area:
                raise DropRefused("native_drop_unavailable")
            if original["claim_id"] is not None:
                raise DropRefused("native_drop_already_claimed")
            if operation not in self.pending and (sample := self.motion.get(drop_id)):
                if sample[1] == Motion.HELD and sample[3] > time.monotonic():
                    raise DropRefused("native_drop_held")
            if any(pending.kind == CLAIM and pending.target == target and pending.operation != operation
                   for pending in self.pending.values()):
                raise party.RuleError(PENDING)
            guid, item = original["guid"], original["class_path"]
            pickup_flag = original.get("pickup_flag")
            slot = original["escrow"]["slot"]
            arguments = ("claim", character, pawn, drop_id, slot, guid, operation)
        if pickup_flag:
            arguments += (pickup_flag,)

        was_pending = operation in self.pending
        self.pending[operation] = action
        self.applying = True
        try:
            proof = await bridge.command(COMMAND, *arguments, timeout=2, update_status=False)
        except DropRefused:
            self.pending.pop(operation, None)
            raise
        except LocalCommandNotSubmitted as error:
            if not was_pending:
                self.pending.pop(operation, None)
            raise party.RuleError(PENDING) from error
        except (OSError, RuntimeError, TimeoutError, ValueError) as error:
            raise party.RuleError(PENDING) from error
        finally:
            self.applying = False
        if (proof.get("map") != area or (host.zone_epoch, host.last_game.get("map"), host.last_game.get("save_scope"))
                != (epoch, area, scope)):
            raise party.RuleError(PENDING)

        candidate = native_loot.copy_pending_loot(host.party, record.STATE, character=character)
        if reporting:
            if reclaimed is not None:
                del candidate[record.STATE][reclaimed]
            transform = report["transform"]
            row = {"owner": character, "guid": guid, "class_path": item, "quantity": report["quantity"],
                   "map": area, "location": list(transform["position"]), "transform": transform,
                   "claim_id": None, "escrow": {"slot": slot, "map": area, "pending": True}}
            if stock_birth:
                row["enemy"] = True
            if pickup_flag:
                row["pickup_flag"] = pickup_flag
            candidate.setdefault(record.STATE, {})[drop_id] = row
            reference = record.stock_drop_reference(guid) if stock_birth else report["actor"]
            identity = native_world_loot.player_drop_identity(drop_id)
            self.origins[identity] = DropOrigin(drop_id, epoch, character, reference, report["magazine"])
            result = native_guest_drop._result(row, drop_id, native_guest_drop.DROP)
            result[native_guest_drop.RESULT]["actor"] = report["actor"]
            result[native_guest_drop.RESULT]["magazine"] = report["magazine"]
            reply = result
        else:
            row = dict(original, claim_id=operation, claimed_by=character)
            row.pop("escrow")
            try:
                if proof.get("status") == "merged":
                    row.update(native_loot.verified_stack_merge(proof["merge"], guid, row["quantity"]))
                inventory_guid = row.get("inventory_guid", guid)
                picked = proof[native_inventory_grant.PICKUP]
                if picked["guid"] != inventory_guid or native_inventory_grant.parse_item(
                        f'{inventory_guid}@{item}@{picked["text"]}')[3]:
                    raise ValueError("The exact native claim item was not returned")
            except (KeyError, ValueError, RuntimeError) as error:
                raise party.RuleError(PENDING) from error
            if original.get("enemy"):
                # Preserve the receipt without keeping a consumed stock birth in the active loot ledger.
                del candidate[record.STATE][drop_id]
            else:
                candidate[record.STATE][drop_id] = row
            result = native_guest_drop._result(row, drop_id, native_guest_drop.RECLAIM)
            claimed = result[native_guest_drop.RESULT]
            claimed.update(inventory_guid=inventory_guid, merged="stack_merge" in row)
            reply = native_inventory_grant.with_pickup_row(host, proof, result, character, area, inventory_guid)
            self.origins.pop(native_world_loot.player_drop_identity(drop_id), None)
            self.motion.pop(drop_id, None)
            self.outgoing.pop(drop_id, None)
            self.bodies.pop(drop_id, None)
            self.body_attempts.pop(drop_id, None)
            if original["escrow"].get("pending") is True:
                self.retired_slots.add(slot)

        receipts = candidate["receipts"][character]
        receipts.append({"id": operation, "request": action_key, "result": result})
        del receipts[:-party.RECENT_ACTIONS]
        if character != "host":
            current_pawn = native_loot._scope(host, character)
            if current_pawn:
                host.queue_guest_save(character, current_pawn)
            elif character not in host.pending_guest_saves:
                # The game retained the detached inventory before the operation.
                # Its reply can arrive after the original pawn leaves the census.
                host.queue_guest_save(character, pawn, game=action.game)
        host.party = candidate
        self.pending.pop(operation)
        self.replays[replay_key] = action_key, reply
        while len(self.replays) > 4 * party.RECENT_ACTIONS:
            self.replays.popitem(last=False)
        if character == "host":
            host.pending_host_save = True
        body = result[native_guest_drop.RESULT]
        if not reporting:
            native_pickup_audio.committed(host, pawn, operation, item)
        event = "native_resident_inventory_drop_" + ("published" if reporting else "claimed")
        host.control.event(event, operation_id=operation, **body)
        return reply

    async def reconcile(self, host, bridge):
        if self.pending:
            action = next(iter(self.pending.values()))
            try:
                await self._apply(host, bridge, action)
            except party.RuleError as error:
                if str(error) != PENDING:
                    self.pending.pop(action.operation, None)
                    host.control.event("native_resident_inventory_drop_refused", operation_id=action.operation, reason=str(error))
        elif self.retired_slots:
            slots = sorted(self.retired_slots)[:8]
            try:
                await bridge.command("native-loot-release-escrows", *slots, timeout=2, update_status=False)
            except (OSError, RuntimeError, TimeoutError, ValueError):
                return
            self.retired_slots.difference_update(slots)

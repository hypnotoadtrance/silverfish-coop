"""In-memory selection barrier for exact stock party wipe inventories."""

from dataclasses import dataclass, field
from hashlib import sha256
import re
from types import MappingProxyType
import time
import uuid
from math import cos, pi, radians, sin

from . import native_blue, native_dream, native_inventory_wipe, native_map_preflight, native_resident_party, party
from .authored_routes import MAPS as EXPANDED_MAPS
from .native_gold import valid_guid
from .travel import AUTHORED_MAPS


HOST = "native-resident-wipe-host"
GUEST = "native-resident-wipe-guest"
CHOOSE = "native-resident-wipe-choose"
PREPARED = "native-resident-wipe-prepared"
ARRIVED = "native-resident-wipe-arrived"
RESUMED = "native-resident-wipe-resumed"
DEPARTED = "native-resident-wipe-departed"
TRAVEL = "native-resident-host-recovery-travel"
STOCK_ARRIVAL = "native-resident-wipe-arrival"
FRAME = "native_resident_wipe"
CAPABILITY = "native-resident-wipe"
RETRY_DELAY = .25
REPLY = "native-resident-wipe-reply"
POLICIES = frozenset(("selectable", "locked", "excluded"))
DISPOSITIONS = ("kept", "dropped", "discarded")
PARTITION_DIGEST = re.compile(r"[0-9a-f]{64}\Z")
MAX_SEATS = 5
MAX_KEEP = 10


def selected_guids(text):
    if text == "-":
        return ()
    if not isinstance(text, str) or len(text) > (33 * MAX_KEEP - 1):
        raise party.RuleError("native_wipe_invalid_selection")
    guids = tuple(text.split(","))
    if len(guids) != len(set(guids)) or not all(map(valid_guid, guids)):
        raise party.RuleError("native_wipe_invalid_selection")
    return tuple(sorted(guids))


def encode_selection(guids):
    return ",".join(guids) or "-"


def parse_choice(target):
    if not isinstance(target, str) or len(target) > 33 * (MAX_KEEP + 2):
        raise party.RuleError("native_wipe_invalid_request")
    fields = target.split("@", 2)
    if len(fields) != 3 or not all(map(native_resident_party.token, fields[:2])):
        raise party.RuleError("native_wipe_invalid_request")
    return fields[0], fields[1], selected_guids(fields[2])


class CaptureManifest(dict):
    """The native chooser and its detached mirror can assign different IDs to starting gear."""

    def __init__(self):
        super().__init__()
        self.slots = {}

    def aliases(self, remote):
        # Translate only within this frozen wipe. Never rewrite inventory IDs
        # or infer a match from a display name or backpack position.
        if not isinstance(remote, dict) or len(remote) > 256:
            raise RuntimeError("Invalid wipe equipment manifest")
        result = {}
        for key, local in self.slots.items():
            other = remote.get(key)
            if other is None or local == other:
                continue
            if not isinstance(other, str) or not valid_guid(other) or other in self or other in result.values():
                raise RuntimeError("Ambiguous wipe equipment identity")
            result[local] = other
        return result


def parse_reply(raw, request):
    lines = raw[:-1].split("\n") if raw.endswith("\n") else []
    header = lines[0].split("\t") if lines else []
    wipe_id, verb = request[7:9]
    if len(header) != 8 or tuple(header[:6]) != (REPLY, "1", request[0], request[1], wipe_id, verb):
        raise RuntimeError("The stock wipe receipt did not identify its request")
    outcome, reason = header[6:]
    if outcome == "error" and len(lines) == 1:
        raise RuntimeError(reason or "native_wipe_unverified")
    if reason != "-":
        raise RuntimeError("The stock wipe receipt was incomplete")
    if verb == "inspect" and outcome == "inspected" and len(lines) in (2, 3):
        fields = lines[1].split("\t")
        if (len(fields) == 3 and fields[0] in ("-", *(str(number) for number in range(MAX_KEEP + 1)))
                and fields[1] in ("0", "1") and fields[2] in ("0", "1")):
            rules = Rules(None if fields[0] == "-" else int(fields[0]), fields[1] == "1", fields[2] == "1")
            if len(lines) == 2:
                return rules
            route = lines[2].split("\t")
            if len(route) == 4:
                return TravelRoute.parse([*route[:3], "1" if rules.keep_slots is not None else "0",
                                          fields[1], fields[2], route[3]], rules)
    if verb == "prepare" and outcome == "planned":
        return parse_partition(lines[1:], request)
    checking_commit = verb == "commit-status" and request[1] == HOST
    if checking_commit and outcome == "uncommitted" and len(lines) == 1:
        return None
    if (verb == "depart" or checking_commit) and outcome == "prepared":
        return parse_departure(lines[1:])
    if verb in ("arrive", "resume-arrival", "place") and outcome == "placed" and len(lines) == 2:
        values = lines[1].split("\t")
        if valid_position(values):
            return values
    if verb == "capture" and outcome == "captured" and len(lines) <= native_inventory_wipe.MAX_ITEMS + 1:
        manifest = CaptureManifest()
        ambiguous = set()
        for line in lines[1:]:
            row = line.split("\t")
            if len(row) not in (2, 6) or not valid_guid(row[0]) or row[0] in manifest or row[1] not in POLICIES:
                raise RuntimeError("The stock wipe receipt contained an ambiguous item")
            if len(row) == 6:
                backpack = row[2] == "backpack"
                if (row[2] not in native_inventory_wipe.SOURCES
                        or not re.fullmatch(r"[0-9a-f]{16}" if backpack else r"[0-9]{1,2}", row[3])
                        or not row[4].startswith("/") or not re.fullmatch(r"[1-9][0-9]{0,9}", row[5])):
                    raise RuntimeError("Invalid wipe equipment descriptor")
                key = sha256(line.partition("\t")[2].encode("utf-8")).hexdigest()[:32]
                if backpack and (key in manifest.slots or key in ambiguous):
                    # Two identical items cannot be distinguished by their order.
                    ambiguous.add(key)
                    manifest.slots.pop(key, None)
                elif key in manifest.slots:
                    raise RuntimeError("Duplicate wipe equipment descriptor")
                else:
                    manifest.slots[key] = row[0]
            manifest[row[0]] = row[1]
        return manifest
    if verb == "poll" and outcome == "waiting" and len(lines) == 1:
        return None
    if verb == "poll" and outcome == "selected" and len(lines) == 2:
        row = lines[1].split("\t")
        if len(row) == 2 and native_resident_party.serial(row[0]):
            return row[0], selected_guids(row[1])
    if verb in ("rebind", "rebind-settled") and request[1] == HOST and outcome == "rebound" and len(lines) == 2:
        if native_resident_party.serial(lines[1]):
            return lines[1]
    if (checking_commit or verb in ("recover", "retire") and request[1] == HOST) and outcome == "recovered":
        return parse_recovery(lines[1:])
    if verb in ("show", "ack", "retire", "close", "recover", "settled-place") and outcome == "applied" and len(lines) == 1:
        return True
    raise RuntimeError("The stock wipe receipt was incomplete")


@dataclass(frozen=True)
class PreparedPartition:
    kept: tuple[str, ...]
    dropped: tuple[str, ...]
    discarded: tuple[str, ...]
    bag: tuple[str, tuple[float, float, float]] | None = None

    @property
    def digest(self):
        # Only the item dispositions must match between seats. The host alone owns the bag location.
        body = "\n".join(",".join(sorted(getattr(self, name))) for name in DISPOSITIONS)
        return sha256(body.encode("ascii")).hexdigest()


def parse_partition(lines, request):
    slot = request[9].rpartition("|")[2]
    if len(lines) > native_inventory_wipe.MAX_ITEMS + 1:
        raise RuntimeError("The stock wipe partition exceeded its inventory bound")
    rows, seen, bag = {name: [] for name in DISPOSITIONS}, set(), None
    for line in lines:
        fields = line.split("\t")
        if len(fields) == 2 and fields[0] in rows and valid_guid(guid := fields[1]) and guid not in seen:
            rows[fields[0]].append(guid)
            seen.add(guid)
        elif (bag is None and request[1] == HOST and len(fields) == 5 and fields[0] == "bag"
              and native_resident_party.token(fields[1]) and slot == f"SFCoop_{fields[1]}"
              and valid_coordinates(fields[2:], 1e8)):
            bag = fields[1], tuple(map(float, fields[2:]))
        else:
            raise RuntimeError("The stock wipe partition did not match the planned inventory and bag")
    if (request[1] == HOST and bool(rows["dropped"]) != (bag is not None)) or (
            request[1] == GUEST and slot != "-"):
        raise RuntimeError("The stock wipe partition did not provide the required bag binding")
    return PreparedPartition(*(tuple(rows[name]) for name in DISPOSITIONS), bag)


def parse_recovery(lines):
    if not 2 <= len(lines) <= MAX_SEATS + 1:
        raise RuntimeError("The stock wipe recovery receipt did not include a party")
    anchor = lines[0].split("\t")
    if not valid_anchor(anchor):
        raise RuntimeError("The stock wipe recovery receipt used an invalid rest")
    placements = {}
    for line in lines[1:]:
        fields = line.split("\t")
        if len(fields) != 7 or fields[0] != "member":
            raise RuntimeError("The stock wipe recovery receipt did not include a placement")
        owner, pawn, *values = fields[1:]
        if (owner in placements or not native_resident_party.character(owner) or not native_resident_party.body(pawn)
                or not valid_position(values)):
            raise RuntimeError("The stock wipe recovery receipt named an invalid owner or placement")
        placements[owner] = (pawn, values)
    return anchor, placements


def valid_coordinates(values, bound):
    try:
        return all(abs(float(value)) <= bound for value in values)
    except (TypeError, ValueError, OverflowError):
        return False


def valid_anchor(fields):
    return (isinstance(fields, list) and len(fields) == 14 and fields[0] == "rest"
            and all(isinstance(field, str) and field and len(field) <= 420 and "|" not in field for field in fields)
            and (fields[2] in ("arrow", "alternate", "player_start") or
                 (fields[2] == "fallback_start" and native_blue.fallback_start_actor(fields[3], fields[1])))
            and valid_coordinates(fields[4:10], 1e8)
            and all(value in ("0", "1") for value in fields[10:13])
            and fields[13] in tuple(map(str, range(MAX_KEEP + 1))))


def valid_position(values):
    return (isinstance(values, (list, tuple)) and len(values) == 4
            and all(isinstance(value, str) and len(value) <= 30 for value in values)
            and valid_coordinates(values[:3], 1e8) and valid_coordinates(values[3:], 1e6) and float(values[3]) > 0)


@dataclass(frozen=True)
class Rules:
    # None preserves the stock layout. An integer enables retention penalties.
    keep_slots: int | None
    drop_bone_pile: bool
    lose_slot_per_death: bool

    def argument(self, guids, slot="-"):
        limit = "-" if self.keep_slots is None else str(self.keep_slots)
        return f"{limit}|{int(self.drop_bone_pile)}|{int(self.lose_slot_per_death)}|{encode_selection(guids)}|{slot}"


def parse_departure(lines):
    vitals = {}
    for line in lines:
        owner, separator, health = line.partition("\t")
        if not separator or owner in vitals or not native_resident_party.character(owner) or not valid_position(
                ("0", "0", "0", health)):
            raise RuntimeError("The wipe departure did not confirm the exact party vitals")
        vitals[owner] = float(health)
    if not 1 <= len(vitals) <= MAX_SEATS:
        raise RuntimeError("The wipe departure did not include a party")
    return vitals


@dataclass(frozen=True)
class TravelRoute:
    destination: str
    bed: str
    default: bool
    extraction: bool
    slots: int
    rules: Rules

    def wire(self):
        return [self.destination, self.bed, str(int(self.default)), str(int(self.extraction)),
                str(int(self.rules.drop_bone_pile)), str(int(self.rules.lose_slot_per_death)), str(self.slots)]

    def arrival_rules(self):
        slots = self.slots - 1 if self.extraction and self.rules.lose_slot_per_death and self.slots else self.slots
        return [*self.wire()[3:6], str(slots)]

    @classmethod
    def parse(cls, fields, rules):
        if (type(fields) is not list or len(fields) != 7 or any(not isinstance(value, str) or "|" in value for value in fields)
                or not native_blue.valid_rest(fields[0], fields[0], "" if fields[1] == "-" else fields[1])
                or fields[1] == "-" and fields[2] != "1" or fields[1] != "-" and fields[2] != "0"
                or fields[3:6] != [str(int(rules.keep_slots is not None)),
                                   str(int(rules.drop_bone_pile)), str(int(rules.lose_slot_per_death))]
                or fields[6] not in tuple(map(str, range(MAX_KEEP + 1)))
                or rules.keep_slots is not None and int(fields[6]) != rules.keep_slots):
            raise party.RuleError("native_wipe_invalid_travel_route")
        return cls(fields[0], fields[1], fields[2] == "1", fields[3] == "1", int(fields[6]), rules)


@dataclass
class WipeTravel:
    route: TravelRoute
    epoch: str = field(default_factory=lambda: uuid.uuid4().hex)
    confirmed: set[str] = field(default_factory=set)
    source_started: bool = False
    vitals: dict[str, float] = field(default_factory=dict)
    placements: dict[str, list[str]] = field(default_factory=dict)
    anchor: list[str] | None = None
    source_revision: int | None = None
    generations: dict[str, dict] = field(default_factory=dict)

    def invalidate_checkpoint(self):
        self.source_revision = None
        self.generations.clear()

    def position(self, actors, actor):
        index = sorted(actors - {"host"}).index(actor)
        radius = 135
        yaw = radians(float(self.anchor[8])) + index * (pi / 2)
        x, y, z = map(float, self.anchor[4:7])
        return [str(x + cos(yaw) * radius), str(y + sin(yaw) * radius), str(z), str(self.vitals[actor])]


@dataclass(frozen=True)
class Binding:
    pawn: str
    fatal: str


@dataclass
class Draft:
    """One stock Continue per owner, with departure-scoped inventory plans."""

    identifier: str
    visit: tuple[str, str, str]
    epoch: str
    members: dict[str, Binding]
    rules: Rules
    manifests: dict = field(default_factory=dict, init=False)
    slots: dict = field(default_factory=dict, init=False)
    choices: dict = field(default_factory=dict, init=False)
    prepared: set = field(default_factory=set, init=False)
    plans: dict[str, PreparedPartition] = field(default_factory=dict, init=False)
    bags: dict[str, dict] = field(default_factory=dict, init=False)
    planning: bool = field(default=False, init=False)
    committing: bool = field(default=False, init=False)

    def __post_init__(self):
        if ("host" not in self.members or not 1 <= len(self.members) <= MAX_SEATS
                or len({member.pawn for member in self.members.values()}) != len(self.members)):
            raise party.RuleError("native_wipe_invalid_roster")
        self.members = MappingProxyType(dict(self.members))

    def retire(self, owner):
        if owner == "host":
            raise party.RuleError("native_wipe_roster_locked")
        self.members = MappingProxyType({key: binding for key, binding in self.members.items() if key != owner})
        self.manifests.pop(owner, None)
        self.slots.pop(owner, None)
        self.choices.pop(owner, None)
        self.discard_partition(owner)

    @staticmethod
    def checked_manifest(manifest):
        if (any(not valid_guid(guid) or policy not in POLICIES for guid, policy in manifest.items())
                or sum(policy == "locked" for policy in manifest.values()) > 1):
            raise party.RuleError("native_wipe_ambiguous_manifest")
        return MappingProxyType(dict(manifest))

    def capture(self, actor, manifest):
        if actor not in self.members:
            raise party.RuleError("native_wipe_actor_unavailable")
        slots = dict(manifest.slots) if isinstance(manifest, CaptureManifest) else {}
        if (self.manifests.setdefault(actor, self.checked_manifest(manifest)) != manifest or
                self.slots.setdefault(actor, slots) != slots):
            raise party.RuleError("native_wipe_inventory_changed")

    def rebind(self, owner, binding, manifest):
        if owner == "host" or owner not in self.members or (manifest is None) != self.committing:
            raise party.RuleError("native_wipe_roster_locked")
        if binding.pawn in (member.pawn for actor, member in self.members.items() if actor != owner):
            raise party.RuleError("native_wipe_invalid_roster")
        if manifest is not None:
            slots = dict(manifest.slots) if isinstance(manifest, CaptureManifest) else {}
            manifest = self.checked_manifest(manifest)
            if self.manifests.get(owner) != manifest:
                self.choices.pop(owner, None)
            self.manifests[owner] = manifest
            self.slots[owner] = slots
        self.members = MappingProxyType({**self.members, owner: binding})

    def discard_partition(self, owner):
        self.prepared.discard(owner)
        self.plans.pop(owner, None)
        self.bags.pop(self.bag_id(owner), None)

    @property
    def ready(self):
        return self.members.keys() == self.manifests.keys()

    def confirm(self, actor, operation, guids):
        if not self.ready or actor not in self.members or not native_resident_party.token(operation):
            raise party.RuleError("native_wipe_selection_unavailable")
        if (len(guids) > MAX_KEEP or len(set(guids)) != len(guids) or not all(map(valid_guid, guids))):
            raise party.RuleError("native_wipe_invalid_selection")
        guids = tuple(sorted(guids))
        prior = self.choices.get(actor)
        if prior is not None:
            if prior[1] != guids:
                raise party.RuleError("native_wipe_selection_already_confirmed")
            return False
        manifest = self.manifests[actor]
        forced = sum(policy == "locked" for policy in manifest.values())
        limit = self.rules.keep_slots
        available = max(0, limit - forced) if limit is not None else 0
        if len(guids) > available or any(manifest.get(guid) != "selectable" for guid in guids):
            raise party.RuleError("native_wipe_selection_refused")
        self.choices[actor] = (operation, guids)
        return True

    @property
    def confirmed(self):
        return self.ready and self.choices.keys() == self.members.keys()

    def record_partition(self, actor, plan):
        if not self.confirmed or actor not in self.members or not isinstance(plan, PreparedPartition):
            raise party.RuleError("native_wipe_prepare_unconfirmed")
        manifest = self.manifests[actor]
        all_guids = (*plan.kept, *plan.dropped, *plan.discarded)
        kept = (set(manifest) if self.rules.keep_slots is None else
                set(self.choices[actor][1]) | {guid for guid, policy in manifest.items() if policy == "locked"})
        eligible_drops = {guid for guid, policy in manifest.items() if guid not in kept and policy != "excluded"}
        if (len(all_guids) != len(manifest) or set(all_guids) != manifest.keys() or set(plan.kept) != kept
                or not set(plan.dropped) <= eligible_drops
                or self.rules.drop_bone_pile and set(plan.dropped) != eligible_drops
                or bool(plan.dropped) != bool(plan.bag)):
            raise party.RuleError("native_wipe_partition_mismatch")
        prior = self.plans.get(actor)
        if prior is not None and prior != plan:
            raise party.RuleError("native_wipe_partition_changed")
        if plan.bag:
            identifier, position = plan.bag
            if identifier != self.bag_id(actor):
                raise party.RuleError("native_wipe_bag_identity_changed")
            area = self.visit[0]
            self.bags.setdefault(identifier, {
                "owner_id": actor, "position": {"map": area, "location": list(position)}, "count": len(plan.dropped),
                "escrow": {"slot": f"SFCoop_{identifier}", "map": area, "pending": True}, "claimed": False,
            })
        self.plans[actor] = plan

    def bag_id(self, actor):
        return uuid.uuid5(uuid.UUID(hex=self.identifier), actor).hex

    def publish_bags(self, state):
        if not self.bags:
            return
        bags = state.setdefault("native_backpacks", {})
        if any(identifier in bags and bags[identifier] != entry for identifier, entry in self.bags.items()):
            raise party.RuleError("native_wipe_bag_identity_conflict")
        # Source checkpoint flush replaces each pending escrow in this same record.
        # The destination therefore keeps the verified source generation.
        bags.update(self.bags)

    def prepare(self, actor, guids):
        if not self.confirmed or actor not in self.members or self.choices[actor][1] != guids:
            raise party.RuleError("native_wipe_prepare_unconfirmed")
        self.prepared.add(actor)

    @property
    def can_commit(self):
        return self.confirmed and self.prepared == self.members.keys()

    def view(self, owner):
        if not self.ready or owner not in self.members:
            return None
        return {"id": self.identifier, "limit": self.rules.keep_slots,
                "confirmed": list(self.choices[owner][1]) if owner in self.choices else None,
                "awaiting": len(self.members) - len(self.choices)}




class HostWipe:
    def __init__(self):
        self.draft = None
        self.shown = self.ack_pending = False
        self.recovery = self.travel = None
        self.arrived = set()
        self.settled_guests = {}
        self.retry_at = 0.0
        self.last_error = None

    @staticmethod
    async def command(bridge, visit, owner, pawn, identifier, verb, argument="-"):
        return await bridge.command(HOST, *visit, owner, pawn, identifier, verb, argument,
                                    timeout=1.5, update_status=False)

    def progress(self):
        # Local diagnostic only. Do not send inventory contents or owner IDs.
        draft = self.draft
        if not draft:
            return None
        travel = self.travel
        return dict(seats=len(draft.members), captured=len(draft.manifests),
                    chooser_shown=self.shown, confirmed=len(draft.choices),
                    host_confirmed="host" in draft.choices, plans=len(draft.plans),
                    prepared=len(draft.prepared), committing=draft.committing,
                    cross_map=travel is not None, departures=len(travel.confirmed) if travel else 0,
                    arrivals=len(self.arrived), recovered=self.recovery is not None,
                    last_error=self.last_error)

    def signature(self):
        if not self.draft:
            return None
        return (self.draft.identifier, len(self.draft.members), self.draft.ready, len(self.draft.choices), self.recovery is not None,
                len(self.draft.plans), self.draft.can_commit, self.draft.committing,
                tuple(self.settled_guests.items()),
                tuple(self.travel.placements) if self.travel else ())

    def accepts_replacement(self, owner):
        draft, travel = self.draft, self.travel
        return (owner != "host" and (draft is None or owner in draft.members
                and (self.recovery is not None or not draft.committing
                     or travel is not None and (not travel.source_started or bool(travel.vitals)))))

    def view(self, host, owner):
        draft = self.draft
        if not draft:
            return None
        travel = self.travel
        if travel and travel.anchor is not None:
            if (owner not in travel.placements or host.zone_epoch != travel.epoch
                    or host.last_game.get("map") != travel.route.destination or host.transitioning):
                return None
            return {"id": draft.identifier, "session": host.control.generation,
                    "epoch": travel.epoch, "map": travel.route.destination,
                    "arrival": [draft.epoch, draft.visit[0], travel.anchor, travel.placements[owner]]}
        if (travel and travel.vitals or draft.visit != native_resident_party.HostRecovery.current(host)
                or draft.epoch != host.zone_epoch):
            return None
        game_wipe = host.party["wipe"]
        if not game_wipe or owner not in game_wipe["roster"]:
            return None
        if self.recovery is not None and owner in self.settled_guests:
            pawn = self.settled_guests[owner]
            if native_resident_party.HostRecovery.pawns(host).get(owner) != pawn:
                return None
            anchor, placements = self.recovery
            return {"id": draft.identifier, "session": host.control.generation, "epoch": draft.epoch, "map": draft.visit[0],
                    "settled": [pawn, anchor, placements[owner][1]]}
        view = draft.view(owner)
        if view is not None:
            if draft.slots.get(owner):
                view["slots"] = draft.slots[owner]
            view.update(session=host.control.generation, epoch=draft.epoch, map=draft.visit[0],
                        drop=draft.rules.drop_bone_pile, lose=draft.rules.lose_slot_per_death)
            if owner in draft.plans:
                view["partition"] = draft.plans[owner].digest
            if travel and draft.can_commit and draft.committing:
                view["departure"] = [travel.epoch, travel.route.wire()]
            if self.recovery is not None:
                anchor, placements = self.recovery
                view["recovery"] = [anchor, placements[owner][1]]
        return view

    def action(self, host, actor, action, operation, target):
        epoch, identifier, guids = parse_choice(target)
        draft = self.draft
        travel = self.travel
        if (action == RESUMED and draft and self.recovery is not None and not guids
                and (identifier, epoch) == (draft.identifier, draft.epoch)
                and native_resident_party.token(operation) and actor in self.settled_guests
                and self.view(host, actor) is not None):
            self.arrived.add(actor)
            return {"wipe_id": identifier, "action": action}
        if (action == ARRIVED and draft and travel and travel.anchor is not None and not guids
                and (identifier, epoch) == (draft.identifier, travel.epoch)
                and native_resident_party.token(operation) and self.view(host, actor)
                and host.native_recipients().get(actor, {}).get("connected")):
            self.arrived.add(actor)
            return {"wipe_id": identifier, "action": action}
        injury = host.resident_party.casualties.get(actor)
        current = native_resident_party.HostRecovery
        if (not draft or not self.view(host, actor) or (identifier, epoch) != (draft.identifier, draft.epoch)
                or not native_resident_party.token(operation) or not injury
                or current.pawns(host).get(actor) != draft.members[actor].pawn
                or injury.serial != draft.members[actor].fatal):
            raise party.RuleError("native_wipe_scope_unavailable")
        if action == CHOOSE:
            if draft.confirm(actor, operation, guids):
                host.control.event("native_resident_wipe_choice", wipe_id=identifier, character_id=actor,
                                   selected=len(guids))
        elif action == PREPARED:
            if actor not in draft.plans:
                raise party.RuleError("native_wipe_host_plan_unavailable")
            draft.prepare(actor, guids)
            # The following snapshots can authorize a guest to commit for travel.
            if travel and draft.can_commit:
                pawns = current.pawns(host)
                if all(pawns.get(owner) == binding.pawn for owner, binding in draft.members.items()):
                    draft.committing = True
        elif action == DEPARTED and travel and draft.committing and actor in draft.prepared and not guids and draft.confirmed:
            travel.confirmed.add(actor)
        elif action == ARRIVED and self.recovery is not None and actor in draft.prepared and not guids:
            self.arrived.add(actor)
        else:
            raise party.RuleError("native_wipe_arrival_unavailable")
        return {"wipe_id": identifier, "action": action}

    async def advance(self, host, bridge, transport=None):
        if self.travel and self.travel.anchor is not None:
            # Departure and the destination checkpoint already settled this wipe.
            # An expired guest can rejoin from that checkpoint without holding the arrival barrier.
            active = set(host.roles().values())
            expected = (self.draft.members.keys() & active) - {"host"}
            if (host.zone_epoch == self.travel.epoch and host.last_game.get("map") == self.travel.route.destination
                    and not host.transitioning and expected <= self.arrived):
                host.control.event("native_resident_wipe_recovered", wipe_id=self.draft.identifier,
                                   map=self.travel.route.destination, confirmed=len(self.draft.members), travelled=True)
                self.reset()
            return
        visit = native_resident_party.HostRecovery.current(host)
        game_wipe = host.party["wipe"]
        if self.draft and self.draft.visit != visit:
            if visit is not None:
                self.reset()
            return
        now = time.monotonic()
        if not visit or not game_wipe or now < self.retry_at:
            return
        self.retry_at = now + RETRY_DELAY
        try:
            await self._advance(host, bridge, visit, game_wipe, transport)
        except (OSError, RuntimeError, ValueError) as error:
            if str(error) != self.last_error:
                self.last_error = str(error)
                host.control.event("native_resident_wipe_deferred", retain_fault=True, wipe_id=game_wipe["id"], reason=self.last_error)
        else:
            self.last_error = None

    async def _advance(self, host, bridge, visit, game_wipe, transport):
        if self.recovery is not None:
            await self._finish(host, bridge)
            return
        owners = host.resident_party.casualties
        pawns = native_resident_party.HostRecovery.pawns(host)
        identifier = game_wipe["id"]
        draft = self.draft
        if draft is not None and (draft.identifier, draft.epoch) != (identifier, host.zone_epoch):
            return
        travel = self.travel
        if draft and (draft.committing if travel is None else travel.source_started and not travel.vitals):
            # A reply can get lost after the game thread applied the wipe.
            # Read its result before requiring the original guest pawns.
            receipt = await self.command(bridge, visit, "host", draft.members["host"].pawn,
                                         identifier, "commit-status")
            if receipt is None:
                draft.committing = False
                if travel:
                    travel.source_started = False
            elif travel:
                self._accept_departure(draft, receipt)
            else:
                self._accept_recovery(host, draft, receipt)
                return
        if self.travel is None or not self.travel.source_started:
            active = set(host.roles().values())
            expired = set(game_wipe["roster"]) - active
            if expired:
                # Exclude expired characters from admission before the game-thread command can yield.
                game_wipe["roster"] = [owner for owner in game_wipe["roster"] if owner not in expired]
            if draft is not None:
                expired = draft.members.keys() - set(game_wipe["roster"])
                for owner in expired:
                    receipt = await self.command(bridge, visit, "host", draft.members["host"].pawn,
                                                 identifier, "retire", owner)
                    if receipt is not True:
                        # Recovery can have committed before the old game-thread reply was lost.
                        self._accept_recovery(host, draft, receipt)
                        game_wipe["roster"] = list(draft.members)
                        return
                    draft.retire(owner)
                    if self.travel:
                        draft.committing = False
                        self.travel.confirmed.discard(owner)
                    self._forget_wipe_member(game_wipe, owner)
            else:
                for owner in expired:
                    self._forget_wipe_member(game_wipe, owner)
        settled = bool(self.travel and self.travel.vitals)
        if settled:
            active = set(host.roles().values())
            game_wipe["roster"] = [owner for owner in game_wipe["roster"] if owner in active]
        members = {}
        for owner in game_wipe["roster"]:
            injury, pawn = owners.get(owner), pawns.get(owner)
            changed_pawn = (not injury or injury.pawn != pawn
                            or draft is not None and owner in draft.members and draft.members[owner].pawn != pawn)
            if changed_pawn or injury.applied != "downed":
                if (changed_pawn and self.accepts_replacement(owner) and native_resident_party.body(pawn)
                        and host.party["players"].get(owner, {}).get("downed") is True):
                    await self._rebind_guest(host, bridge, visit, identifier, owner, pawn)
                elif (owner != "host" and draft and self.shown and not draft.planning
                      and (local := owners.get("host")) and local.applied == "downed"
                      and pawns.get("host") == local.pawn == draft.members["host"].pawn
                      and ("host" not in draft.choices or self.ack_pending)):
                    await self._poll_host(host, bridge, draft, local.pawn)
                return
            members[owner] = Binding(injury.pawn, injury.serial)
        host_pawn = members["host"].pawn
        if self.draft is None:
            inspected = await self.command(bridge, visit, "host", host_pawn, identifier, "inspect")
            rules = inspected.rules if isinstance(inspected, TravelRoute) else inspected
            if isinstance(inspected, TravelRoute):
                if inspected.destination == visit[0]:
                    raise party.RuleError("native_wipe_invalid_travel_route")
                if (inspected.destination not in AUTHORED_MAPS | EXPANDED_MAPS
                        or inspected.destination not in host.allowed_maps):
                    refusal = await host.qualify_discovered_destination(bridge, inspected.destination, host.roles())
                    if refusal:
                        raise party.RuleError(refusal["error"])
                self.travel = WipeTravel(inspected)
            self.draft = Draft(identifier, visit, host.zone_epoch, members, rules)
        draft = self.draft
        expected = draft.members
        if settled:
            expected = {owner: binding for owner, binding in expected.items() if owner in active}
        if (draft.identifier, draft.epoch, expected) != (identifier, host.zone_epoch, members):
            return
        for owner, binding in members.items():
            if owner not in draft.manifests:
                draft.capture(owner, await self.command(bridge, visit, owner, binding.pawn, identifier, "capture"))
                return
        if not self.shown:
            argument = f"{draft.rules.keep_slots or 0}|pending"
            await self.command(bridge, visit, "host", host_pawn, identifier, "show", argument)
            self.shown = True
        if not draft.confirmed:
            if "host" not in draft.choices or self.ack_pending:
                await self._poll_host(host, bridge, draft, host_pawn)
            return
        if self.ack_pending:
            await self._poll_host(host, bridge, draft, host_pawn)
        for owner, binding in members.items():
            if owner in draft.plans:
                continue
            guids = draft.choices[owner][1]
            slot = f"SFCoop_{draft.bag_id(owner)}"
            # A timed-out command can still prepare a partition on the game thread.
            draft.planning = True
            plan = await self.command(bridge, visit, owner, binding.pawn, identifier, "prepare",
                                      draft.rules.argument(guids, slot))
            draft.record_partition(owner, plan)
            if owner == "host":
                draft.prepare(owner, guids)
            return
        if draft.can_commit:
            draft.committing = True
            if self.travel is None:
                await self._recover(host, bridge, draft, host_pawn)
            elif self.travel.confirmed == draft.members.keys() - {"host"}:
                await self._depart(host, bridge, transport, draft, host_pawn)

    async def _rebind_guest(self, host, bridge, visit, identifier, owner, pawn):
        draft, epoch = self.draft, host.zone_epoch
        settled = bool(self.travel and self.travel.vitals)
        if draft and not settled:
            # Keep the old partition unavailable while the game thread replaces it.
            draft.discard_partition(owner)
            if self.travel:
                draft.committing = False
                self.travel.confirmed.discard(owner)
        verb = "rebind-settled" if settled else "rebind"
        sequence = await self.command(bridge, visit, owner, pawn, identifier, verb)
        if not native_resident_party.serial(sequence):
            raise party.RuleError("native_wipe_rebind_unverified")
        manifest = await self.command(bridge, visit, owner, pawn, identifier, "capture") if draft and not settled else None
        game_wipe = host.party["wipe"]
        current = native_resident_party.HostRecovery
        if (current.current(host) != visit or host.zone_epoch != epoch or self.draft is not draft
                or not game_wipe or game_wipe["id"] != identifier or owner not in game_wipe["roster"]
                or current.pawns(host).get(owner) != pawn):
            return
        if draft:
            draft.rebind(owner, Binding(pawn, sequence), manifest)
        host.resident_party.casualties[owner] = native_resident_party.Casualty(pawn, sequence, applied="downed")
        host.control.event("native_resident_wipe_guest_rebound", wipe_id=identifier, character_id=owner)

    @staticmethod
    def _forget_wipe_member(game_wipe, owner):
        for field in ("players", "drop_positions", "choices"):
            game_wipe.get(field, {}).pop(owner, None)

    def reset(self):
        self.last_error = None
        self.draft = self.recovery = self.travel = None
        self.shown = self.ack_pending = False
        self.arrived.clear()
        self.settled_guests.clear()

    async def _depart(self, host, bridge, transport, draft, host_pawn):
        travel = self.travel
        roles = host.roles()
        actors = set(roles.values())
        allowed = set(draft.members)
        if not actors <= allowed or (not travel.vitals and actors != allowed):
            raise party.RuleError("native_wipe_travel_roster_changed")
        if host.travel_refusal(travel.route.destination, roles, respawning=True):
            raise party.RuleError("native_wipe_travel_unavailable")
        if not travel.vitals:
            # The game thread can commit after the reply deadline. Keep its
            # bindings and retry the same command once submission starts.
            travel.source_started = True
            vitals = await self.command(bridge, draft.visit, "host", host_pawn, draft.identifier, "depart")
            self._accept_departure(draft, vitals)
        host.transitioning = True
        try:
            result = await host.switch_zone(bridge, transport, travel.route.destination, None, roles,
                                            recheck_party=True, wipe_travel=travel)
        finally:
            host.transitioning = False
        if not result["ok"]:
            raise party.RuleError(result["error"])

    def _accept_departure(self, draft, vitals):
        if not isinstance(vitals, dict) or vitals.keys() != draft.members.keys():
            raise RuntimeError("The wipe departure receipt did not match the confirmed party")
        self.travel.vitals = vitals

    def checkpoint_party(self, host, travel):
        candidate = party.load_party(host.party)
        for member, maximum in travel.vitals.items():
            candidate["players"][member].update(health=maximum, max_health=maximum, downed=False)
        candidate["wipe"] = None
        self.draft.publish_bags(candidate)
        if native_dream.visit(candidate) and host.last_game.get("map") == travel.route.destination:
            candidate = native_dream.finish_after_wipe(candidate, self.draft.visit[0], travel.route.destination)
        return candidate

    def confirm_arrival(self, observed, travel):
        receipt = observed.get(STOCK_ARRIVAL)
        if (not isinstance(receipt, dict) or observed.get("map") != travel.route.destination
                or receipt.get("id") != self.draft.identifier or receipt.get("map") != travel.route.destination
                or not valid_anchor(anchor := receipt.get("anchor"))
                or anchor[3] != travel.route.bed or anchor[10:] != travel.route.arrival_rules()):
            raise RuntimeError("The game did not verify the saved stock rest arrival")
        travel.anchor = anchor

    async def place_returning_guest(self, host, bridge, owner, pawn, frame):
        travel, draft = self.travel, self.draft
        if (draft and self.recovery is not None and owner in draft.members
                and pawn != draft.members[owner].pawn and self.settled_guests.get(owner) != pawn):
            if (native_resident_party.HostRecovery.current(host) != draft.visit or host.zone_epoch != draft.epoch
                    or host.last_game.get("native_guest_save_rebound", {}).get(owner) != pawn):
                raise party.RuleError("native_wipe_settled_save_unavailable")
            await self.command(bridge, draft.visit, owner, pawn, draft.identifier, "settled-place")
            self.arrived.discard(owner)
            self.settled_guests[owner] = pawn
            host.resident_party.casualties.pop(owner, None)
            host.control.event("native_resident_wipe_settled_guest_placed", wipe_id=draft.identifier, character_id=owner)
            return
        if not travel or travel.anchor is None or not draft or owner not in draft.members:
            return
        if (host.zone_epoch != travel.epoch or host.last_game.get("map") != travel.route.destination
                or not frame or frame != travel.generations.get(owner)):
            raise party.RuleError("native_wipe_arrival_visit_changed")
        scope, visit = host.last_game.get("save_scope"), host.last_game.get(native_resident_party.VISIT_ROW)
        if not native_resident_party.token(scope) or not native_resident_party.serial(visit):
            raise party.RuleError("native_wipe_arrival_host_unavailable")
        position = travel.position(draft.members.keys(), owner)
        argument = "|".join((draft.epoch, draft.visit[0], *travel.anchor[1:], owner, *position))
        travel.placements[owner] = await self.command(
            bridge, (travel.route.destination, scope, visit), owner, pawn, draft.identifier, "place", argument,
        )

    async def _recover(self, host, bridge, draft, host_pawn):
        receipt = await self.command(bridge, draft.visit, "host", host_pawn, draft.identifier, "recover")
        self._accept_recovery(host, draft, receipt)

    def _accept_recovery(self, host, draft, receipt):
        anchor, placements = receipt
        if (placements.keys() != draft.members.keys()
                or any(pawn != draft.members[owner].pawn for owner, (pawn, _) in placements.items())
                or native_resident_party.HostRecovery.current(host) != draft.visit or host.zone_epoch != draft.epoch):
            raise RuntimeError("The stock recovery receipt did not match the confirmed party")
        draft.publish_bags(host.party)
        for owner, (_, values) in placements.items():
            maximum = float(values[3])
            host.party["players"][owner].update(health=maximum, max_health=maximum, downed=False)
        self.recovery = anchor, placements

    async def _finish(self, host, bridge):
        draft = self.draft
        casualties = host.resident_party.casualties
        # Recovery has already applied every confirmed partition. The active roster
        # includes disconnected guests during grace and drops them on expiry.
        active = draft.members.keys() & set(host.roles().values())
        if (not (active - {"host"}) <= self.arrived
                or any(owner not in self.settled_guests
                       and (owner not in casualties or casualties[owner].applied != "standing") for owner in active)):
            return
        await self.command(bridge, draft.visit, "host", draft.members["host"].pawn, draft.identifier, "close")
        host.party["wipe"] = None
        host.control.event("native_resident_wipe_recovered", wipe_id=draft.identifier, map=draft.visit[0],
                           confirmed=len(draft.members))
        self.reset()

    async def _poll_host(self, host, bridge, draft, host_pawn):
        identifier, visit = draft.identifier, draft.visit
        selected = await self.command(bridge, visit, "host", host_pawn, identifier, "poll")
        if not selected:
            self.ack_pending = False
            return
        sequence, guids = selected
        operation = uuid.uuid5(bridge.input_namespace, f"{identifier}:wipe-choice:{sequence}").hex
        self.ack_pending = True
        try:
            self.action(host, "host", CHOOSE, operation, f"{draft.epoch}@{identifier}@{encode_selection(guids)}")
        except party.RuleError:
            await self.command(bridge, visit, "host", host_pawn, identifier, "ack", f"{sequence}|0")
            self.ack_pending = False
            raise
        await self.command(bridge, visit, "host", host_pawn, identifier, "ack", f"{sequence}|1")
        self.ack_pending = False


class GuestWipe:
    def __init__(self):
        self.to_host = {}
        self.key = None
        self.settled_key = None
        self.travel_origin = None
        self.departed = False
        self.captured = self.shown = self.prepared = self.recovered = self.closed = self.arrived = False
        self.retry_at = 0.0
        self.last_error = None

    @staticmethod
    def frame(client):
        scope = client.stock_interaction_scope()
        frame = client.gameplay.get(FRAME)
        if (not scope or not isinstance(frame, dict) or "arrival" in frame or time.monotonic() - client.gameplay_seen >= 3
                or (frame.get("session"), frame.get("epoch"), frame.get("map")) != scope[:3]
                or not native_resident_party.token(frame.get("id"))):
            return None
        limit, choices, awaiting = frame.get("limit"), frame.get("confirmed"), frame.get("awaiting")
        if (limit is not None and (type(limit) is not int or not 0 <= limit <= MAX_KEEP) or
                type(awaiting) is not int or not 0 <= awaiting <= MAX_SEATS or
                (choices is None and not awaiting) or
                (choices is not None and (type(choices) is not list or len(choices) > (limit or 0)
                 or not all(map(valid_guid, choices)) or sorted(set(choices)) != choices)) or
                type(frame.get("drop")) is not bool or type(frame.get("lose")) is not bool):
            return None
        save = client.last_game.get("save_scope")
        if not native_resident_party.token(save):
            return None
        recovery = frame.get("recovery")
        if recovery is not None and (awaiting or not isinstance(recovery, list) or len(recovery) != 2
                                     or not valid_anchor(recovery[0]) or not valid_position(recovery[1])):
            return None
        return (*scope, save, frame["id"]), Rules(limit, frame["drop"], frame["lose"]), choices, awaiting, recovery

    @staticmethod
    async def command(client, key, verb, argument="-"):
        session, epoch, area, pawn, save, identifier = key
        return await client.bridge.command(GUEST, session, epoch, area, save, pawn, identifier, verb, argument,
                                           timeout=1.5, update_status=False)

    def blocks_projection(self, client):
        settled = self.settled_frame(client)
        if settled is not None:
            return self.settled_key != settled[0] or not self.recovered
        frame = self.frame(client)
        return bool(frame and frame[-1] is not None and (self.key != frame[0] or not self.recovered))

    async def sync(self, client):
        now = time.monotonic()
        if now >= self.retry_at:
            if await self._sync_settled(client) or await self._sync_arrival(client):
                return
        frame = self.frame(client)
        if frame is None or now < self.retry_at:
            return
        self.retry_at = now + RETRY_DELAY
        key, rules, choices, awaiting, recovery = frame
        if self.key != key:
            self.key = key
            self.captured = self.shown = self.prepared = self.ack_pending = False
            self.recovered = self.closed = self.arrived = self.departed = False
        try:
            if not self.captured:
                capture = await self.command(client, key, "capture")
                slots = client.gameplay[FRAME].get("slots", {})
                self.to_host = capture.aliases(slots) if isinstance(capture, CaptureManifest) else {}
                self.captured = True
            to_local = {remote: local for local, remote in self.to_host.items()}
            local_choices = None if choices is None else sorted(to_local.get(g, g) for g in choices)
            if not self.shown:
                chosen = "pending" if choices is None else encode_selection(local_choices)
                await self.command(client, key, "show", f"{rules.keep_slots or 0}|{chosen}")
                self.shown = True
            if choices is None or self.ack_pending:
                await self._poll(client, key)
            digest = client.gameplay.get(FRAME, {}).get("partition")
            if not awaiting and not self.prepared and isinstance(digest, str) and PARTITION_DIGEST.fullmatch(digest):
                plan = await self.command(client, key, "prepare", rules.argument(local_choices))
                if not isinstance(plan, PreparedPartition):
                    raise party.RuleError("native_wipe_guest_partition_mismatch")
                if rules.keep_slots is None:
                    # Preserve leaves each seat's live inventory intact, so its retained GUIDs may differ.
                    valid_plan = not (choices or plan.dropped or plan.discarded or plan.bag is not None)
                else:
                    translated = PreparedPartition(*(tuple(self.to_host.get(g, g) for g in getattr(plan, name))
                                                      for name in DISPOSITIONS))
                    valid_plan = translated.digest == digest
                if not valid_plan:
                    raise party.RuleError("native_wipe_guest_partition_mismatch")
                await self._send(client, key, PREPARED, "prepared", choices)
                self.prepared = True
            departure = client.gameplay.get(FRAME, {}).get("departure")
            if departure is not None and self.prepared and not awaiting and not self.departed:
                await self._depart(client, key, rules, departure)
            if recovery is not None and self.prepared:
                await self._recover(client, key, recovery)
        except (OSError, RuntimeError, ValueError) as error:
            if str(error) != self.last_error:
                self.last_error = str(error)
                client.control.event("native_resident_wipe_deferred", retain_fault=True, wipe_id=key[-1], reason=self.last_error)
        else:
            self.last_error = None

    @staticmethod
    def settled_frame(client):
        frame = client.gameplay.get(FRAME)
        if not isinstance(frame, dict) or time.monotonic() - client.gameplay_seen >= 3:
            return None
        notice = frame.get("settled")
        if not isinstance(notice, list) or len(notice) != 3:
            return None
        authority, anchor, position = notice
        visit = client.guest_inventory_bootstrap.visit(client)
        save, identifier = client.last_game.get("save_scope"), frame.get("id")
        if (visit is None or (visit.session, visit.epoch, visit.area) != (frame.get("session"), frame.get("epoch"), frame.get("map"))
                or not native_resident_party.token(save) or not native_resident_party.token(identifier)
                or not native_resident_party.body(authority) or not valid_anchor(anchor) or not valid_position(position)):
            return None
        return (visit.session, visit.epoch, visit.area, visit.pawn, save, identifier, authority), anchor, position

    async def _sync_settled(self, client):
        frame = self.settled_frame(client)
        if frame is None:
            return False
        identity, anchor, position = frame
        key, authority = identity[:-1], identity[-1]
        self.retry_at = time.monotonic() + RETRY_DELAY
        try:
            if self.settled_key != identity:
                # Force a new inventory receipt even if the same runtime retained
                # its local save before the host committed the wipe.
                await client.guest_inventory_bootstrap.refresh()
                self.settled_key = identity
                self.recovered = self.closed = self.arrived = False
            if not client.guest_inventory_bootstrap.ready(client):
                return True
            if not self.recovered:
                owner = client.invite["character_id"]
                await self.command(client, key, "settled-place", "|".join((*anchor[1:], owner, *position)))
                self.recovered = True
            if not self.closed:
                await self.command(client, key, "close")
                self.closed = True
            if not self.arrived:
                await self._send(client, key, RESUMED, authority, ())
                self.arrived = True
        except (OSError, RuntimeError, ValueError) as error:
            if str(error) != self.last_error:
                self.last_error = str(error)
                client.control.event("native_resident_wipe_deferred", retain_fault=True, wipe_id=key[-1], reason=self.last_error)
        else:
            self.last_error = None
        return True

    async def _depart(self, client, key, rules, departure):
        session, epoch, area, _, save, identifier = key
        if (not isinstance(departure, list) or len(departure) != 2
                or not native_resident_party.token(departure[0]) or epoch == departure[0]):
            raise party.RuleError("native_wipe_departure_invalid_visit")
        arriving, raw = departure
        route = TravelRoute.parse(raw, rules)
        if area == route.destination:
            raise party.RuleError("native_wipe_departure_invalid_visit")
        lineage = (session, epoch, area, save, identifier, arriving, route.destination)
        result = await self.command(client, key, "depart", "|".join((arriving, *route.wire())))
        if set(result) != {client.invite.get("character_id")}:
            raise RuntimeError("The wipe departure did not verify the enrolled guest")
        self.travel_origin = lineage
        await self._send(client, key, DEPARTED, "departed", ())
        self.departed = True

    async def _sync_arrival(self, client):
        frame = client.gameplay.get(FRAME)
        if not isinstance(frame, dict) or "arrival" not in frame:
            return False
        scope = client.stock_interaction_scope()
        arrival = frame["arrival"]
        if (not scope or time.monotonic() - client.gameplay_seen >= 3
                or not isinstance(arrival, list) or len(arrival) != 4):
            return True
        previous, origin, anchor, position = arrival
        session, epoch, area, pawn = scope
        save, identifier = client.last_game.get("save_scope"), frame.get("id")
        expected = (session, previous, origin, save, identifier, epoch, area)
        if ((self.travel_origin is not None and expected != self.travel_origin)
                or (session, epoch, area) != (frame.get("session"), frame.get("epoch"), frame.get("map"))
                or not all(map(native_resident_party.token, (previous, save, identifier))) or previous == epoch
                or not native_map_preflight.valid_campaign_package(origin) or origin == area
                or not valid_anchor(anchor) or not valid_position(position)):
            return True
        key = (*scope, save, identifier)
        if self.key != key:
            self.key = key
            self.recovered = self.arrived = False
        self.retry_at = time.monotonic() + RETRY_DELAY
        try:
            if not self.recovered:
                owner = client.invite["character_id"]
                # The host sends a destination receipt after rebinding and placing
                # the exact committed guest generation, even after a client restart.
                verb = "arrive" if self.travel_origin is not None else "resume-arrival"
                await self.command(client, key, verb, "|".join((previous, origin, *anchor[1:], owner, *position)))
                self.recovered = True
            if not self.arrived:
                await self._send(client, key, ARRIVED, "arrived", ())
                self.arrived = True
        except (OSError, RuntimeError, ValueError) as error:
            if str(error) != self.last_error:
                self.last_error = str(error)
                client.control.event("native_resident_wipe_deferred", retain_fault=True, wipe_id=identifier, reason=self.last_error)
        return True

    async def _recover(self, client, key, recovery):
        anchor, position = recovery
        if not self.recovered:
            owner = client.invite["character_id"]
            if not native_resident_party.character(owner) or owner == "host":
                raise RuntimeError("The stock wipe recovery requires an enrolled guest")
            await self.command(client, key, "recover", "|".join((*anchor[1:], owner, *position)))
            self.recovered = True
        if not self.closed:
            await self.command(client, key, "close")
            self.closed = True
        if not self.arrived:
            await self._send(client, key, ARRIVED, "ready", ())
            self.arrived = True

    @staticmethod
    async def _send(client, key, action, sequence, guids):
        _, epoch, _, _, _, identifier = key
        operation = uuid.uuid5(client.bridge.input_namespace, f"{identifier}:{action}:{sequence}").hex
        receipt = await client.gameplay_action(action, operation, f"{epoch}@{identifier}@{encode_selection(guids)}")
        if (receipt.get("wipe_id"), receipt.get("action")) != (identifier, action):
            raise RuntimeError("The host returned a different stock wipe action")

    async def _poll(self, client, key):
        selected = await self.command(client, key, "poll")
        if not selected:
            self.ack_pending = False
            return
        sequence, guids = selected
        self.ack_pending = True
        try:
            await self._send(client, key, CHOOSE, sequence, sorted(self.to_host.get(g, g) for g in guids))
        except ValueError as error:
            if str(error) in {"native_wipe_invalid_selection", "native_wipe_selection_refused"}:
                await self.command(client, key, "ack", f"{sequence}|0")
                self.ack_pending = False
            # The frozen selection and operation survive temporary scope refusals.
            raise
        await self.command(client, key, "ack", f"{sequence}|1")
        self.ack_pending = False

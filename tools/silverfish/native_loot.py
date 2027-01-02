"""Commit and share host-authoritative rolls for qualified stock crates."""

import asyncio
import time
import uuid

from . import native_host_save, native_inventory_grant, native_pickup_audio, native_stock_door, party
from .authored_cash import CASH_RANGES
from .authored_loot import (CRATES, DEFERRED_PRY_CLASSES, LEGACY_CRATE, crate_area, key_unlock_only, lockable_container,
                            loot_capacity, random_lid, resident_dumpster, resident_placed_crate, resident_vehicle,
                            runtime_crate, valid_lid_angle, valid_loot_trait_calls)
from .local_bridge import LocalCommandNotSubmitted, LocalCommandReplyUnavailable, command_with_receipt
from .native_gold import valid_guid
from .resident_projection_retry import projection_binding


CRATE = LEGACY_CRATE
STATE_KEY = "native_loot_rolls"
ROLL_REVISION = "native_loot_roll_revision"
CRATE_DIAGNOSTIC = "native-loot-crate-diagnostic"
CRATE_DIAGNOSTICS = "native_loot_crate_diagnostics"
RETIRED = "native_loot_retired_rolls"
RUNTIME_ENDED = "native_runtime_crates_ended"
REPLENISHED = "native_replenished_crates"
REPLENISHMENT_CHECK = "native-loot-replenishment-check"
REPLENISHMENT_REPLY = "native-loot-replenishment-reply"
REPLENISHMENT_RESULTS = "native_loot_replenishment_results"
REPLENISHMENT_PENDING = "native_loot_replenishment_pending"
PROJECTION_PERMISSION = "native-loot-projection-permission"
VEHICLE_LOCKS = "native_loot_vehicle_locks"
STOCK_ALARMS = "native_loot_stock_alarms"
POWER_BOX_STATES = "native_loot_power_boxes"
ELECTRONIC_OPENS = "native_loot_electronic_powered_opens"
ELECTRONIC_POWER_FIXTURE = "native-loot-electronic-power-fixture"
KEY_UNLOCKS = "native_loot_key_unlocks"
UNLOCK_RESULT = "native_loot_unlock"
TORCH_USE = "native-guest-vehicle-blowtorch"
TORCH_RESULT = "native_guest_blowtorch"
CROWBAR_USE = "native-guest-vehicle-crowbar"
CROWBAR_RESULT = "native_guest_crowbar"
LOCKPICK = "native-loot-guest-lockpick"
LOCKPICK_RESIDENT = "native-resident-lockpick"
LOCKPICK_PROJECT = "native-resident-lockpick-project"
CRATE_UNLOCKS = "native_resident_crate_unlocks"
UNLOCK_STREAM_GENERATION = "native_resident_unlock_stream_generation"
LOCKPICK_RESIDENT_INPUT = b"native-resident-lockpick-input\t"
LOCKPICK_INPUTS = "native_loot_lockpick_inputs"
LOCKPICK_RESULT = "native_loot_lockpick_result"
PRY_TOOL_ACTIONS = {"blowtorch": TORCH_USE, "crowbar": CROWBAR_USE}
PRY_TOOL_RESULTS = {"blowtorch": TORCH_RESULT, "crowbar": CROWBAR_RESULT}
STACK_MERGE_TAG = "native-loot-stack-merge"
FORCED_ROLL_STATUS = "opened_fixture_seeded"
SPECIAL_MEMORY_CAPABILITY = "native_loot_special_memory"
INSPECTION_BYTES = "native_loot_inspection_reply_bytes"
OPEN_REPLY_BYTES = "native_loot_open_reply_bytes"
LID_TARGET_REPLY = "native-loot-lid-target"
CLAIM = "native-loot-claim"
CLAIM_RECOVER = "native-loot-claim-recover"
_PROJECTED_ITEM = "item:"
CLAIM_ORIGIN_PENDING = "native_loot_origin_pending"
CLAIM_REPLY_HEADER = "native-pickup-claim-reply\t1\n"
CLAIM_REPLY_BYTES = "native_pickup_claim_reply_bytes"




def copy_pending_loot(state, *ledgers, character=None, cash=False):
    """Copy the sections changed by a verified loot action committed in memory."""
    candidate = state.copy()
    for ledger in ledgers:
        if ledger in state:
            candidate[ledger] = state[ledger].copy()
    if character is not None:
        receipts = state["receipts"]
        candidate["receipts"] = dict(receipts)
        candidate["receipts"][character] = list(receipts.get(character, ()))
    if cash:
        candidate["economy"] = state["economy"].copy()
    return candidate


async def submit_loot_command(host, bridge, action, operation_id, *arguments, timeout, prior_mutation=False,
                              recover=None):
    try:
        if recover is not None:
            return await command_with_receipt(bridge, (action, *arguments), (recover, *arguments), timeout=timeout)
        return await bridge.command(action, *arguments, timeout=timeout)
    except LocalCommandNotSubmitted as error:
        # An unclaimed ticket cannot have changed the game. A preceding tool
        # action may already have changed a lock or charge in this transaction.
        if prior_mutation:
            raise
        host.native_checkpoint_unsafe = False
        host.control.event("native_loot_command_not_submitted", action=action, operation_id=operation_id, reason=str(error))
        raise party.RuleError("native_loot_bridge_busy") from error


def public_roll(roll: dict) -> dict:
    return {key: value for key, value in roll.items() if key not in {"escrow", "runtime_visit"}}


def remember_claim_snapshot(host, bridge, snapshot):
    if CLAIM_REPLY_BYTES not in snapshot:
        host.last_game, host.last_seen = snapshot, time.monotonic()
    elif "native_wallet" in snapshot:
        host.last_game = bridge.remember_local_wallet(host.last_game, snapshot)


async def flush_pending_escrows(host, bridge, state):
    from . import (native_enemy_loot, native_guest_drop_record, native_meet_broker, native_mosby_tape,
                   native_prototype_drill, native_stock_enemy_drops, native_subway_valve, native_wire_quest)

    ledgers = (STATE_KEY, native_stock_enemy_drops.STATE, native_enemy_loot.STATE_KEY,
               native_guest_drop_record.STATE, "native_backpacks")
    pending = {(ledger, identity): roll["escrow"]
               for ledger in ledgers
               for identity, roll in state.get(ledger, {}).items()
               if (roll.get("escrow") or {}).get("pending") is True
               and (ledger != STATE_KEY or not runtime_crate(identity))}
    for ledger in (native_wire_quest.REWARD_KEY, native_meet_broker.REWARDS.key, native_mosby_tape.REWARDS,
                   native_prototype_drill.REWARDS, native_subway_valve.PENDING):
        escrow = state.get(ledger, {}).get("escrow", {})
        if escrow.get("pending") is True:
            pending[(ledger, None)] = escrow
    if not pending:
        return state, {}
    slots = [row["slot"] for row in pending.values()]
    for start in range(0, len(slots), 16):
        snapshot = await bridge.command("native-loot-flush-escrows", *slots[start:start + 16])
        if snapshot.get("state") != "hosting" or snapshot.get("map") != host.last_game.get("map"):
            raise RuntimeError("The stock loot escrow save changed campaign map")
        host.last_game, host.last_seen = snapshot, time.monotonic()

    def read_frames():
        return {key: native_host_save.record(host.native_profile, row["slot"], row["map"], flush=True)
                for key, row in pending.items()}

    records = await asyncio.to_thread(read_frames)
    updated = dict(state)
    for ledger in {key[0] for key in records}:
        updated[ledger] = dict(state[ledger])
    for (ledger, identity), frame in records.items():
        if identity is None:
            updated[ledger]["escrow"] = frame
        else:
            updated[ledger][identity] = dict(state[ledger][identity], escrow=frame)
    return updated, records


def checkpoint_party(state):
    """Save authored loot and player ownership. Runtime actors belong to the live world."""
    if not any(runtime_crate(crate) for crate in state.get(STATE_KEY, {})) and not any(
            runtime_crate(crate) for crate in state.get(RETIRED, {}).values()):
        return state
    receipts = {character: [receipt for receipt in entries
                            if not runtime_crate(receipt["result"].get("native_loot_roll", {}).get("crate"))]
                for character, entries in state["receipts"].items()}
    return {**state, "receipts": receipts,
            STATE_KEY: {crate: roll for crate, roll in state.get(STATE_KEY, {}).items() if not runtime_crate(crate)},
            RETIRED: {key: crate for key, crate in state.get(RETIRED, {}).items() if not runtime_crate(crate)}}


def runtime_ended(host, crate, roll):
    return runtime_crate(crate) and (crate in host.last_game.get(RUNTIME_ENDED, {})
                                    or bool(roll and roll.get("runtime_visit") != host.zone_epoch))


async def retire_runtime_crates(host, bridge):
    game = host.last_game
    if (game.get("state") != "hosting" or host.stopping or host.transitioning
            or host.native_checkpoint_unsafe or host.party.get("wipe")):
        return
    observed = (host.zone_epoch, tuple(game.get(RUNTIME_ENDED, {})))
    if observed == host.runtime_crate_sweep:
        return
    rolls = host.party.get(STATE_KEY, {})
    retired = {crate: roll for crate, roll in rolls.items() if runtime_ended(host, crate, roll)}
    if not retired:
        host.runtime_crate_sweep = observed
        return
    slots = [roll["escrow"]["slot"] for roll in retired.values()]
    for start in range(0, len(slots), 16):
        await bridge.command("native-loot-retire-runtime-escrows", *slots[start:start + 16], update_status=False)
    candidate = copy_pending_loot(host.party, STATE_KEY)
    candidate["receipts"] = {
        character: [receipt for receipt in entries
                    if receipt["result"].get("native_loot_roll", {}).get("crate") not in retired]
        for character, entries in candidate["receipts"].items()
    }
    for crate, roll in retired.items():
        del candidate[STATE_KEY][crate]
        host.control.event("native_runtime_loot_retired", crate=crate, roll_id=roll["id"])
    host.party = candidate
    host.runtime_crate_sweep = observed


def pry_defers_unlock(crate: str) -> bool:
    return crate.partition(" ")[0] in DEFERRED_PRY_CLASSES


def _scope(host, character: str) -> str:
    if character == "host":
        return host.last_game.get("pawns", {}).get("local", {}).get("name", "")
    record = host.native_recipients().get(character, {})
    return record.get("pawn", "") if record.get("connected") else ""


def queue_guest_pickup_save(host, character: str, pawn: str, source_game: dict) -> None:
    """Retain the current guest frame after a stock pickup settles."""
    if current_pawn := _scope(host, character):
        host.queue_guest_save(character, current_pawn)
    elif character not in host.pending_guest_saves:
        # The native pickup retained the detached save before its receipt could
        # outlive the pawn. Use the last exact frame if there is no newer one.
        host.queue_guest_save(character, pawn, game=source_game)


def interactions(game: dict, last_sequence: int) -> list[tuple[int, str, str]]:
    proofs = game.get("native_loot_crate_interactions", [game.get("native_loot_crate_interaction", {})])
    pawn = game.get("pawns", {}).get("local", {}).get("name")
    area = game.get("map")
    pending = {}
    for proof in proofs:
        crate, sequence, entry = (proof.get(key) for key in ("crate", "sequence", "entry"))
        if (area and crate_area(crate) == area and pawn
                and type(sequence) is int and last_sequence < sequence < 2**53
                and (proof.get("map"), proof.get("pawn")) == (area, pawn)
                and (entry in ("stock", "fixture") or (entry == "pried"
                     and game.get("state") == "hosting" and lockable_container(crate, area)))):
            pending[sequence] = (sequence, crate, entry)
    return sorted(pending.values())


class OpenIntents:
    """Merge early stock F receipts with the compatible status stream."""

    def __init__(self) -> None:
        self.last_status = 0
        self.early = set()

    def take(self, game: dict, inputs: list[bytes]) -> list[tuple[int, str, str, str]]:
        status = interactions(game, self.last_status)
        pending = {sequence: (sequence, crate, entry, "status") for sequence, crate, entry in status}
        area, pawn = game.get("map"), game.get("pawns", {}).get("local", {}).get("name")
        if area and pawn and game.get("state") in ("hosting", "connected"):
            for record in inputs:
                try:
                    fields = record.decode("ascii").rstrip("\n").split("\t")
                except UnicodeError:
                    continue
                if len(fields) != 5:
                    continue
                tag, source, crate, owner, raw_sequence = fields
                if (tag != "loot-crate-open" or source != area or owner != pawn or crate_area(crate) != area
                        or not 0 < len(raw_sequence) <= 16 or not raw_sequence.isdigit()):
                    continue
                sequence = int(raw_sequence)
                if self.last_status < sequence < 2**53:
                    pending.setdefault(sequence, (sequence, crate, "stock", "memory_input"))

        ready = []
        for sequence, crate, entry, source in sorted(pending.values()):
            if sequence in self.early:
                continue
            if source == "memory_input":
                # If status stops advancing, let its existing fallback handle later inputs.
                if len(self.early) >= 128:
                    continue
                self.early.add(sequence)
            ready.append((sequence, crate, entry, source))
        if status:
            self.last_status = status[-1][0]
            self.early = {sequence for sequence in self.early if sequence > self.last_status}
        return ready


def interaction(game: dict, last_sequence: int) -> tuple[int, str] | None:
    pending = interactions(game, last_sequence)
    if pending:
        sequence, crate, _ = pending[-1]
        return sequence, crate


def rolls_in_area(rolls: dict, area: str) -> dict:
    return {crate: roll for crate, roll in rolls.items()
            if area and (roll.get("crate"), roll.get("map")) == (crate, area) and crate_area(crate) == area}


def published(rolls: dict, area: str, *, game=None, awaiting_stock=()) -> dict:
    replenished = _replenished(game, rolls) if game is not None else {}
    return {crate: public_roll(roll) for crate, roll in rolls_in_area(rolls, area).items()
            if crate not in replenished and crate not in awaiting_stock}


def published_for_host(host, area: str) -> dict:
    observer = getattr(host, "resident_crate_replenishment", None)
    pending = observer.pending(host) if observer is not None else ()
    return published(host.party.get(STATE_KEY, {}), area, game=host.last_game, awaiting_stock=pending)


class RollPublication:
    """Order roll generations and claims across snapshots and interaction replies."""

    def __init__(self):
        self.scope = None
        self.revision = 0
        self.visible = {}

    def observe(self, rolls, scope):
        if self.scope != scope:
            self.scope = scope
            self.revision = 0
            self.visible = {}
        # Capture values because physics updates may mutate the roll in place.
        visible = {crate: (roll["id"], tuple((item["guid"], item.get("claimed_by")) for item in roll["items"]))
                   for crate, roll in rolls.items()}
        if visible != self.visible:
            self.visible = visible
            self.revision += 1
        return self.revision


class GuestRollView:
    def __init__(self):
        self.scope = None
        self.snapshot_revision = -1
        self.receipts = {}

    def _visit(self, scope):
        if self.scope != scope:
            self.scope = scope
            self.snapshot_revision = -1
            self.receipts.clear()

    def accept(self, gameplay, scope, reply):
        self._visit(scope)
        roll = reply.get("native_loot_roll")
        revision = reply.get(ROLL_REVISION)
        if not isinstance(roll, dict) or type(revision) is not int or revision <= self.snapshot_revision:
            return False
        crate, area = roll.get("crate"), scope[2]
        if crate_area(crate) != area or roll.get("map") != area:
            return False
        if crate in self.receipts and revision <= self.receipts[crate][0]:
            return False
        self.receipts[crate] = revision, roll
        gameplay[STATE_KEY] = {**gameplay.get(STATE_KEY, {}), crate: roll}
        return True

    def reconcile(self, gameplay, scope):
        self._visit(scope)
        revision = gameplay.get(ROLL_REVISION)
        if type(revision) is int:
            self.snapshot_revision = revision
            self.receipts = {crate: entry for crate, entry in self.receipts.items() if entry[0] > revision}
        if self.receipts:
            gameplay[STATE_KEY] = {**gameplay.get(STATE_KEY, {}),
                                   **{crate: roll for crate, (_, roll) in self.receipts.items()}}


def _replenished(game, rolls):
    if game.get("state") != "hosting":
        return {}
    area = game.get("map")
    pawn = game.get("pawns", {}).get("local", {}).get("name")
    observed = game.get(REPLENISHED, {})
    stock = game.get("native_loot_crates", {})
    if not pawn or area is None:
        return {}
    return {crate: roll for crate, proof in observed.items()
            if crate_area(crate) == area and (roll := rolls.get(crate))
            and (roll.get("crate"), roll.get("map")) == (crate, area)
            and proof == dict(map=area, crate=crate, pawn=pawn)
            and stock.get(crate, {}).get("state") == "ready"}


async def retire_replenished(host, bridge):
    if host.stopping or host.transitioning or host.native_checkpoint_unsafe or host.party.get("wipe"):
        return
    game = host.last_game
    scope = _replenishment_scope(host)
    candidates = _replenished(game, host.party.get(STATE_KEY, {}))
    expired = {}
    for crate, roll in candidates.items():
        # The paced status scan can still hold the pre-open ready row after a
        # compact open reply. Confirm the live crate before releasing its roll.
        report = (await crate_diagnostic(bridge, game, crate))["native_loot_crate_diagnostic"]
        if (report.get("scope") == "active" and report.get("looted") is False
                and report.get("box") == "live" and report.get("collision") in (1, 3)):
            expired[crate] = roll
    await _retire_replenished(host, bridge, expired, scope=scope)


def _replenishment_scope(host):
    game = host.last_game
    return (game.get("map"), game.get("save_scope"), getattr(host, "zone_epoch", None), _scope(host, "host"))


def parse_replenishment_reply(raw, request):
    rows = [row.split("\t") for row in raw.splitlines()] if raw.endswith("\n") and len(raw) <= 6144 else []
    if (not rows or len(request) < 7 or len(request) > 14 or len(rows[0]) != 8
            or rows[0][:7] != [REPLENISHMENT_REPLY, "1", request[0], *request[2:6]]
            or rows[0][7] not in ("accepted", "unavailable")):
        raise RuntimeError("The stock crate replenishment reply did not match the host visit")
    results = {}
    for row in rows[1:]:
        if (rows[0][7] != "accepted" or len(row) != 3 or row[0] != "stock-crate"
                or row[1] not in request[6:] or row[1] in results
                or row[2] not in ("retained", "replenished", "unavailable", "expired")
                or row[2] == "expired" and not row[1].startswith("project:")):
            raise RuntimeError("The stock crate replenishment reply did not match the requested crates")
        results[row[1]] = row[2]
    if rows[0][7] == "accepted" and results.keys() != set(request[6:]):
        raise RuntimeError("The stock crate replenishment reply omitted a requested crate")
    return {REPLENISHMENT_RESULTS: results if rows[0][7] == "accepted" else None}


async def read_streamed_roll_status(bridge, scope, crate):
    source = "project:" + crate
    try:
        reply = await bridge.command(REPLENISHMENT_CHECK, *scope, source, timeout=.75,
                                     update_status=False, skip_if_busy=True)
    except (LocalCommandNotSubmitted, LocalCommandReplyUnavailable, TimeoutError):
        return "unavailable"
    return (reply.get(REPLENISHMENT_RESULTS) or {}).get(source, "unavailable")


async def permit_streamed_projection(host, bridge, character, target):
    parts = target.split("@", 2) if isinstance(target, str) else ()
    scope = _replenishment_scope(host)
    if len(parts) != 3 or not all(scope):
        raise party.RuleError("native_loot_projection_scope_unavailable")
    epoch, roll_id, crate = parts

    def matches():
        return (_replenishment_scope(host) == scope and host.last_game.get("state") == "hosting"
                and not (host.transitioning or host.stopping or host.native_checkpoint_unsafe)
                and _scope(host, character) == pawn
                and host.party.get(STATE_KEY, {}).get(crate, {}).get("id") == roll_id)

    pawn = _scope(host, character)
    if (not pawn or scope[2] != epoch or not party.REQUEST_ID.fullmatch(roll_id) or "|" not in crate
            or not resident_placed_crate(crate) or crate_area(crate) != scope[0] or not matches()):
        raise party.RuleError("native_loot_projection_scope_unavailable")
    status = await read_streamed_roll_status(bridge, scope, crate)
    if not matches():
        status = "unavailable"
    reply = {"native_loot_projection_allowed": status == "retained"}
    if status == "expired":
        reply["native_loot_projection_expired"] = True
    return reply


class ResidentCrateReplenishment:
    """Verify saved rolls on entry and when a streamed crate becomes ready."""

    def __init__(self):
        self.scope = None
        self.remaining = {}
        self.unavailable = {}
        self.retry_at = 0.
        self.checked_ready = {}

    def _observe_scope(self, host):
        game = host.last_game
        scope = _replenishment_scope(host)
        if (not all(scope) or game.get("state") != "hosting" or not host.resident_native_host
                or host.stopping or host.transitioning):
            return None
        if scope != self.scope:
            self.scope = scope
            ledger = host.party.get(STATE_KEY, {})
            self.remaining = {name: roll["id"] for name, roll in rolls_in_area(ledger, scope[0]).items()
                              if resident_placed_crate(name)}
            self.unavailable.clear()
            self.checked_ready.clear()
            self.retry_at = 0.
        return scope

    def pending(self, host):
        if self._observe_scope(host) is None:
            return {}
        ledger = host.party.get(STATE_KEY, {})
        return {name: roll_id for name, roll_id in self.remaining.items() if ledger.get(name, {}).get("id") == roll_id}

    def _ready_streamed(self, host, crate=None):
        ledger = host.party.get(STATE_KEY, {})
        if not ledger:
            return {}
        stock = host.last_game.get("native_loot_crates", {})
        names = stock if crate is None else (crate,)
        return {name: roll["id"] for name in names
                if "|" in name and stock.get(name, {}).get("state") == "ready"
                and (roll := ledger.get(name)) and roll.get("map") == self.scope[0]
                and resident_placed_crate(name) and crate_area(name) == self.scope[0]}

    def requires_check(self, host, crate):
        if self._observe_scope(host) is None:
            return False
        roll_id = host.party.get(STATE_KEY, {}).get(crate, {}).get("id")
        if roll_id is None:
            return False
        if self.remaining.get(crate) == roll_id:
            return True
        ready = self._ready_streamed(host, crate)
        return crate in ready and self.checked_ready.get(crate) != ready[crate]

    async def require_resolved(self, host, bridge, crate):
        if self.requires_check(host, crate):
            await self.sync(host, bridge, crate=crate)
            if self.requires_check(host, crate):
                raise party.RuleError(REPLENISHMENT_PENDING)

    async def sync(self, host, bridge, *, crate=None):
        scope = self._observe_scope(host)
        if scope is None or host.native_checkpoint_unsafe or host.party.get("wipe"):
            return
        background = crate is None
        stock = host.last_game.get("native_loot_crates", {})
        ready = self._ready_streamed(host, crate)
        # A recheck within an existing visit keeps the old roll available to
        # peers until the host confirms replenishment on the live occurrence.
        for name in tuple(self.checked_ready if background else (crate,)):
            if name not in ready:
                self.checked_ready.pop(name, None)
        pending = self.pending(host)
        pending.update((name, roll_id) for name, roll_id in ready.items() if self.checked_ready.get(name) != roll_id)
        if background:
            now = time.monotonic()
            if now < self.retry_at:
                return
            # The native seat may report the visit before its crate has completed BeginPlay.
            # A missing actor need not send an input or change the snapshot to become ready.
            requested = tuple(name for name in pending if name not in self.unavailable
                              or stock.get(name, {}).get("state") != self.unavailable[name][0]
                              or now >= self.unavailable[name][1])[:8]
        else:
            requested = (crate,) if crate in pending else ()
        if not requested:
            return
        self.retry_at = time.monotonic() + .25
        try:
            reply = await bridge.command(
                REPLENISHMENT_CHECK, *scope, *requested, timeout=.75, update_status=False, skip_if_busy=background,
            )
        except (LocalCommandNotSubmitted, TimeoutError):
            return
        if scope != _replenishment_scope(host) or self.scope != scope or host.transitioning or host.stopping:
            return
        results = reply[REPLENISHMENT_RESULTS]
        if results is None:
            return
        ledger = host.party.get(STATE_KEY, {})
        expired = {name: roll for name, result in results.items() if result == "replenished"
                   and (roll := ledger.get(name)) and roll["id"] == pending[name]}
        await _retire_replenished(host, bridge, expired, scope=scope, resident=True)
        if self.scope == scope and _replenishment_scope(host) == scope:
            now = time.monotonic()
            stock_now = host.last_game.get("native_loot_crates", {})
            ledger_now = host.party.get(STATE_KEY, {})
            for name, result in results.items():
                if result == "unavailable":
                    state = stock.get(name, {}).get("state")
                    previous = self.unavailable.get(name)
                    delay = min(previous[2] * 2, 16.) if previous and previous[0] == state else .25
                    self.unavailable[name] = state, now + delay, delay
                else:
                    self.remaining.pop(name, None)
                    self.unavailable.pop(name, None)
                    if (result == "retained" and ready.get(name) == pending[name]
                            and stock_now.get(name, {}).get("state") == "ready"
                            and ledger_now.get(name, {}).get("id") == pending[name]):
                        self.checked_ready[name] = pending[name]
            self.retry_at = 0.


def remove_replenished_rolls(candidate, expired):
    retired = candidate.setdefault(RETIRED, {})
    removed, slots = {}, []
    for crate, roll in expired.items():
        roll_id = roll.get("id")
        if not isinstance(roll_id, str) or not party.REQUEST_ID.fullmatch(roll_id):
            raise RuntimeError("A replenished crate has an invalid or repeated roll identity")
        current = candidate[STATE_KEY].get(crate)
        if not current or current.get("id") != roll_id:
            continue
        if roll_id in retired:
            raise RuntimeError("A replenished crate has an invalid or repeated roll identity")
        escrow = current.get("escrow") or {}
        if escrow.get("pending") is True:
            slots.append(escrow["slot"])
        retired[roll_id] = crate
        del candidate[STATE_KEY][crate]
        removed[crate] = roll_id
    if not removed:
        return removed, slots
    from .native_crate_outcome import REPORT

    receipts = {}
    for character, entries in candidate["receipts"].items():
        kept = receipts[character] = []
        for receipt in entries:
            result = receipt["result"]
            roll = result.get("native_loot_roll", {})
            crate = roll.get("crate")
            if crate in removed:
                # A competing report settled against this generation too.
                if roll.get("id") == removed[crate] and receipt["request"][:1] == [REPORT]:
                    retired[receipt["id"]] = crate
            elif result.get("native_loot_crate") not in removed:
                kept.append(receipt)
    candidate["receipts"] = receipts
    return removed, slots


async def _retire_replenished(host, bridge, expired, *, scope, resident=False):
    if not expired or scope != _replenishment_scope(host):
        return
    candidate = copy_pending_loot(host.party, STATE_KEY, RETIRED)
    removed, slots = remove_replenished_rolls(candidate, expired)
    if not removed:
        return
    # Claims and checkpoint captures must lose the reference before the game can
    # release it. A lost reply, cancellation, or travel cannot revive that roll.
    host.party = candidate
    await release_replenished_rolls(host, bridge, removed, slots, scope=scope, resident=resident)


async def release_replenished_rolls(host, bridge, removed, slots, *, scope, resident):
    for crate, roll_id in removed.items():
        host.control.event("native_loot_roll_replenished", crate=crate, roll_id=roll_id)
    for start in range(0, len(slots), 16):
        if scope != _replenishment_scope(host):
            break
        batch = slots[start:start + 16]
        try:
            if resident:
                reply = await bridge.command("native-loot-release-escrows", *batch, update_status=False)
                if reply.get("ack", {}).get("message") != "stock loot escrows released":
                    raise RuntimeError("The replenished stock crate escrow release did not verify")
            else:
                reply = await bridge.command("native-loot-release-escrows", *batch)
                if scope == _replenishment_scope(host):
                    host.last_game, host.last_seen = reply, time.monotonic()
        except (OSError, RuntimeError) as error:
            host.control.event("native_loot_escrow_release_failed", reason=str(error) or type(error).__name__)


def default_crate(area: str) -> str | None:
    return next((crate for crate, zone in CRATES.items() if zone == area), None)


def fixture_selection(target: str | None, area: str) -> tuple[str, str | None]:
    if target is None:
        return "guest", default_crate(area)
    if not isinstance(target, str):
        return "", None
    role, separator, crate = target.partition("@")
    if separator:
        return role, crate
    if area and crate_area(target) == area:
        return "guest", target
    return target, default_crate(area)


async def crate_diagnostic(bridge, game, crate) -> dict:
    """Read one authored crate on the exact local pawn's current map."""
    phase, area = game.get("state"), game.get("map")
    pawn = game.get("pawns", {}).get("local", {}).get("name")
    if (phase not in ("hosting", "connected") or not isinstance(pawn, str) or not pawn or not area
            or crate_area(crate) != area):
        raise ValueError("Select an exact authored crate in the active local map")
    snapshot = await bridge.command(CRATE_DIAGNOSTIC, area, pawn, crate, timeout=2, update_status=False)
    row = snapshot.get(CRATE_DIAGNOSTICS, {}).get(crate, {})
    if ((snapshot.get("state"), snapshot.get("map"), snapshot.get("pawns", {}).get("local", {}).get("name")) !=
            (phase, area, pawn) or (row.get("phase"), row.get("map"), row.get("crate")) != (phase, area, crate)):
        raise RuntimeError("The exact local crate diagnostic did not verify its scope")
    return {"native_loot_crate_diagnostic": row}


def _opening_arguments(game, crate, lid, angle):
    scope = game.get("native_loot_crates", {}).get(crate, {})
    if not scope and not lid and crate not in CRATES and crate_area(crate) == game.get("map"):
        # A remote result may be the first reference to a newly discovered placement.
        return ()
    if ((scope.get("map"), scope.get("crate")) != (game.get("map"), crate)
            or scope.get("state") not in {"ready", "exhausted"}):
        return None
    if lid and not valid_lid_angle(lid, angle):
        raise RuntimeError("The committed stock lid pose is invalid")
    if scope.get("state") == "exhausted" and (not lid or _same_lid_angle(lid, scope, angle)):
        return None
    return (str(angle),) if lid else ()


def _verify_opened(snapshot, area, crate, lid, angle):
    proof = snapshot.get("native_loot_crates", {}).get(crate, {})
    if (snapshot.get("map") != area or (proof.get("map"), proof.get("crate"), proof.get("state")) !=
            (area, crate, "exhausted") or (lid and not _same_lid_angle(lid, proof, angle))):
        raise RuntimeError("The exact stock crate did not reflect its committed roll")


async def project_opened(bridge, game: dict, rolls: dict) -> dict:
    """Project saved open crates in this map without replaying stock rolls."""
    area = game.get("map")
    replenished = _replenished(game, rolls or {})
    for crate, roll in rolls_in_area(rolls or {}, area).items():
        if crate in replenished:
            continue
        lid = random_lid(crate)
        angle = roll.get(lid[0]) if lid else None
        arguments = _opening_arguments(game, crate, lid, angle)
        if arguments is None:
            continue
        try:
            snapshot = await bridge.command("native-loot-crate-project", "exhausted", crate, *arguments, timeout=4)
        except RuntimeError as error:
            if crate in CRATES or str(error) != "native_loot_crate_input_scope_unavailable":
                raise
            continue
        _verify_opened(snapshot, area, crate, lid, angle)
        game = snapshot
    return game


class GuestCrateProjection:
    """Restore accepted lid poses from fresh host rolls independently of guest input."""

    attempts_per_turn = 2
    turn_seconds = .150
    retry_seconds = .750
    animate_seconds = .750

    def __init__(self):
        self.confirmed = {}
        self.wake = asyncio.Event()
        self.reset()

    def prioritize(self, crate, scope) -> None:
        self.confirmed[crate] = scope
        self.wake.set()

    async def run(self, client) -> None:
        # One worker owns all lid commands. Recorded interactions can send their
        # host requests while earlier presentation commands are still in flight.
        next_restore = 0.0
        while not client.stopping:
            if self.confirmed:
                crate = next(iter(self.confirmed))
                scope = self.confirmed.pop(crate)
                if scope == self._scope(client, client.last_game):
                    await self.sync(client, confirmed_crate=crate)
                continue
            delay = next_restore - time.monotonic()
            if delay <= 0:
                await self.sync(client)
                next_restore = time.monotonic() + self.turn_seconds
                continue
            self.wake.clear()
            try:
                async with asyncio.timeout(delay):
                    await self.wake.wait()
            except TimeoutError:
                pass

    def reset(self) -> None:
        self.scope = None
        self.last_attempt = None
        self.prioritized_sequence = 0
        self.deferred = {}
        self.known_rolls = None
        self.fresh_openings = {}

    def _defer(self, client, crate, desired, error) -> None:
        reason = str(error)[:200] or "stock lid readback timed out"
        previous = self.deferred.get(crate)
        self.deferred[crate] = (desired, time.monotonic() + self.retry_seconds, reason)
        if previous is None or (previous[0], previous[2]) != (desired, reason):
            client.control.event("native_loot_guest_lid_deferred", crate=crate, reason=reason)

    @staticmethod
    def _scope(client, game):
        area = game.get("map")
        pawn = game.get("pawns", {}).get("local", {}).get("name")
        scope = (client.host_session, client.zone_epoch, area, pawn)
        if (client.stopping or client.needs_travel or client.server_transitioning or not client.transport.game_access
                or game.get("state") != "connected" or area != client.expected_zone or not all(scope)):
            return None
        return scope

    async def sync(self, client, *, confirmed_crate=None) -> None:
        game, now = client.last_game, time.monotonic()
        scope = self._scope(client, game)
        if scope is None:
            self.reset()
            return
        area = scope[2]
        if scope != self.scope:
            self.reset()
            self.scope = scope
        if confirmed_crate is None and now - client.gameplay_seen >= 3:
            return

        rolls = rolls_in_area(client.gameplay.get(STATE_KEY, {}), area)
        identities = {crate: roll["id"] for crate, roll in rolls.items()}
        # Existing rolls are restored immediately when joining or entering a zone.
        recent = self.fresh_openings
        for crate in list(recent):
            if crate not in identities or now >= recent[crate]:
                del recent[crate]
        if self.known_rolls is not None:
            for crate, identity in identities.items():
                if self.known_rolls.get(crate) != identity:
                    recent[crate] = now + self.animate_seconds
        self.known_rolls = identities
        if confirmed_crate in rolls:
            recent[confirmed_crate] = now + self.animate_seconds
        for crate in self.deferred.keys() - rolls.keys():
            del self.deferred[crate]
        order = list(rolls)
        if self.last_attempt in rolls:
            start = order.index(self.last_attempt) + 1
            order = order[start:] + order[:start]
        # A fresh local press should see its confirmed lid before the restored backlog.
        pressed = interaction(game, self.prioritized_sequence)
        if confirmed_crate is not None:
            order = [confirmed_crate] if confirmed_crate in rolls else []
        elif pressed and pressed[1] in rolls:
            self.prioritized_sequence, crate = pressed
            order.remove(crate)
            order.insert(0, crate)

        deadline = now + self.turn_seconds
        attempts = 0
        for crate in order:
            now = time.monotonic()
            if (attempts >= self.attempts_per_turn or now >= deadline
                    or (confirmed_crate is None and (self.confirmed or now - client.gameplay_seen >= 3))):
                break
            lid = random_lid(crate)
            roll = rolls[crate]
            angle = roll.get(lid[0]) if lid else None
            desired = (roll.get("id"), angle)
            retry = self.deferred.get(crate)
            if retry and retry[0] == desired and now < retry[1]:
                continue
            try:
                arguments = _opening_arguments(game, crate, lid, angle)
                if arguments is None:
                    self.deferred.pop(crate, None)
                    continue
                if now < recent.get(crate, 0):
                    arguments += ("animate",)
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    break
                attempts += 1
                self.last_attempt = crate
                # Include queue waiting as well as the native acknowledgement in the turn's budget.
                async with asyncio.timeout(remaining):
                    snapshot = await client.bridge.command(
                        "native-loot-crate-project", "exhausted", crate, *arguments, timeout=remaining, update_status=False)
                if self._scope(client, client.last_game) != scope or self._scope(client, snapshot) != scope:
                    self.reset()
                    return
                _verify_opened(snapshot, area, crate, lid, angle)
                if snapshot.get("sequence", 0) >= client.last_game.get("sequence", 0):
                    client.last_game = snapshot
                game = client.last_game
                self.deferred.pop(crate, None)
                recent.pop(crate, None)
            except (OSError, RuntimeError) as error:
                if self._scope(client, client.last_game) != scope:
                    self.reset()
                    return
                self._defer(client, crate, desired, error)


async def _project_container_signal(bridge, game, published, frame, command, flag):
    area = game.get("map")
    current = game.get(frame, {})
    if game.get("state") != "connected" or not isinstance(published, dict) or not current:
        return game
    updates = []
    for actor, before in current.items():
        after = published.get(actor)
        if (not isinstance(after, dict) or CRATES.get(actor) != area or after == before or after.get("map") != area
                or any(type(after.get(field)) is not bool for field in (flag, "audible"))):
            continue
        updates.append((actor, str(int(after[flag])), str(int(after["audible"]))))
        if len(updates) == 24:
            break
    if not updates:
        return game
    return await bridge.command(command, area, *(value for update in updates for value in update), timeout=3)


async def project_stock_alarms(bridge, game: dict, published_alarms: dict | None) -> dict:
    return await _project_container_signal(bridge, game, published_alarms, STOCK_ALARMS, "native-loot-stock-alarm-project", "lit")


async def project_power_boxes(bridge, game: dict, published_boxes: dict | None) -> dict:
    return await _project_container_signal(bridge, game, published_boxes, POWER_BOX_STATES, "native-loot-power-box-project", "powered")


async def observe_powered_electronics(host, bridge) -> None:
    game = host.last_game
    player = host.party["players"].get("host", {})
    if (game.get("state") != "hosting" or host.stopping or host.transitioning or host.native_checkpoint_unsafe
            or host.party.get("wipe") or player.get("downed", True)):
        return
    openings = sorted(game.get(ELECTRONIC_OPENS, {}).values(), key=lambda row: row["sequence"])
    for row in openings[:4]:
        crate, sequence = row["crate"], row["sequence"]
        if host.last_game.get(ELECTRONIC_OPENS, {}).get(crate) != row:
            continue
        operation = uuid.uuid5(uuid.NAMESPACE_OID, f"{host.control.generation}:{host.zone_epoch}:electronic:{crate}:{sequence}").hex
        try:
            await perform(host, bridge, "host", "open", crate, operation, power_sequence=sequence, defer_save=True)
        except party.RuleError as error:
            host.control.event("native_stock_crate_interaction_rejected", sequence=sequence,
                               operation_id=operation, crate=crate, entry="powered", reason=str(error))
        else:
            host.control.event("native_stock_crate_interaction", sequence=sequence,
                               operation_id=operation, crate=crate, entry="powered")


def _same_lid_angle(lid, row, expected):
    observed = row.get(lid[0])
    return valid_lid_angle(lid, observed) and abs(observed - expected) < .05


async def _settled_native_lid(bridge, opening, crate, lid):
    area, sequence = opening["map"], opening["sequence"]
    owner = opening.get("pawns", {}).get("local", {}).get("name")
    scope = opening.get("save_scope")
    stable_angle, stable_since = None, 0.0

    def settled(snapshot):
        nonlocal sequence, stable_angle, stable_since
        if (snapshot.get("state"), snapshot.get("map"), snapshot.get("pawns", {}).get("local", {}).get("name")) != (
                "hosting", area, owner) or snapshot.get("save_scope") != scope or snapshot.get("sequence", 0) <= sequence:
            return False
        sequence = snapshot["sequence"]
        row = snapshot.get("native_loot_crates", {}).get(crate, {})
        angle = row.get(lid[0])
        if ((row.get("map"), row.get("crate"), row.get("state")) != (area, crate, "exhausted")
                or not valid_lid_angle(lid, angle)):
            stable_angle = None
            return False
        now = time.monotonic()
        if stable_angle is None or abs(stable_angle - angle) >= .002:
            stable_angle, stable_since = angle, now
            return False
        return now - stable_since >= .25

    # The original MoveComponentTo action keeps ticking on the host game thread.
    # Wait for new status frames showing its settled lid before committing the roll.
    return await bridge.wait_for(settled, timeout=4)


async def project_vehicle_locks(bridge, game, locks, *, restore_keys=False):
    area = game.get("map")
    observed = game.get(VEHICLE_LOCKS, {})
    phase = "hosting" if restore_keys else "connected"
    if not isinstance(locks, dict) or game.get("state") != phase:
        return game
    qualifies = key_unlock_only if restore_keys else lockable_container
    missing = [(crate, value) for crate, value in locks.items() if crate in observed and qualifies(crate, area)
               and type(value) is bool and value != observed[crate]]
    command = "native-loot-restore-key-unlocks" if restore_keys else "native-loot-vehicle-locks"
    for offset in range(0, len(missing), 32):
        batch = missing[offset:offset + 32]
        args = tuple(part for crate, value in batch for part in (crate, str(int(value))))
        game = await bridge.command(command, area, *args, timeout=4)
        readback = game.get(VEHICLE_LOCKS, {})
        if (game.get("state"), game.get("map")) != (phase, area) or any(readback.get(key) is not value for key, value in batch):
            raise RuntimeError("The stock container locks did not match the co-op state")
    return game


async def restore_key_unlocks(host, bridge):
    if host.stopping or host.transitioning or host.native_checkpoint_unsafe or host.party.get("wipe"):
        return
    rows = host.party.get(KEY_UNLOCKS, {})
    if not rows:
        return
    game = host.last_game
    area = game.get("map")
    visible = game.get("native_loot_crates", {})
    locks = {crate: False for crate, row in rows.items() if key_unlock_only(crate, area)
             and row["opener"] in host.party["players"] and party.REQUEST_ID.fullmatch(row["id"])
             and visible.get(crate, {}).get("state") == "ready"}
    snapshot = await project_vehicle_locks(bridge, game, locks, restore_keys=True)
    if snapshot is not game:
        host.last_game, host.last_seen = snapshot, time.monotonic()


def lockpick_door(actor, area):
    return actor not in CRATES and native_stock_door.matches_area(actor, area)


def parse_lockpick(fields):
    _, area, crate, pawn, sequence, guid, unlocked, quantity, spent = fields
    if (not (lockable_container(crate, area) or lockpick_door(crate, area))
            or not pawn.startswith("Player_FP_C ")
            or not 0 < int(sequence) < 2**53 or not valid_guid(guid) or unlocked not in ("0", "1")
            or not 0 < int(quantity) <= 2**31 - 1 or spent not in ("0", "1") or unlocked == spent == "0"):
        raise ValueError("Invalid stock lockpick result")
    return dict(map=area, crate=crate, pawn=pawn, sequence=int(sequence), guid=guid, unlocked=unlocked,
                quantity=quantity, spent=spent)


def resident_lockpick_actor(actor, area, kind):
    return lockable_container(actor, area) if kind == "crate" else kind == "door" and lockpick_door(actor, area)


def resident_unlock_actor(actor, area):
    return resident_lockpick_actor(actor, area, "crate") or lockpick_door(actor, area)


def parse_resident_lockpick(fields):
    _, session, epoch, scope, area, actor_pawn, sequence, actor, guid, unlocked, quantity, spent, kind = fields
    if not resident_lockpick_actor(actor, area, kind):
        raise ValueError("Invalid resident stock lockpick actor")
    outcome = parse_lockpick(("loot-lockpick", area, actor, actor_pawn, sequence, guid, unlocked, quantity, spent))
    outcome.update(session=session, epoch=epoch, scope=scope, kind=kind)
    return outcome


class CrateUnlockView:
    def __init__(self):
        self.scope = None
        self.applied = set()
        self.next_projection = 0.0
        self.next_actor = 0
        self.stream_generation = 0

    async def project(self, client, frame, visit):
        scope = projection_binding(client, visit)
        if scope is None or (frame is None and not self.applied):
            return
        session, epoch, area, pawn = visit
        save = scope[1]
        if not isinstance(save, str) or not party.REQUEST_ID.fullmatch(save):
            return
        if frame is None:
            actors = []
        elif (not isinstance(frame, dict) or frame.get("visit") != epoch
                or not isinstance(actors := frame.get("actors"), list) or len(actors) > 128):
            return
        if self.scope != scope:
            self.scope, self.applied, self.next_projection, self.next_actor = scope, set(), 0.0, 0
            self.stream_generation = 0
        generation = client.last_game.get(UNLOCK_STREAM_GENERATION)
        if type(generation) is int and generation > self.stream_generation:
            self.stream_generation = generation
            self.applied = {actor for actor in self.applied if not actor.startswith("stream:") and "|" not in actor}
            self.next_projection = 0.0
        active = tuple(dict.fromkeys(actor for actor in actors if isinstance(actor, str)))
        self.applied.intersection_update(active)
        now = time.monotonic()
        if now < self.next_projection:
            return
        pending = [actor for actor in active if actor not in self.applied and resident_unlock_actor(actor, area)]
        if not pending:
            return
        index = self.next_actor % len(pending)
        prefix = area, "@".join((session, epoch, save, pawn))
        size = len("\t".join(("0" * 32, LOCKPICK_PROJECT, *prefix)).encode("utf-8")) + 1
        batch = []
        for actor in (pending[index:] + pending[:index])[:3]:
            size += len(actor.encode("utf-8")) + 1
            if size > 1536:
                break
            batch.append(actor)
        if not batch:
            return
        self.next_actor = index + len(batch)
        self.next_projection = now + .25
        try:
            reply = await client.bridge.command(LOCKPICK_PROJECT, *prefix, *batch, timeout=2, update_status=False)
        except (OSError, RuntimeError, ValueError):
            return
        if projection_binding(client, visit) == scope:
            self.applied.update(reply[CRATE_UNLOCKS])


async def settle_lockpick(host, bridge, character, target, operation, *, resident=False):
    from .native_inventory import retain_guest_save

    game, pawn = host.last_game, _scope(host, character)
    area = game.get("map")
    try:
        if resident:
            epoch, crate, guid, unlocked, quantity, spent, kind = target.split("@")
            outcome = parse_resident_lockpick(
                ("", "", epoch, "", area, pawn, "1", crate, guid, unlocked, quantity, spent, kind))
        else:
            epoch, crate, guid, unlocked, quantity, spent = target.split("@")
            outcome = parse_lockpick(("loot-lockpick", area, crate, pawn, "1", guid, unlocked, quantity, spent))
            kind = "door" if lockpick_door(crate, area) else "crate"
    except (AttributeError, TypeError, ValueError) as error:
        raise party.RuleError("stock_lockpick_refused_arguments") from error
    if (not host.native_loot_input or character == "host" or not pawn or epoch != host.zone_epoch
            or game.get("state") != "hosting" or host.stopping or host.transitioning or host.native_checkpoint_unsafe
            or host.party.get("wipe") or character in host.party["pending_spawns"] or host.party["players"][character]["downed"]):
        raise party.RuleError("stock_lockpick_refused_scope")
    fingerprint = [LOCKPICK, target, None]
    for receipt in host.party["receipts"].get(character, ()):
        if receipt["id"] == operation:
            if receipt["request"] != fingerprint:
                raise party.RuleError("operation_id_conflict")
            return receipt["result"]
    if not resident and (not await retain_guest_save(host, bridge, character, pawn)
                         or epoch != host.zone_epoch or _scope(host, character) != pawn):
        raise party.RuleError("stock_lockpick_refused_detached_save")

    try:
        if resident:
            fields = crate, pawn, character, operation, area, guid, unlocked, quantity, spent, kind
            try:
                frame = await bridge.command(LOCKPICK_RESIDENT, *fields, timeout=2, update_status=False)
            except TimeoutError:
                frame = await bridge.command(LOCKPICK_RESIDENT, *fields, timeout=2, update_status=False)
            if epoch != host.zone_epoch or _scope(host, character) != pawn:
                raise party.RuleError("stock_lockpick_refused_scope")
        else:
            frame = await bridge.command(LOCKPICK, crate, pawn, guid, outcome["unlocked"],
                                         outcome["quantity"], outcome["spent"], timeout=3)
    except RuntimeError as error:
        if str(error).startswith("stock_lockpick_refused_"):
            raise party.RuleError(str(error)) from error
        raise
    message = frame.get("ack", {}).get("message")
    locked, separator, accounting = message.partition(":") if isinstance(message, str) else ("", "", "")
    reported_remaining = int(quantity) - int(spent)
    stale_stack = accounting == "pick-stack-stale"
    remaining = reported_remaining
    if separator and not stale_stack:
        if not (1 <= len(accounting) <= 10 and accounting.isascii() and accounting.isdecimal()):
            raise RuntimeError("The stock lockpick count could not be verified")
        remaining = int(accounting)
    if ((frame.get("state"), frame.get("map")) != ("hosting", area) or locked not in ("locked", "unlocked")
            or remaining > 2**31 - 1 or unlocked == "1" and locked != "unlocked"):
        raise RuntimeError("The stock lockpick result could not be verified")
    if not resident:
        host.last_game = frame
    host.last_seen = time.monotonic()
    if remaining == 0 and not stale_stack:
        host.party["players"][character].get("native_inventory", {}).pop(guid, None)
        host.native_pickup.forget_committed_row(character, guid)
    proof = {"map": area, "crate": crate, "guid": guid, "locked": locked == "locked", "remaining": remaining}
    if stale_stack:
        proof["inventory_reconciled"] = False
        host.control.event("native_guest_lockpick_stack_stale", actor=crate, character=character, operation_id=operation)
    elif remaining != reported_remaining:
        proof["reported_remaining"] = reported_remaining
        host.control.event("native_guest_lockpick_stack_reconciled", actor=crate, character=character,
                           operation_id=operation, reported_remaining=reported_remaining, remaining=remaining)
    result = {LOCKPICK_RESULT: proof}
    if kind == "door":
        delta = native_stock_door.frame(frame, epoch, crate)
        if delta:
            result[native_stock_door.DELTA] = delta
    recent = host.party["receipts"].setdefault(character, [])
    recent.append({"id": operation, "request": fingerprint, "result": result})
    del recent[:-party.RECENT_ACTIONS]
    return result


async def use_vehicle_pry_tool(host, bridge, character, target, operation_id, action):
    kind = action.removeprefix("native-guest-vehicle-")
    if PRY_TOOL_ACTIONS.get(kind) != action:
        raise party.RuleError("stock_vehicle_pry_tool_unavailable")
    result_key = PRY_TOOL_RESULTS[kind]
    epoch, _, selection = target.partition("@") if isinstance(target, str) else ("", "", "")
    guid, _, crate = selection.partition("@")
    game = host.last_game
    area, pawn = game.get("map"), _scope(host, character)
    if (not host.native_loot_input or not pawn or character == "host" or not epoch or epoch != host.zone_epoch
            or not valid_guid(guid) or not lockable_container(crate, area) or not party.REQUEST_ID.fullmatch(operation_id)
            or game.get("state") != "hosting" or host.stopping or host.transitioning or host.native_checkpoint_unsafe
            or host.party["wipe"] or character in host.party["pending_spawns"] or host.party["players"][character]["downed"]):
        raise party.RuleError(f"stock_{kind}_scope_unavailable")
    fingerprint = [action, target, None]
    for receipt in host.party["receipts"].get(character, []):
        if receipt["id"] == operation_id:
            if receipt["request"] != fingerprint:
                raise party.RuleError("operation_id_conflict")
            return receipt["result"]
    if (game.get(VEHICLE_LOCKS, {}).get(crate) is not True or crate in host.party.get(STATE_KEY, {})
            or host.smg_holds is not None and host.smg_holds.strokes):
        raise party.RuleError(f"stock_{kind}_vehicle_not_locked")
    defer_save = game.get(SPECIAL_MEMORY_CAPABILITY) is True
    if defer_save:
        from .native_inventory import retain_guest_save

        if not await retain_guest_save(host, bridge, character, pawn):
            raise party.RuleError("native_guest_save_retention_unavailable")
        if host.zone_epoch != epoch or _scope(host, character) != pawn:
            raise party.RuleError(f"stock_{kind}_scope_unavailable")
    before_sequence = game.get("native_loot_guest_pries", {}).get(crate, {}).get("sequence", 0)
    host.native_checkpoint_unsafe = True
    try:
        try:
            snapshot = await submit_loot_command(host, bridge, f"native-loot-guest-{kind}-use", operation_id,
                                                 crate, pawn, guid, timeout=4)
        except RuntimeError as error:
            if str(error).startswith(f"stock_{kind}_"):
                host.native_checkpoint_unsafe = False
                raise party.RuleError(str(error)) from error
            raise
        proof = snapshot.get(result_key, {})
        deferred_unlock = pry_defers_unlock(crate)
        if ((snapshot.get("state"), snapshot.get("map"), proof.get("map"), proof.get("crate"), proof.get("pawn"), proof.get("guid"))
                != ("hosting", area, area, crate, pawn, guid)
                or snapshot.get(VEHICLE_LOCKS, {}).get(crate) is not deferred_unlock):
            raise RuntimeError(f"The stock {kind} did not report the authenticated tool and expected latch state")

        def ready(frame):
            row = frame.get("native_loot_guest_pries", {}).get(crate, {})
            return ((frame.get("state"), frame.get("map"), row.get("map"), row.get("pawn")) == ("hosting", area, area, pawn)
                    and row.get("sequence", 0) > before_sequence)

        host.last_game = snapshot if ready(snapshot) else await bridge.wait_for(ready, timeout=4)
        host.last_seen = time.monotonic()
        return await perform(host, bridge, character, "open", crate, operation_id, pried=True,
                             tool_receipt=(fingerprint, result_key, proof), defer_save=defer_save)
    finally:
        if host.native_checkpoint_unsafe:
            host.stopping = True


def _verified_cash_credit(proof: dict, item: dict, balance: int | None) -> dict:
    credit = proof.get("cash", {})
    amount, before, after = (credit.get(key) for key in ("amount", "before", "after"))
    minimum, maximum = CASH_RANGES[item["class_path"]]
    if (proof.get("status") != "cash_credited" or credit.get("guid") != item["guid"]
            or any(type(value) is not int for value in (amount, before, after, balance))
            or not minimum <= amount <= maximum or not 0 <= before < after <= 2**31 - 1
            or after - before != amount or after != balance):
        raise RuntimeError("The exact stock crate cash credit did not verify")
    return {"amount": amount, "before": before, "after": after}


def _valid_stack_merge(guid, inventory_guid, amount, before, after) -> bool:
    return (valid_guid(guid) and valid_guid(inventory_guid) and guid != inventory_guid
            and all(type(value) is int for value in (amount, before, after))
            and 0 < amount and 0 < before < after < 2**31 and after - before == amount)


def parse_stack_merge(fields) -> dict:
    guid, inventory_guid, *counts = fields
    if len(counts) != 3 or not all(count.isascii() and count.isdecimal() and len(count) <= 10 for count in counts):
        raise ValueError("Invalid stock loot stack merge counts")
    amount, before, after = map(int, counts)
    if not _valid_stack_merge(guid, inventory_guid, amount, before, after):
        raise ValueError("Invalid stock loot stack merge")
    return dict(guid=guid, inventory_guid=inventory_guid, amount=amount, before=before, after=after)


def verified_stack_merge(proof: dict, source_guid: str, source_count: int | None) -> dict:
    guid, inventory_guid, amount, before, after = (
        proof.get(key) for key in ("guid", "inventory_guid", "amount", "before", "after")
    )
    if (not _valid_stack_merge(guid, inventory_guid, amount, before, after)
            or guid != source_guid or type(source_count) is not int or amount != source_count):
        raise RuntimeError("The exact stock loot stack merge did not verify")
    return dict(inventory_guid=inventory_guid, stack_merge=dict(amount=amount, before=before, after=after))


def projected_claim_target(claim, identity, visit):
    return f"{claim}@{_PROJECTED_ITEM}{identity}@{visit}"


async def perform(host, bridge, character: str, action: str, target: str, operation_id: str, *,
                  fixture_nonempty: bool = False, pried: bool = False, tool_receipt=None,
                  power_sequence: int | None = None, defer_save: bool = False, resident: bool = False,
                  resident_press: int | None = None) -> dict:
    area = host.last_game.get("map")
    epoch = getattr(host, "zone_epoch", None)
    if (not host.native_zones or not (host.fixtures or host.native_loot_input) or host.native_profile is None
            or host.stopping or host.transitioning or (host.native_checkpoint_unsafe and tool_receipt is None)
            or host.last_game.get("state") != "hosting" or not area
            or time.monotonic() - host.last_seen > 3):
        raise party.RuleError("native_loot_scope_unavailable")
    if (action in ("approach", "seed") or fixture_nonempty) and not host.fixtures:
        raise party.RuleError("native_loot_fixture_unavailable")
    if (action not in ("claim", "inspect", "approach", "seed", "open") or not isinstance(target, str)
            or not isinstance(operation_id, str) or not party.REQUEST_ID.fullmatch(operation_id)):
        raise party.RuleError("native_loot_requires_exact_crate_and_operation")
    resident_host = character == "host" and getattr(host, "resident_native_host", False)
    resident_open = resident_press is not None
    if resident_open and (action != "open" or not resident_host or not defer_save or bridge.local_bridge is None
                          or type(resident_press) is not int or not 0 < resident_press < 2**53
                          or fixture_nonempty or pried or power_sequence is not None or tool_receipt is not None):
        raise party.RuleError("native_loot_scope_unavailable")
    if resident and (action != "claim" or not defer_save or bridge.local_bridge is None
                     or (not resident_host if character == "host"
                         else host.last_game.get("native_guest_save_retention") is not True)):
        raise party.RuleError("native_loot_scope_unavailable")
    pawn = _scope(host, character)
    if not pawn or character not in host.party["players"]:
        raise party.RuleError("native_loot_opener_unavailable")
    rolls = rolls_in_area(host.party.get(STATE_KEY, {}), area)
    crate = target
    origin = projected_item = None
    if action == "claim":
        guid, separator, crate = target.partition("@")
        if not valid_guid(guid):
            raise party.RuleError("native_loot_requires_exact_crate_and_operation")
        crate, dependent, reference = crate.partition("@")
        if dependent:
            reference, visit_separator, visit = reference.partition("@")
            if resident and reference.startswith(_PROJECTED_ITEM):
                projected_item = reference.removeprefix(_PROJECTED_ITEM)
                qualified = party.REQUEST_ID.fullmatch(projected_item)
            elif resident and reference == "-":
                qualified = True
            else:
                origin = reference
                qualified = party.REQUEST_ID.fullmatch(origin)
            if not (qualified and visit_separator and visit == epoch and party.REQUEST_ID.fullmatch(visit)):
                raise party.RuleError("native_loot_claim_visit_unavailable")
        elif resident:
            raise party.RuleError("native_loot_claim_visit_unavailable")
        receipt = next((entry for entry in host.party["receipts"].get(character, []) if entry["id"] == operation_id), None)
        if receipt and not separator:
            request = receipt["request"]
            if len(request) != 3 or request[:2] != ["native-loot-claim", guid]:
                raise party.RuleError("operation_id_conflict")
            crate = request[2]
        elif not separator:
            matches = [key for key, roll in rolls.items() if any(row.get("guid") == guid for row in roll["items"])]
            if len(matches) > 1:
                raise party.RuleError("native_loot_item_ambiguous")
            if not matches:
                raise party.RuleError("native_loot_item_unavailable")
            crate, = matches
    if crate_area(crate) != area:
        raise party.RuleError("native_loot_requires_exact_crate_and_operation")
    if action == "claim":
        fingerprint = [CLAIM, guid, crate]
        if origin is not None or projected_item is not None:
            fingerprint.extend((reference, visit))
        if resident:
            replay_key = epoch, character, operation_id
            replays = getattr(host, "resident_loot_claim_replays", None)
            # Replenishment discards the old world item and its escrow. A
            # confirmed transfer still owes that guest its original reply.
            if replays and (completed := replays.get(replay_key)):
                request, reply = completed
                if request != fingerprint:
                    raise party.RuleError("operation_id_conflict")
                return reply
    if resident and (observer := getattr(host, "resident_crate_replenishment", None)) is not None:
        if observer.requires_check(host, crate):
            raise party.RuleError(REPLENISHMENT_PENDING)
    if resident or resident_open:
        from .native_crate_outcome import supported

        if not supported(crate, area, resident=True):
            raise party.RuleError("native_loot_scope_unavailable")
    if pried and (action != "open" or (character != "host" and tool_receipt is None) or fixture_nonempty or not lockable_container(crate, area)):
        raise party.RuleError("native_loot_pry_receipt_unavailable")
    if power_sequence is not None:
        expected = dict(map=area, crate=crate, pawn=pawn, sequence=power_sequence)
        if (action != "open" or character != "host" or fixture_nonempty or pried or tool_receipt is not None
                or type(power_sequence) is not int or not 0 < power_sequence < 2**53
                or not crate.startswith("ElectronicLocker_01_BP_C ")
                or host.last_game.get(ELECTRONIC_OPENS, {}).get(crate) != expected):
            raise party.RuleError("stock_electronic_power_receipt_unavailable")
    retired = host.party.get(RETIRED, {})
    if action == "open" and operation_id in retired:
        raise party.RuleError("native_loot_roll_replenished" if retired[operation_id] == crate else "operation_id_conflict")
    if action == "open" and any(key != crate and roll.get("id") == operation_id
                                for key, roll in host.party.get(STATE_KEY, {}).items()):
        raise party.RuleError("operation_id_conflict")
    unlock_request = ["native-loot-open", crate, None]
    if action == "open" and tool_receipt is None:
        prior_unlock = next((entry for entry in host.party["receipts"].get(character, [])
                             if entry["id"] == operation_id and UNLOCK_RESULT in entry["result"]), None)
        if prior_unlock:
            if prior_unlock["request"] != unlock_request:
                raise party.RuleError("operation_id_conflict")
            return prior_unlock["result"]
        for unlocked, row in host.party.get(KEY_UNLOCKS, {}).items():
            if row["id"] == operation_id:
                if (unlocked, row["opener"]) != (crate, character):
                    raise party.RuleError("operation_id_conflict")
                return {UNLOCK_RESULT: {"map": area, "crate": crate, "opener": character, "locked": False}}
        if crate in host.party.get(KEY_UNLOCKS, {}) and host.last_game.get(VEHICLE_LOCKS, {}).get(crate) is not False:
            raise party.RuleError("native_loot_key_unlock_restoring")
    saved = rolls.get(crate)
    if action == "open" and runtime_ended(host, crate, saved):
        raise party.RuleError("native_loot_runtime_crate_ended")
    if saved and action in ("open", "inspect"):
        if crate in _replenished(host.last_game, rolls):
            raise party.RuleError("native_loot_replenishment_pending")
        return {"native_loot_roll": public_roll(saved)}
    if host.party["players"][character]["downed"] or host.party["wipe"] or character in host.party["pending_spawns"]:
        raise party.RuleError("native_loot_opener_unavailable")

    arguments = ()
    memory_escrow = False
    if action == "claim":
        if origin in retired:
            raise party.RuleError("native_loot_origin_changed")
        if receipt:
            if receipt["request"] != fingerprint:
                raise party.RuleError("operation_id_conflict")
            return receipt["result"]
        if origin is not None:
            if (runtime_ended(host, crate, saved)
                    or saved and (saved["id"], saved.get("opener")) != (origin, character)):
                raise party.RuleError("native_loot_origin_changed")
            if not saved:
                raise party.RuleError(CLAIM_ORIGIN_PENDING)
        from .native_world_loot import crate_identity, item_is_moving

        identity = crate_identity(saved["id"], guid) if saved else None
        if projected_item is not None and projected_item != identity:
            raise party.RuleError("native_loot_origin_changed")
        item = next((row for row in saved.get("items", ()) if row.get("guid") == guid), None) if saved else None
        if (not item or not saved.get("escrow") or crate in _replenished(host.last_game, rolls)
                or runtime_ended(host, crate, saved)):
            raise party.RuleError("native_loot_item_unavailable")
        if item.get("claimed_by"):
            raise party.RuleError("native_loot_already_claimed")
        if item_is_moving(host, identity):
            raise party.RuleError("native_world_loot_item_in_motion")
        escrow = saved["escrow"]
        if escrow.get("map") != area:
            raise RuntimeError("The crate escrow belongs to a different map")
        if not escrow.get("pending"):
            await asyncio.to_thread(native_host_save.verify_record, host.native_profile, escrow)
        arguments = (guid, escrow["slot"])
        if (transform := item.get("transform")) is not None:
            arguments += tuple(str(axis) for axis in transform["position"])
        if resident or (defer_save and character != "host" and host.last_game.get("native_guest_save_retention")):
            arguments += ("defer-save",)
        if resident:
            if transform is None:
                raise party.RuleError("native_loot_claim_visit_unavailable")
            arguments += (character,)
    elif action == "open":
        arguments = (native_host_save.new_slot(),)
        capability = SPECIAL_MEMORY_CAPABILITY if pried or power_sequence is not None else "native_guest_save_retention"
        memory_escrow = not fixture_nonempty and (resident_open or runtime_crate(crate)
                                                 or defer_save and host.last_game.get(capability) is True)
        if fixture_nonempty:
            arguments += ("fixture-nonempty",)
        elif pried:
            arguments += ("stock-vehicle-pried",)
        elif power_sequence is not None:
            arguments += ("stock-electronic-powered", str(power_sequence))
        if memory_escrow:
            arguments += ("memory-escrow",)
        if resident_open:
            arguments += (str(resident_press), area)
    mutates = action in ("open", "seed", "claim")
    if mutates:
        host.native_checkpoint_unsafe = True
    try:
        replayed = False
        try:
            snapshot = await submit_loot_command(host, bridge, f"native-loot-{action}", operation_id, pawn, crate,
                                                 *arguments, timeout=2 if resident_open else 6,
                                                 prior_mutation=tool_receipt is not None,
                                                 recover=CLAIM_RECOVER if resident else None)
        except (TimeoutError, LocalCommandReplyUnavailable):
            if not resident_open:
                raise
            # The native receipt binds this press and the same escrow slot. Replaying
            # after an ambiguous reply does not run the stock loot graph again.
            replayed = True
            for attempt in range(2):
                try:
                    snapshot = await submit_loot_command(host, bridge, "native-loot-open", operation_id, pawn, crate,
                                                         *arguments, timeout=2, prior_mutation=True)
                    break
                except (TimeoutError, LocalCommandReplyUnavailable, LocalCommandNotSubmitted):
                    if attempt:
                        raise
        proof = snapshot.get("native_loot", {})
        if (snapshot.get("state") != "hosting" or snapshot.get("map") != area
                or (proof.get("action"), proof.get("map"), proof.get("pawn"), proof.get("crate"))
                != (action, area, pawn, crate)):
            raise RuntimeError("The native loot proof did not match the exact participant and stock crate")
        if not proof["ok"]:
            if mutates and (proof["invoked"] or replayed):
                raise RuntimeError(proof["status"] or "mutation_unverified_native_loot")
            if mutates and tool_receipt is None:
                host.native_checkpoint_unsafe = False
            raise party.RuleError(proof["status"] or "native_loot_refused")
        if action == "inspect" and INSPECTION_BYTES in snapshot:
            return {"native_loot": proof, INSPECTION_BYTES: snapshot[INSPECTION_BYTES]}
        if action != "claim" and OPEN_REPLY_BYTES not in snapshot:
            host.last_game, host.last_seen = snapshot, time.monotonic()
        if action == "open":
            if proof.get("status") == "unlocked":
                if (pried or fixture_nonempty or tool_receipt or not key_unlock_only(crate, area)
                        or not proof["invoked"] or proof["looted"] or proof["trait_calls"] or proof["item_count"] or proof["items"]
                        or proof["escrow_slot"] != "-" or snapshot.get(VEHICLE_LOCKS, {}).get(crate) is not False
                        or snapshot.get("native_loot_crates", {}).get(crate, {}).get("state") != "ready"):
                    raise RuntimeError("The stock key unlock did not verify")
                if memory_escrow:
                    candidate = copy_pending_loot(host.party, KEY_UNLOCKS, character=character)
                else:
                    candidate = party.load_party(host.party)
                candidate.setdefault(KEY_UNLOCKS, {})[crate] = {"id": operation_id, "opener": character}
                result = {UNLOCK_RESULT: {"map": area, "crate": crate, "opener": character, "locked": False}}
                receipts = candidate["receipts"].setdefault(character, [])
                receipts.append({"id": operation_id, "request": unlock_request, "result": result})
                del receipts[:-party.RECENT_ACTIONS]
                revision = None
                if memory_escrow:
                    host.pending_host_save = bool(host.pending_host_save)
                else:
                    revision = await host.checkpoint_native(bridge, candidate)
                host.party = candidate
                host.native_checkpoint_unsafe = False
                host.control.event("native_loot_key_unlocked", revision=revision, operation_id=operation_id, **result[UNLOCK_RESULT])
                return result
            items = proof["items"]
            calls = proof["trait_calls"]
            capacity = loot_capacity(crate)
            if (not proof["invoked"] or not proof["looted"] or not valid_loot_trait_calls(crate, calls)
                    or proof["item_count"] != len(items) or len(items) > capacity
                    or len({item["actor"] for item in items}) != len(items)
                    or any(not valid_guid(item.get("guid")) for item in items)
                    or len({item["guid"] for item in items}) != len(items)
                    or proof["escrow_slot"] != arguments[0]):
                raise RuntimeError("The exact stock crate roll did not verify")
            if fixture_nonempty and (proof["status"] != FORCED_ROLL_STATUS or not items or proof["trait_calls"] != 3):
                raise RuntimeError("The exact staged stock stream draw did not produce a retained item")
            if (proof.get("memory_escrow") is True) != memory_escrow:
                raise RuntimeError("The stock crate roll did not verify its requested save mode")
            if memory_escrow:
                frame = {"slot": arguments[0], "map": area, "pending": True}
            else:
                frame = await asyncio.to_thread(native_host_save.record, host.native_profile, arguments[0], area,
                                                flush=True)
            roll = {"id": operation_id, "map": area, "crate": crate, "opener": character,
                    "lucky_looter": proof["lucky_looter"], "trait_source": proof["trait_source"],
                    "trait_calls": proof["trait_calls"], "items": items, "escrow": frame}
            if runtime_crate(crate):
                roll["runtime_visit"] = host.zone_epoch
            lid_evidence = {}
            # The resident dumpster uses its stock ClearLoot animation on each seat.
            # Its random pitch does not gate the opening or the shared roll.
            if (lid := random_lid(crate)) and not (resident_host and resident_dumpster(crate, area)):
                if resident_open and host.zone_epoch != epoch:
                    raise RuntimeError("The stock trunk visit changed before lid confirmation")
                angle = proof.get("lid_target")
                if resident_open and valid_lid_angle(lid, angle):
                    roll[lid[0]] = angle
                    lid_evidence = {"lid_source": "stock_move_target"}
                else:
                    opening = host.last_game if resident_open else snapshot
                    settled = await _settled_native_lid(bridge, opening, crate, lid)
                    if resident_open and host.zone_epoch != epoch:
                        raise RuntimeError("The stock trunk visit changed before lid settlement")
                    roll[lid[0]] = settled["native_loot_crates"][crate][lid[0]]
                    lid_evidence = {"lid_source": "settled_readback"}
                    host.last_game, host.last_seen = settled, time.monotonic()
            if memory_escrow:
                candidate = copy_pending_loot(host.party, STATE_KEY, KEY_UNLOCKS,
                                              character=character if tool_receipt else None)
            else:
                candidate = party.load_party(host.party)
            if crate in candidate.get(KEY_UNLOCKS, {}):
                del candidate[KEY_UNLOCKS][crate]
            candidate.setdefault(STATE_KEY, {})[crate] = roll
            result = {"native_loot_roll": public_roll(roll)}
            if tool_receipt:
                request, result_key, tool = tool_receipt
                result[result_key] = tool
                receipts = candidate["receipts"].setdefault(character, [])
                receipts.append({"id": operation_id, "request": request, "result": result})
                del receipts[:-party.RECENT_ACTIONS]
            if memory_escrow:
                # The typed item escrow exists, but the world change belongs to the next stock checkpoint.
                host.pending_host_save = bool(host.pending_host_save)
            elif tool_receipt:
                revision = await host.checkpoint_native(bridge, candidate, require_guest_frames=frozenset({character}))
            else:
                revision = await host.checkpoint_native(bridge, candidate)
            host.party = candidate
            host.native_checkpoint_unsafe = False
            if memory_escrow:
                host.control.event("native_loot_roll_accepted", **result["native_loot_roll"], **lid_evidence,
                                   bridge_reply_bytes=snapshot.get(OPEN_REPLY_BYTES))
            else:
                host.control.event("native_loot_roll_committed", revision=revision, **result["native_loot_roll"])
            if fixture_nonempty:
                result["native_loot_fixture"] = proof
            return result
        if action == "claim":
            if not proof["invoked"] or proof["escrow_slot"] != arguments[1]:
                raise RuntimeError("The exact stock crate item transfer did not verify")
            if resident and proof.get("retained") is not True:
                raise RuntimeError("The stock crate item transfer did not verify the selected save")
            credit, merge = None, {}
            if item["class_path"] in CASH_RANGES:
                credit = _verified_cash_credit(proof, item, snapshot.get("native_wallet"))
            elif proof["status"] == "merged" and "cash" not in proof:
                merge = verified_stack_merge(proof.get("merge", {}), guid, item.get("ammo"))
            elif proof["status"] not in ("claimed", "already_claimed") or "cash" in proof or "merge" in proof:
                raise RuntimeError("The exact stock crate item transfer did not verify")
            inventory_guid = merge.get("inventory_guid", guid)
            if resident and credit is None:
                row = snapshot.get(native_inventory_grant.PICKUP, {})
                if row.get("guid") != inventory_guid:
                    raise RuntimeError("The resident stock crate pickup did not return its exact item")
                native_inventory_grant.parse_item(f"{inventory_guid}@{item['class_path']}@{row.get('text')}")
            remember_claim_snapshot(host, bridge, snapshot)

            deferred = defer_save and (character == "host" or proof.get("retained") is True)
            if deferred:
                candidate = copy_pending_loot(host.party, STATE_KEY, character=character, cash=credit is not None)
                roll = candidate[STATE_KEY][crate]
                candidate[STATE_KEY][crate] = dict(roll, items=[row.copy() if row["guid"] == guid else row
                                                                for row in roll["items"]])
            else:
                candidate = party.load_party(host.party)
            claimed = next(row for row in candidate[STATE_KEY][crate]["items"] if row["guid"] == guid)
            claimed["claimed_by"] = character
            if credit:
                candidate["economy"].update(wallet=credit["after"], native_wallet_active=True)
                claimed["wallet_credit"] = credit
            result = {"native_loot_claim": {**claimed, **merge}, "native_loot_crate": crate}
            receipts = candidate["receipts"].setdefault(character, [])
            receipts.append({"id": operation_id, "request": fingerprint, "result": result})
            del receipts[:-party.RECENT_ACTIONS]
            if deferred:
                if character == "host":
                    host.pending_host_save = bool(host.pending_host_save or merge)
                else:
                    observed = host.last_game if resident and not snapshot.get("pawns") else snapshot
                    host.queue_guest_save(character, pawn, game=observed)
            else:
                revision = await host.checkpoint_native(bridge, candidate, require_guest_frames=frozenset({character} - {"host"}),
                                                        typed_inventory=bool(merge))
            host.party = candidate
            host.native_checkpoint_unsafe = False
            if deferred:
                host.control.event("native_loot_claim_accepted", operation_id=operation_id,
                                   bridge_reply_bytes=snapshot.get(CLAIM_REPLY_BYTES), **result["native_loot_claim"])
            else:
                host.control.event("native_loot_claim_committed", revision=revision, **result["native_loot_claim"])
            native_pickup_audio.committed(host, pawn, operation_id, claimed["class_path"], credit=credit)
            if credit is None:
                row = snapshot if resident or deferred and proof["status"] in ("claimed", "merged") else {}
                result = native_inventory_grant.with_pickup_row(
                    host, row, result, character, area, inventory_guid, resident_pawn=pawn if resident else None)
            if resident:
                if replays is None:
                    replays = host.resident_loot_claim_replays = {}
                replays[replay_key] = fingerprint, result
                if len(replays) > party.RECENT_ACTIONS * 4:
                    del replays[next(iter(replays))]
            return result
        if action == "seed":
            if not proof["lucky_looter"]:
                raise RuntimeError("The exact stock guest Lucky Looter fixture did not verify")
            await host.checkpoint_native(bridge, require_guest_frames=frozenset({character} - {"host"}))
            host.native_checkpoint_unsafe = False
        return {"native_loot": proof}
    except (OSError, RuntimeError, ValueError):
        if host.native_checkpoint_unsafe:
            host.stopping = True
        raise

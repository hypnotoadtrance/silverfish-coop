"""Relay quest XP through the retained and live stock guest saves."""

import asyncio
import contextlib
import time
import uuid

from . import party
from .local_bridge import LocalCommandNotSubmitted
from .resident_projection_retry import projection_binding


PENDING = "native_quest_xp_pending"
RESIDENT = "native-resident-quest-xp"
RESIDENT_REPLY = RESIDENT + "-reply"
PROJECT = "native-resident-quest-xp-project"
PROJECT_REPLY = PROJECT + "-reply"
FRAME = "native_earned_quest_xp"
HOST_EARNED = "native_guest_earned_quest_xp"
MAX_XP = 2**31 - 1
UNCONFIRMED = "native_quest_xp_settlement_pending"


class GrantRefused(RuntimeError):
    """The game reported no change for this request."""


def queue(player: dict, amount: int) -> None:
    player[PENDING] = player.get(PENDING, 0) + amount


def pending_recipients(host, candidate: dict) -> list[tuple[str, str, int]]:
    if not host.native_guest or not host.last_game.get("native_guest_xp_ready"):
        return []
    recipients = host.native_recipients()
    return [(character, recipients[character]["pawn"], player[PENDING])
            for character, player in candidate["players"].items()
            if character in recipients and recipients[character]["connected"] and player.get(PENDING, 0) > 0]


async def project(host, bridge, candidate: dict, recipients: list[tuple[str, str, int]]) -> frozenset[str]:
    """Apply the planned XP and return the detached saves the commit must contain."""
    source = host.last_game.get("map")
    for character, pawn, amount in recipients:
        snapshot = await bridge.command("native-guest-quest-xp", pawn, str(amount), timeout=5)
        proof = snapshot.get("native_guest_xp", {})
        if (snapshot.get("state") != "hosting" or snapshot.get("map") != source or proof.get("map") != source
                or proof.get("pawn") != pawn or proof.get("after", -1) - proof.get("before", -1) != amount):
            raise RuntimeError("The detached guest quest XP did not survive native readback")
        host.last_game, host.last_seen = snapshot, time.monotonic()
        candidate["players"][character].pop(PENDING)
    return frozenset(character for character, _, _ in recipients)


def parse_resident_reply(raw, fields):
    row = raw[:-1].split("\t") if raw.endswith("\n") and len(raw) <= 2048 else []
    if len(row) != 13 or tuple(row[:7]) != (RESIDENT_REPLY, "1", fields[0], *fields[2:6]):
        raise RuntimeError("The native quest XP receipt did not match the guest and operation")
    if row[7] != "accepted":
        reason = row[8]
        if row[7] == "error" and reason in (
                "stock_quest_xp_scope_unavailable", "stock_quest_xp_receipt_capacity", "guest_quest_xp_save_not_detached",
                "guest_quest_xp_delta_out_of_range", "guest_quest_xp_flags_unavailable",
                "guest_quest_xp_balance_out_of_range", "guest_quest_xp_write_rolled_back"):
            raise GrantRefused(reason)
        raise RuntimeError(reason)
    before, after, earned_before, earned_after = map(int, row[9:13])
    if (not 0 <= before < after <= MAX_XP or not 0 <= earned_before < earned_after <= MAX_XP
            or after - before != int(fields[6]) or earned_after - earned_before != after - before):
        raise RuntimeError("The native quest XP receipt did not verify the exact increase")
    return before, after, earned_after


def parse_projection_reply(raw, fields):
    row = raw[:-1].split("\t") if raw.endswith("\n") and len(raw) <= 2048 else []
    if len(row) != 15 or tuple(row[:9]) != (PROJECT_REPLY, "1", fields[0], *fields[2:]):
        raise RuntimeError("The local quest XP projection belonged to another visit")
    if row[9] != "accepted":
        raise RuntimeError(row[10])
    before, after, earned_before, earned_after = map(int, row[11:15])
    expected = int(fields[7])
    if (not 0 <= before <= after <= MAX_XP or not 0 <= earned_before <= earned_after <= MAX_XP
            or earned_after != max(earned_before, expected) or after - before != earned_after - earned_before):
        raise RuntimeError("The local quest XP projection did not verify the exact increase")
    return earned_after


class ResidentRewards:
    def __init__(self):
        self.active = {}
        self.retry_after = {}
        self.earned = {}

    def frame(self, host, character):
        # Native objectives update the detached save directly. A worker receipt
        # can arrive before the next status frame, so keep the newer total.
        native_earned = host.last_game.get(HOST_EARNED, {}).get(character, 0)
        receipt_earned = self.earned.get(character, 0)
        if not (earned := max(native_earned, receipt_earned)):
            return None
        return {"character": character, "session": host.control.generation, "visit": host.zone_epoch,
                "map": host.last_game.get("map"), "earned": earned}

    async def settle(self, host, bridge, *, input_pending=None):
        if host.transitioning or host.native_checkpoint_unsafe or host.stopping:
            return
        area = host.last_game.get("map")
        if host.last_game.get("state") != "hosting" or not area:
            return
        from .native_inventory import retain_guest_save

        now = time.monotonic()
        recipients = host.native_recipients()
        attempted = False
        for character in dict.fromkeys((*recipients, *self.active)):
            if attempted and input_pending is not None and input_pending():
                return
            recipient = recipients.get(character)
            player = host.party["players"].get(character)
            amount = player.get(PENDING, 0) if player else 0
            if amount <= 0 or now < self.retry_after.get(character, 0):
                continue
            recovery = self.active.get(character)
            connected = recipient is not None and recipient["connected"]
            if not connected and (recovery is None or character not in host.pending_guest_saves):
                continue
            pawn = recipient["pawn"] if connected else "-"
            # Finish an in-flight grant and allow one per pass under sustained input.
            attempted = True
            try:
                if connected and not await retain_guest_save(host, bridge, character, pawn):
                    raise RuntimeError("native_quest_xp_save_retention_unavailable")
                operation, granted = recovery if recovery else (uuid.uuid4().hex, amount)
                self.active[character] = operation, granted
                before, after, earned = await bridge.command(RESIDENT, area, pawn, character, operation, str(granted), timeout=3)
            except (OSError, RuntimeError, ValueError) as error:
                if recovery is None and isinstance(error, (GrantRefused, LocalCommandNotSubmitted)):
                    self.active.pop(character, None)
                self.retry_after[character] = time.monotonic() + 2
                host.control.event("native_resident_quest_xp_deferred", character_id=character, reason=str(error))
                continue
            player = host.party["players"][character]
            remaining = player[PENDING] - granted
            if remaining:
                player[PENDING] = remaining
            else:
                player.pop(PENDING)
            self.active.pop(character)
            self.retry_after.pop(character, None)
            self.earned[character] = earned
            host.control.event("native_resident_quest_xp_applied", character_id=character, before=before, after=after)


class GuestRewards:
    def __init__(self):
        self.binding = None
        self.task = None
        self.earned = None
        self.retry_after = 0

    async def close(self):
        if self.task is not None:
            self.task.cancel()
            with contextlib.suppress(asyncio.CancelledError):
                await self.task
        self.__init__()

    async def sync(self, client, active):
        scope = client.stock_interaction_scope() if active else None
        binding = projection_binding(client, scope)
        if self.binding != binding:
            await self.close()
            self.binding = binding
        if self.task is not None:
            if not self.task.done():
                return
            self.earned = await self.task
            self.task = None
            if self.earned is None:
                self.retry_after = time.monotonic() + .75
        if binding is None or time.monotonic() < self.retry_after:
            return
        session, visit, area, _ = scope
        character = client.invite["character_id"]
        frame = client.gameplay.get(FRAME)
        if (binding[1] != uuid.UUID(character).hex or not isinstance(frame, dict)
                or tuple(frame.get(key) for key in ("session", "visit", "map", "character")) !=
                (session, visit, area, character) or time.monotonic() - client.gameplay_seen >= 3):
            return
        earned = frame.get("earned")
        if type(earned) is not int or not 0 <= earned <= MAX_XP or (self.earned is not None and earned <= self.earned):
            return
        self.task = asyncio.create_task(self._apply(client, binding, earned))

    @staticmethod
    async def _apply(client, binding, earned):
        scope, save, _ = binding
        if projection_binding(client, scope) != binding:
            return None
        session, visit, area, pawn = scope
        try:
            return await client.bridge.command(PROJECT, session, visit, area, save, pawn, str(earned),
                                               update_status=False, timeout=2)
        except (OSError, RuntimeError, ValueError) as error:
            with contextlib.suppress(OSError):
                client.control.event("native_guest_quest_xp_deferred", reason=str(error))
            return None


async def settle(host, bridge) -> None:
    recipients = pending_recipients(host, host.party)
    if not recipients:
        return
    defer_save = host.last_game.get("native_guest_save_retention") is True
    if defer_save:
        from .native_inventory import retain_guest_save

        for character, pawn, _amount in recipients:
            if not await retain_guest_save(host, bridge, character, pawn):
                return
    candidate = party.load_party(host.party)
    host.native_checkpoint_unsafe = True
    try:
        applied = await project(host, bridge, candidate, recipients)
        if not defer_save:
            await host.checkpoint_native(bridge, candidate, require_guest_frames=applied)
    except (OSError, RuntimeError, ValueError):
        host.stopping = True
        raise
    host.party = candidate
    host.native_checkpoint_unsafe = False

"""Relay stock cash edits as cumulative changes from each admitted character."""

import asyncio
import contextlib
import re
import time
import uuid
from typing import NamedTuple

from . import party
from .local_bridge import LocalCommandDeferred
from .resident_projection_retry import projection_binding


REPORT = "wallet-guest-report"
SYNC = "wallet-guest-sync"
RESIDENT_SYNC = "native-resident-wallet-project"
RESIDENT_REPORT = "native-resident-wallet-report"
RESIDENT_REPLY = "native-resident-wallet-reply"
CHANGE = "wallet_guest_change"
ACK = "wallet_guest_ack"
DEBT = "shared_debt"
DEBT_STATUS = "native_debt_balance"
ESCAPE_STATUS = "native_campaign_escaped"
ESCAPE = "campaign_escape_visit"
SHOW_ESCAPE = "native-resident-escape-show"
MAX_TOTAL = 2**53 - 1
MIN_CASH, MAX_CASH = -(2**31), 2**31 - 1
_NUMBER = re.compile(r"-?[0-9]{1,16}")


def parse_sequence(sequence, total, *, minimum=1):
    if not (_NUMBER.fullmatch(sequence) and _NUMBER.fullmatch(total)):
        raise ValueError("Invalid guest wallet counters")
    sequence, total = int(sequence), int(total)
    if not (minimum <= sequence <= MAX_TOTAL and -MAX_TOTAL <= total <= MAX_TOTAL):
        raise ValueError("Invalid guest wallet counters")
    return sequence, total


def parse_change(fields):
    _, session, stream, sequence, total = fields
    if not (party.REQUEST_ID.fullmatch(session) and party.REQUEST_ID.fullmatch(stream)):
        raise ValueError("Invalid guest wallet scope")
    return session, stream, *parse_sequence(sequence, total)


def parse_resident_reply(raw, fields):
    row = raw[:-1].split("\t") if raw.endswith("\n") and len(raw) <= 2048 else []
    command = fields[1]
    scope = fields[2:8] if command == RESIDENT_SYNC else fields[2:7]
    identity = (RESIDENT_REPLY, "1", fields[0], command, *scope)
    expected = len(identity) + (2 if command == RESIDENT_SYNC else 6)
    if len(row) != expected or tuple(row[:len(identity)]) != identity:
        raise RuntimeError("The native wallet receipt did not identify its scope")
    status, reason, *values = row[len(identity):]
    if status != "accepted":
        raise RuntimeError(reason or "The native wallet did not verify the update")
    if command == RESIDENT_SYNC:
        return None
    sequence, total = parse_sequence(*values[:2])
    balance = int(values[2])
    if str(balance) != values[2] or not MIN_CASH <= balance <= MAX_CASH:
        raise RuntimeError("The native wallet receipt did not identify the shared balance")
    status_sequence, _ = parse_sequence(values[3], "0")
    if str(status_sequence) != values[3]:
        raise RuntimeError("The native wallet receipt did not identify the stock status sequence")
    return sequence, total, balance, status_sequence


def _resident_host_visit(host):
    game = host.last_game
    pawn = game.get("pawns", {}).get("local", {}).get("name")
    return game.get("map"), host.zone_epoch, game.get("save_scope"), pawn


async def settle(host, bridge, character, target, operation):
    try:
        session, stream, sequence, total = parse_change((REPORT, *target.split("@")))
        owner = uuid.UUID(character).hex
        if not party.REQUEST_ID.fullmatch(operation):
            raise ValueError("Invalid guest wallet operation")
    except (AttributeError, TypeError, ValueError) as error:
        raise party.RuleError("invalid_guest_wallet_report") from error
    if (session != host.control.generation or bridge.local_bridge is None or not host.native_guest
            or not host.native_profile or host.stopping or host.transitioning or host.native_checkpoint_unsafe
            or host.last_game.get("state") != "hosting"):
        raise party.RuleError("guest_wallet_unavailable")

    resident = getattr(host, "resident_native_host", False)
    if resident:
        visit = _resident_host_visit(host)
        area, _, save_scope, host_pawn = visit
        member = host.native_recipients().get(character)
        if not (area and save_scope and host_pawn and member and member.get("connected") and member.get("pawn")):
            raise party.RuleError("guest_wallet_unavailable")
        accepted, applied, balance, status_sequence = await bridge.command(
            RESIDENT_REPORT, area, member["pawn"], character, session, stream, str(sequence), str(total), timeout=3)
        if (_resident_host_visit(host) != visit or not host.resident_native_host or host.transitioning
                or host.last_game.get("state") != "hosting" or session != host.control.generation):
            raise RuntimeError("The native wallet report no longer belongs to the current host")
    else:
        snapshot = await bridge.command(REPORT, session, owner, stream, str(sequence), str(total), timeout=3)
        message = snapshot.get("ack", {}).get("message")
        counters = message.split(" ") if isinstance(message, str) else ()
        if len(counters) != 2:
            raise RuntimeError("The stock wallet receipt did not include its counters")
        accepted, applied = parse_sequence(*counters)
        balance = snapshot.get("native_wallet")
        if (snapshot.get("state"), snapshot.get("map")) != ("hosting", host.last_game.get("map")):
            raise RuntimeError("The stock wallet did not verify its guest report")
        host.last_game, host.last_seen = snapshot, time.monotonic()
    if (type(balance) is not int or not MIN_CASH <= balance <= MAX_CASH
            or accepted < sequence or accepted == sequence and applied != total):
        raise RuntimeError("The stock wallet did not verify its guest report")
    current_balance = balance
    if resident:
        if host.last_game.get("sequence", 0) <= status_sequence:
            # Publish the verified balance with the ACK until a later stock sample replaces it.
            host.last_game = bridge.remember_local_wallet(host.last_game, {
                "map": area, "native_wallet": balance, "sequence": status_sequence,
            })
        else:
            current_balance = host.last_game.get("native_wallet")
    if type(current_balance) is int and MIN_CASH <= current_balance <= MAX_CASH:
        host.party["economy"].update(wallet=current_balance, native_wallet_active=True)
    receipt = [stream, accepted, applied]
    if host.guest_wallet_receipts.get(character) != receipt:
        host.guest_wallet_receipts[character] = receipt
        host.control.event("native_guest_wallet_settled", character=character, sequence=accepted,
                           reported_total=applied, balance=balance)
    return {ACK: receipt}


class _Projection(NamedTuple):
    scope: tuple[str, str, str, str]
    save: str | None
    balance: int
    sequence: int
    total: int
    debt: int | None
    generation: int
    escaped: bool = False

    @property
    def binding(self):
        return self.scope, self.save, self.generation

    @property
    def amounts(self):
        values = self.balance, self.sequence, self.total
        return values if self.debt is None else (*values, self.debt)


class GuestWallet:
    def __init__(self):
        self.stream = uuid.uuid4().hex
        self.projection = None
        self.projection_job = None
        self.projection_retry_after = 0.0
        self.report = None
        self.last_report = None
        self.retry_after = 0.0

    async def close(self):
        await self._cancel_projection()
        if self.report is not None:
            self.report.cancel()
            with contextlib.suppress(asyncio.CancelledError):
                await self.report
            self.report = None

    async def _cancel_projection(self):
        if self.projection_job is not None:
            _, task = self.projection_job
            self.projection_job = None
            task.cancel()
            with contextlib.suppress(asyncio.CancelledError):
                await task
        self.projection_retry_after = 0.0

    async def _project_resident(self, client, projection):
        if projection_binding(client, projection.scope) != projection.binding:
            return .05
        try:
            await client.bridge.command(RESIDENT_SYNC, *projection.scope, projection.save, self.stream,
                                        *map(str, projection.amounts), timeout=2, update_status=False,
                                        skip_if_busy=True)
            # The stock ending reads the local wallet when it opens. Only present
            # it after the final shared balances have reached this exact pawn.
            if projection.escaped:
                if (projection_binding(client, projection.scope) != projection.binding
                        or client.gameplay.get(ESCAPE) != projection.scope[1]):
                    return .05
                await client.bridge.command(SHOW_ESCAPE, *projection.scope, projection.save,
                                            timeout=2, update_status=False, skip_if_busy=True)
        except LocalCommandDeferred:
            return .05
        except (OSError, RuntimeError, ValueError) as error:
            client.control.event("native_guest_wallet_projection_deferred", reason=str(error))
            return .5
        return 0.0

    async def _send(self, client, change):
        session, _, sequence, _ = change
        target = "@".join(map(str, change))
        operation = uuid.uuid5(uuid.UUID(self.stream), f"{session}:{sequence}").hex
        try:
            await client.gameplay_action(REPORT, operation, target)
        except (OSError, RuntimeError, ValueError) as error:
            client.control.event("native_guest_wallet_report_deferred", reason=str(error))

    async def sync(self, client):
        if self.report is not None and self.report.done():
            await self.report
            self.report = None
        scope = client.stock_interaction_scope()
        resident = client.last_game.get("native_resident_guest_status") is True
        binding = projection_binding(client, scope) if resident else (scope, None, 0)
        if self.projection_job is not None:
            pending, task = self.projection_job
            if pending.binding != binding:
                await self._cancel_projection()
            elif task.done():
                self.projection_job = None
                delay = await task
                if delay:
                    self.projection_retry_after = time.monotonic() + delay
                else:
                    self.projection = pending
        balance = client.gameplay.get("shared_wallet")
        if (not scope or binding is None or client.bridge.local_bridge is None or ACK not in client.gameplay
                or type(balance) is not int or not MIN_CASH <= balance <= MAX_CASH
                or time.monotonic() - client.gameplay_seen >= 3):
            return
        _, save, generation = binding
        if resident and (not isinstance(save, str) or not party.REQUEST_ID.fullmatch(save)):
            return
        session = scope[0]
        ack = client.gameplay[ACK]
        sequence, total = 0, 0
        if isinstance(ack, list) and len(ack) == 3 and ack[0] == self.stream:
            _, sequence, total = ack
            if (type(sequence) is not int or not 0 < sequence <= MAX_TOTAL
                    or type(total) is not int or abs(total) > MAX_TOTAL):
                return
        if self.projection and self.projection.scope[0] == session and sequence < self.projection.sequence:
            return
        debt = client.gameplay.get(DEBT)
        if type(debt) is not int or not MIN_CASH <= debt <= MAX_CASH:
            debt = None
        escaped = resident and debt is not None and client.gameplay.get(ESCAPE) == scope[1]
        projection = _Projection(scope, save, balance, sequence, total, debt, generation, escaped)
        if projection != self.projection:
            if resident:
                if self.projection_job is None and time.monotonic() >= self.projection_retry_after:
                    task = asyncio.create_task(self._project_resident(client, projection))
                    self.projection_job = projection, task
                # A replacement stock connection needs its baseline before we read local edits.
                if self.projection is None or self.projection.binding != binding:
                    return
            else:
                try:
                    await client.bridge.command(SYNC, session, self.stream, *map(str, projection.amounts),
                                                timeout=2, update_status=False)
                except (OSError, RuntimeError, ValueError) as error:
                    client.control.event("native_guest_wallet_projection_deferred", reason=str(error))
                    return
                self.projection = projection
        if (client.stock_interaction_scope() != scope
                or resident and projection_binding(client, scope) != binding):
            return

        game = client.bridge.snapshot() or client.last_game
        if resident and game.get("save_scope") != save:
            return
        if (change := game.get(CHANGE)) and change[:2] == (session, self.stream) and change[2] > sequence:
            if self.report is None and (change != self.last_report or time.monotonic() >= self.retry_after):
                self.last_report = change
                self.retry_after = time.monotonic() + 1.0
                self.report = asyncio.create_task(self._send(client, change))

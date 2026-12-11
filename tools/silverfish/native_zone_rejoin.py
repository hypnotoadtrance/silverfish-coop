"""Recover interrupted Unreal joins after travel or a guest title return."""

import contextlib
import time
from typing import TYPE_CHECKING
import uuid

from .campaign import DEFAULT_RECONNECT_GRACE
from .local_bridge import LocalCommandReplyUnavailable
from .runtime import MENU, NATIVE_RESIDENT_GUEST_STATUS

if TYPE_CHECKING:
    from .service import Client


# The native ordinary visit stays eligible through both waits.
JOIN_WAIT = 18
ACTIVE_JOIN_GRACE = 15
JOINED_BEFORE_RETURN = "stock native guest joined before recovery"


def preserves_private_scope(client: "Client", snapshot: dict | None) -> bool:
    """An existing resident visit may only recover the guest who owns the current save scope."""
    if (getattr(client.bridge, "local_bridge", None) is None or not client.invite.get("native_zones")
            or client.game_visit is None):
        return True
    scope = client.invite["character_id"].replace("-", "")
    return bool(len(scope) == 32 and snapshot and snapshot.get("save_scope") == scope)


def stock_title_ready(snapshot: dict) -> bool:
    return (snapshot.get(NATIVE_RESIDENT_GUEST_STATUS) is True
            and (snapshot.get("mode"), snapshot.get("state"), snapshot.get("map")) == ("idle", "ready", MENU)
            and snapshot.get("server_connection") is False and snapshot.get("remote_clients") == 0)


def may_join(client: "Client", visit: tuple[str | None, str | None, str | None]) -> bool:
    return (not client.stopping and not client.check_host_end() and not client.suspended
            and not client.server_transitioning and client.transport.game_access
            and (client.host_session, client.zone_epoch, client.expected_zone) == visit)


async def command_with_ack(bridge, action: str, scope: str, *arguments: str, current=None, control=None,
                           timeout=8) -> dict | None:
    nonce = uuid.uuid4().hex
    try:
        return await bridge.command(action, scope, *arguments, command_id=nonce, timeout=timeout)
    except (TimeoutError, LocalCommandReplyUnavailable) as error:
        if getattr(bridge, "resident_guest_native_status", False) is not True:
            raise

        def superseded():
            return current is not None and not current()

        def acknowledged(state):
            return (superseded() or (state.get(NATIVE_RESIDENT_GUEST_STATUS) is True
                    and state.get("save_scope") == scope and type(state.get("sequence")) is int
                    and state.get("ack", {}).get("id") == nonce))

        # Native status records the same acknowledgement as the compact command reply.
        try:
            snapshot = await bridge.wait_for(acknowledged, timeout=2, interval=.025)
        except TimeoutError:
            raise TimeoutError(f"The game did not confirm {action}") from error
        if superseded():
            return None
        ack = snapshot["ack"]
        if ack["result"] != "accepted":
            raise RuntimeError(ack["message"] or f"The game declined {action}") from error
        if control is not None:
            control.event("native_guest_lifecycle_receipt_recovered", action=action)
        return snapshot


def reserved_return_frame(client: "Client", visit: tuple[str | None, str | None, str | None]) -> dict | None:
    if not may_join(client, visit) or client.bridge.process.poll() is not None:
        return None
    snapshot = client.bridge.snapshot()
    return snapshot if preserves_private_scope(client, snapshot) else None


def stop_after_title_returns(client: "Client", visit: tuple[str | None, str | None, str | None],
                             snapshot: dict) -> bool:
    if client.empty_zone_retry.note_title_ejection(client, snapshot) is not True:
        return False
    # Embedded engine startup imports this module before Pause exit is available.
    from . import native_session_exit

    client.session_stop_reason = native_session_exit.GUEST_TITLE_RETRY_EXHAUSTED
    client.stopping = True
    with contextlib.suppress(OSError):
        client.control.event(client.session_stop_reason, zone_epoch=visit[1], map=visit[2])
    return True


class InitialEntryFailed(RuntimeError):
    pass


class ReservedReturnToTitle(RuntimeError):
    """A confirmed stock return can use the reserved route's retry immediately."""


class InitialEntryRetry:
    """Bound repeated stock join attempts before the first hosted inventory arrives."""

    limit = 3

    def __init__(self) -> None:
        self._visit = None
        self._arrival_sequence = None
        self._failed_attempt_sequence = -1
        self.failures = 0
        self.return_errors = 0

    def _matches(self, client: "Client", visit, snapshot: dict) -> bool:
        if self._visit != visit:
            self._visit, self._arrival_sequence, self.failures = visit, None, 0
            self._failed_attempt_sequence = -1
            self.return_errors = 0
        # Hydration is retained across stock pawn replacement, even after ready() becomes false.
        if (client.guest_inventory_bootstrap.hydrated is not None
                or snapshot.get(NATIVE_RESIDENT_GUEST_STATUS) is not True
                or not all(visit) or (client.host_session, client.zone_epoch, client.expected_zone) != visit):
            return False
        scope = client.invite["character_id"].replace("-", "")
        return len(scope) == 32 and snapshot.get("save_scope") == scope and type(snapshot.get("sequence")) is int

    def observe_entry(self, client: "Client", visit, snapshot: dict) -> None:
        if ((snapshot.get("mode"), snapshot.get("map")) == ("client", visit[2])
                and snapshot.get("state") in {"joining", "connected"} and self._matches(client, visit, snapshot)):
            self._arrival_sequence = max(self._arrival_sequence or 0, snapshot["sequence"])

    def _attempt_sequence(self, visit, pending_join) -> int:
        attempt = self._arrival_sequence if self._arrival_sequence is not None else -1
        # An accepted join command can precede a return without a destination frame.
        if pending_join is not None and pending_join[0] == visit:
            attempt = max(attempt, pending_join[1])
        return attempt

    def observe_return(self, client: "Client", visit, snapshot: dict, *, pending_join=None) -> bool:
        if ((snapshot.get("mode"), snapshot.get("state"), snapshot.get("map")) != ("idle", "ready", MENU)
                or snapshot.get("server_connection") is not False or snapshot.get("remote_clients") != 0
                or not self._matches(client, visit, snapshot)):
            return False
        attempt = self._attempt_sequence(visit, pending_join)
        if not self._failed_attempt_sequence < attempt < snapshot["sequence"]:
            return False
        self._arrival_sequence = None
        self._failed_attempt_sequence = attempt
        self.return_errors = 0
        self.failures += 1
        return self.failures >= self.limit

    def observe_return_error(self, client: "Client", visit, snapshot: dict, *, pending_join=None) -> bool:
        if not self._matches(client, visit, snapshot):
            return False
        attempt = self._attempt_sequence(visit, pending_join)
        if not self._failed_attempt_sequence < attempt <= snapshot["sequence"]:
            return False
        self.return_errors += 1
        return self.return_errors >= self.limit


class EmptyZoneRetry:
    title_return_limit = 3

    def __init__(self) -> None:
        self._target: tuple[str, str, str] | None = None
        self._used = False
        self._ejected_scope: str | None = None
        self._title_returns: list[float] = []
        self._title_sequence = self._join_sequence = -1
        self._title_recovery_started: float | None = None

    def note_transition(self, session: str, epoch: str, zone: str) -> None:
        target = (session, epoch, zone)
        if target != self._target:
            self._target, self._used, self._ejected_scope = target, False, None
            self._title_returns.clear()
            self._title_sequence = self._join_sequence = -1
            self._title_recovery_started = None

    def note_stock_join(self, target: tuple[str, str, str], sequence: int | None, *, connected: bool = False) -> None:
        self.note_transition(*target)
        if type(sequence) is int:
            self._join_sequence = max(self._join_sequence, sequence)
        if connected:
            self._title_recovery_started = None

    def note_title_ejection(self, client: "Client", snapshot: dict) -> bool:
        if (not client.invite.get("native_zones") or client.stopping or client.suspended
                or client.server_transitioning or not client.transport.game_access or client.bridge.process.poll() is not None
                or not client.host_session or not client.zone_epoch or client.expected_zone not in client.allowed_maps):
            return False
        target = client.host_session, client.zone_epoch, client.expected_zone
        if snapshot.get("map") != MENU:
            return False
        previous = client.game_visit
        # A destination can return to title before it becomes the connected
        # visit. Only an accepted join for this destination qualifies.
        if previous != target and (
            previous is None or previous[0] != target[0] or not client.needs_travel
            or self._target != target or self._join_sequence < 0
        ):
            return False
        if ((snapshot.get("state"), snapshot.get("mode")) not in (("disconnected", "client"), ("ready", "idle"))
                or snapshot.get("server_connection") is not False or snapshot.get("remote_clients") != 0):
            return False
        scope = client.invite["character_id"].replace("-", "")
        if len(scope) != 32 or snapshot.get("save_scope") != scope:
            return False
        self.note_transition(*target)
        if not client.needs_travel:
            self._used, self._ejected_scope = False, scope
        sequence = snapshot.get("sequence")
        if snapshot.get(NATIVE_RESIDENT_GUEST_STATUS) is not True or type(sequence) is not int:
            return False
        now = time.monotonic()
        self._title_returns = [seen for seen in self._title_returns if now - seen < DEFAULT_RECONNECT_GRACE]
        # The bridge publishes new sequences while staying on the same title.
        # Only a newer accepted stock join can qualify another return.
        if self._title_sequence <= self._join_sequence < sequence:
            self._title_sequence = sequence
            self._title_returns.append(now)
            if self._title_recovery_started is None:
                self._title_recovery_started = now
        return (len(self._title_returns) >= self.title_return_limit
                or self._title_recovery_started is not None
                and now - self._title_recovery_started >= DEFAULT_RECONNECT_GRACE)

    def clear(self) -> None:
        self._used = True

    def _current(self, client: "Client", target: tuple[str, str, str]) -> bool:
        return (self._target == target and not self._used
                and (client.host_session, client.zone_epoch, client.expected_zone) == target
                and client.needs_travel and not client.stopping and not client.suspended
                and not client.server_transitioning and client.native_return_reservation is None
                and not client.check_host_end() and client.transport.game_access and client.bridge.process.poll() is None)

    def _empty_title(self, client: "Client", snapshot: dict | None, phase: str, mode: str) -> bool:
        return bool(snapshot and snapshot.get("map") == MENU and snapshot.get("state") == phase
                    and snapshot.get("mode") == mode and snapshot.get("server_connection") is False
                    and snapshot.get("remote_clients") == 0
                    and preserves_private_scope(client, snapshot)
                    and (snapshot.get(NATIVE_RESIDENT_GUEST_STATUS) is not True
                         or snapshot.get("save_scope") == client.invite["character_id"].replace("-", ""))
                    and (self._ejected_scope is None or snapshot.get("save_scope") == self._ejected_scope)
                    and (client.transport.game_packets_sent, client.transport.game_packets_received) == (0, 0))

    async def after_timeout(self, client: "Client", epoch: str | None) -> bool:
        target = self._target
        if target is None or target[1] != epoch or not self._current(client, target):
            return False
        snapshot = client.bridge.snapshot()
        if not self._empty_title(client, snapshot, "joining", "client"):
            return False
        ack = snapshot.get("ack", {})
        if (ack.get("result"), ack.get("message")) != ("accepted", "client travel requested"):
            return False

        seen = client.gameplay_seen
        # The join watcher may have just consumed a snapshot. Verify the current visit
        # without waiting for the next periodic read before rotating the local endpoint.
        await client.refresh_gameplay(project=False, force=True)
        snapshot = client.bridge.snapshot()
        if (client.gameplay_seen <= seen or not self._current(client, target)
                or not self._empty_title(client, snapshot, "joining", "client")):
            return False
        if await client.leave_for_rejoin(snapshot) is True:
            return True
        if not self._current(client, target) or not self._empty_title(client, client.last_game, "ready", "idle"):
            return False

        self.clear()
        event = "native_guest_title_empty_join_retry" if self._ejected_scope else "native_zone_empty_join_retry"
        client.control.event(event, zone_epoch=epoch, map=target[2],
                             local_datagrams=client.transport.game_local_datagrams, sent=0, received=0)
        await client.open_game_link(renew_endpoint=True)
        return True

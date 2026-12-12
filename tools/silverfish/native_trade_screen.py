"""Maintain the exact open stock trade window in the current co-op visit."""

import asyncio
import time
import uuid
from dataclasses import dataclass

from . import party
from .local_bridge import LocalCommandNotSubmitted, LocalCommandReplyUnavailable
from .resident_projection_retry import projection_binding


PRESENCE = "native-trade-screen-presence"
MAX_SEQUENCE = (1 << 53) - 1
HANDOFF_RECHECK_SECONDS = .12
_RENEW_SECONDS = 3
_CLOSE_WINDOW_SECONDS = 12
_CLOSE_RETRY_SECONDS = .25


def valid_sequence(value):
    return type(value) is int and 0 < value <= MAX_SEQUENCE


async def perform(host, bridge, guest_id, character, target):
    from .native_guest_inventory import HostSnapshots

    fields = target.split("@") if isinstance(target, str) and len(target) <= 110 else ()
    if len(fields) != 5:
        raise party.RuleError("finite_shop_refused_trade_scope")
    session, epoch, kind, raw, edge = fields
    if (not party.REQUEST_ID.fullmatch(session) or not party.REQUEST_ID.fullmatch(epoch)
            or kind not in {"shop", "barter"} or edge not in {"touch", "close"}
            or not raw.isascii() or not raw.isdecimal() or len(raw) > 16 or not valid_sequence(int(raw))):
        raise party.RuleError("finite_shop_refused_trade_scope")
    visit = HostSnapshots.visit(host, guest_id, character, session, epoch)
    if visit is None or bridge.local_bridge is None:
        raise party.RuleError("finite_shop_refused_trade_scope")
    save = host.last_game.get("save_scope")
    identity = host.authenticated_guest(guest_id)
    if not save or identity is None:
        raise party.RuleError("finite_shop_refused_trade_scope")
    role, _ = identity
    _, binding = host.role_pawn(role)
    if binding is None or binding.pawn != visit.pawn:
        raise party.RuleError("finite_shop_refused_trade_scope")
    command = (PRESENCE, visit.area, visit.pawn, save, binding.connection, edge, kind, raw)
    try:
        await bridge.command(*command, timeout=.5, update_status=False)
    except (LocalCommandNotSubmitted, LocalCommandReplyUnavailable, TimeoutError):
        # A failed renewal can wait for the next pulse. Closing has no next
        # pulse, and repeating the same close cannot affect a newer screen.
        if (edge != "close" or host.last_game.get("save_scope") != save
                or HostSnapshots.visit(host, guest_id, character, session, epoch) != visit
                or host.role_pawn(role)[1] != binding):
            raise
        await bridge.command(*command, timeout=.5, update_status=False)
    return {}


@dataclass(frozen=True)
class Window:
    visit: tuple
    kind: str
    sequence: int
    save: str | None = None

    def target(self, edge):
        return "@".join((*self.visit[:2], self.kind, str(self.sequence), edge))


@dataclass
class PendingClose:
    window: Window
    operation: str
    expires: float
    retry_at: float
    next_touch: float


class GuestPresence:
    def __init__(self):
        self.scope = None
        self.window = None
        self.pending_close = {}
        self.tasks = {}
        self.retired = set()
        self.next_touch = 0.0

    @staticmethod
    def _window(game, visit):
        save = game.get("save_scope")
        barter = game.get("native_resident_barter_session")
        screen = getattr(barter, "screen", None)
        if (screen is not None and screen.visit_key == visit and barter.state in {"opening", "ready", "confirming"}
                and valid_sequence(screen.opened)):
            return Window(visit, "barter", screen.opened, save)
        shop = game.get("native_shop_view", {})
        if (shop.get("stock") and shop.get("state") in {"pending", "ready", "buying", "selling", "unloading"}
                and (shop.get("map"), shop.get("pawn")) == visit[2:] and valid_sequence(shop.get("sequence"))):
            return Window(visit, "shop", shop["sequence"], save)
        return None

    async def close(self):
        tasks = (*self.tasks.values(), *self.retired)
        for task in tasks:
            task.cancel()
        if tasks:
            await asyncio.gather(*tasks, return_exceptions=True)
        self.__init__()

    async def _send(self, client, window, edge, operation, binding):
        if projection_binding(client, window.visit) != binding:
            return False
        try:
            await client.gameplay_action(PRESENCE, operation, window.target(edge))
        except (OSError, RuntimeError, ValueError):
            return False
        return True

    async def _send_close(self, client, pending, binding):
        window = pending.window
        closed = await self._send(client, window, "close", pending.operation, binding)
        if self.pending_close.get(window) is pending:
            if closed:
                del self.pending_close[window]
            else:
                pending.retry_at = time.monotonic() + _CLOSE_RETRY_SECONDS

    def poll(self, client, visit, settling):
        for task in tuple(self.retired):
            if task.done():
                self.retired.remove(task)
                if not task.cancelled():
                    task.result()
        for lane, task in tuple(self.tasks.items()):
            if task.done():
                del self.tasks[lane]
                task.result()
        binding = projection_binding(client, visit)
        if binding is None:
            return
        now = time.monotonic()
        save = binding[1]
        observed = self._window(client.last_game, visit)
        if self.scope != binding:
            # A temporary unavailable scope is handled above. Once a new
            # binding is confirmed, its requests can use the lane immediately.
            self.scope = binding
            self.window = None
            self.pending_close.clear()
            for task in self.tasks.values():
                task.cancel()
                self.retired.add(task)
            self.tasks.clear()
        settling = {window for window in settling
                    if window is not None and (window.visit, window.save) == (visit, save)}
        sequences = {window.kind: window.sequence for window in settling}

        def waiting(window):
            # A later close can tombstone an older reservation of the same kind.
            return window.sequence >= sequences.get(window.kind, MAX_SEQUENCE + 1)

        for window, earlier in tuple(self.pending_close.items()):
            if window == observed:
                del self.pending_close[window]
            elif waiting(window):
                earlier.expires = now + _CLOSE_WINDOW_SECONDS
            elif now >= earlier.expires:
                del self.pending_close[window]
        if observed != self.window:
            if self.window is not None:
                window = self.window
                for earlier in tuple(self.pending_close):
                    if earlier.kind == window.kind and earlier.sequence < window.sequence and earlier not in settling:
                        del self.pending_close[earlier]
                self.pending_close[window] = PendingClose(
                    window, uuid.uuid4().hex, now + _CLOSE_WINDOW_SECONDS, now, self.next_touch)
            self.window = observed
            self.next_touch = now + _RENEW_SECONDS

        # Serialize closes of the same kind. A touch can run independently:
        # the host only renews the exact open sequence and never revives a close.
        for pending in self.pending_close.values():
            lane = pending.window.kind, "close"
            if lane not in self.tasks and not waiting(pending.window) and now >= pending.retry_at:
                self.tasks[lane] = asyncio.create_task(self._send_close(client, pending, binding))
        if self.window is not None and now >= self.next_touch:
            lane = self.window.kind, "touch"
            if lane not in self.tasks:
                self.tasks[lane] = asyncio.create_task(
                    self._send(client, self.window, "touch", uuid.uuid4().hex, binding))
                self.next_touch = now + _RENEW_SECONDS
        for pending in self.pending_close.values():
            lane = pending.window.kind, "touch"
            if lane not in self.tasks and pending.window in settling and now >= pending.next_touch:
                self.tasks[lane] = asyncio.create_task(self._send(client, pending.window, "touch", uuid.uuid4().hex, binding))
                pending.next_touch = now + _RENEW_SECONDS

"""Maintain the exact open stock trade window in the current co-op visit."""

import asyncio
import time
import uuid
from dataclasses import dataclass

from . import party
from .local_bridge import LocalCommandNotSubmitted, LocalCommandReplyUnavailable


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
    command = (PRESENCE, visit.area, visit.pawn, kind, raw, edge)
    try:
        await bridge.command(*command, timeout=.5, update_status=False)
    except (LocalCommandNotSubmitted, LocalCommandReplyUnavailable, TimeoutError):
        # A failed renewal can wait for the next pulse. Closing has no next
        # pulse, and repeating the same close cannot affect a newer screen.
        if edge != "close" or HostSnapshots.visit(host, guest_id, character, session, epoch) != visit:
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


class GuestPresence:
    def __init__(self):
        self.window = None
        self.pending_close = {}
        self.task = None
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
        if self.task is not None:
            self.task.cancel()
            await asyncio.gather(self.task, return_exceptions=True)
        self.__init__()

    async def _send(self, client, window, edge, operation):
        try:
            await client.gameplay_action(PRESENCE, operation, window.target(edge))
        except (OSError, RuntimeError, ValueError):
            return False
        return True

    async def _send_close(self, client, pending):
        window = pending.window
        closed = await self._send(client, window, "close", pending.operation)
        if self.pending_close.get(window.kind) is pending:
            if closed:
                del self.pending_close[window.kind]
            else:
                pending.retry_at = time.monotonic() + _CLOSE_RETRY_SECONDS

    def poll(self, client, visit, settling):
        if self.task is not None and self.task.done():
            self.task.result()
            self.task = None
        if visit is None:
            return
        now = time.monotonic()
        save = client.last_game.get("save_scope")
        observed = self._window(client.last_game, visit)
        if self.window is not None and (self.window.visit, self.window.save) != (visit, save):
            self.window = None
        for kind, earlier in tuple(self.pending_close.items()):
            if (earlier.window.visit, earlier.window.save) != (visit, save) or now >= earlier.expires:
                del self.pending_close[kind]
        if observed != self.window and (self.window is None or not settling):
            if self.window is not None:
                self.pending_close[self.window.kind] = PendingClose(
                    self.window, uuid.uuid4().hex, now + _CLOSE_WINDOW_SECONDS, now)
            self.window = observed
            self.next_touch = now + _RENEW_SECONDS

        if self.task is not None:
            return
        if self.window is not None and now >= self.next_touch:
            self.task = asyncio.create_task(self._send(client, self.window, "touch", uuid.uuid4().hex))
            self.next_touch = now + _RENEW_SECONDS
        elif pending := next((close for close in self.pending_close.values() if now >= close.retry_at), None):
            self.task = asyncio.create_task(self._send_close(client, pending))

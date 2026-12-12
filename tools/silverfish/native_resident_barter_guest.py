"""Open and settle the admitted guest's stock NPC barter screen off the gameplay loop."""

import asyncio
import contextlib
from dataclasses import dataclass
import re
import time
import uuid
from typing import NamedTuple

from . import native_npc_barter as stock
from . import native_resident_barter as host
from . import native_resident_combat, native_trade_screen, party
from .native_gold import valid_guid


PAINT = "native-resident-barter-paint"
SETTLE = "native-resident-barter-settle"
REFUSE = "native-resident-barter-refuse"
BUSY = "native-resident-barter-busy"
ACTIONS = (PAINT, SETTLE, REFUSE, BUSY)
REPLY = "native-resident-barter-view-reply"
SESSION = "native_resident_barter_session"
SESSION_ROW = "native-npc-barter-session"
EVENT_ROW = "native-npc-barter-event"
CONFIRM_ROW = "native-npc-barter-confirm"
MAX_BODY = host.MAX_BODY
MAX_HEADER = 2048
_MAX_SEQUENCE = 2**53 - 1
_CATALOG_REQUEST_SECONDS = 5
_EXCHANGE_REQUEST_SECONDS = 8
# Match the native barter view's retained confirmation lifetime.
_EXCHANGE_RECOVERY_SECONDS = 25
_SAVE_WAIT_SECONDS = 2
_STATES = {"waiting-identity", "opening", "ready", "confirming"}
_REASON = re.compile(r"(?:barter_view_|mutation_unverified_)[a-z0-9_]{1,90}")
_BUSINESS_REFUSAL = re.compile(r"barter_refused_[a-z0-9_]{1,90}")


class Screen(NamedTuple):
    opened: int
    session: str
    visit: str
    area: str
    pawn: str
    owner: str

    @property
    def visit_key(self):
        return self.session, self.visit, self.area, self.pawn

    @property
    def target(self):
        return "@".join((self.session, self.visit, self.owner))


class ScreenState(NamedTuple):
    screen: Screen
    state: str


class Confirmation(NamedTuple):
    screen: Screen
    sequence: int
    stock_id: str
    cash: str
    give: str
    receive: str


@dataclass(frozen=True)
class Menu:
    screen: Screen
    save: str
    character: str

    @property
    def bridge_fields(self):
        view = self.screen
        return view.session, view.visit, view.area, self.save, str(view.opened), view.owner

    def operation(self, kind, sequence):
        return uuid.uuid5(uuid.NAMESPACE_OID,
                          ":".join((*self.bridge_fields, self.character, kind, str(sequence)))).hex


def _screen(values, allow_waiting=False):
    opened, session, visit, area, pawn, owner = values
    if (not all(party.REQUEST_ID.fullmatch(value) for value in (session, visit))
            or not stock.pawn_in_map(pawn, area)
            or not (allow_waiting and owner == "-" or host.valid_owner(owner, area))):
        raise ValueError("Invalid native NPC barter screen scope")
    return Screen(stock.integer(opened, 1, _MAX_SEQUENCE), session, visit, area, pawn, owner)


def parse_session(fields):
    if len(fields) != 8 or fields[0] != SESSION_ROW or fields[1] not in _STATES:
        raise ValueError("Invalid native NPC barter screen")
    return ScreenState(_screen(fields[2:], fields[1] == "waiting-identity"), fields[1])


def parse_event(fields):
    if len(fields) == 8 and fields[0] == EVENT_ROW and fields[1] in ("open", "close"):
        return ScreenState(_screen(fields[2:]), fields[1])
    if len(fields) != 12 or fields[0] != CONFIRM_ROW:
        raise ValueError("Invalid native NPC barter event")
    screen = _screen(fields[2:8])
    sequence = stock.integer(fields[1], screen.opened + 1, _MAX_SEQUENCE)
    stock_id, cash, give, receive = fields[8:]
    payment = stock.integer(cash, 0, stock.MAX_CASH)
    selected = host._selection(give, receive)
    if (not valid_guid(stock_id) or not selected["give"] and not (selected["receive"] and payment)):
        raise ValueError("Invalid native NPC barter confirmation")
    return Confirmation(screen, sequence, stock_id, cash, give, receive)


def parse_reply(raw, fields):
    if len(fields) < 2 or fields[1] not in ACTIONS:
        raise host.BarterReplyError("Invalid native NPC barter view command")
    command = fields[1]
    expected = {PAINT: 8, SETTLE: 10, REFUSE: 9, BUSY: 9}[command]
    if len(fields) != expected or not isinstance(raw, str) or len(raw) > MAX_HEADER or not raw.endswith("\n"):
        raise host.BarterReplyError("Invalid native NPC barter view receipt")
    row = raw[:-1].split("\t")
    confirmation = "-" if command == PAINT else fields[8]
    identity = (REPLY, "1", fields[0], *fields[2:8], confirmation)
    if len(row) != 12 or tuple(row[:10]) != identity:
        raise host.BarterReplyError("The NPC barter view receipt belonged to another menu")
    status, reason = row[-2:]
    if not ((status, reason) == ("accepted", "-") or status == "error" and _REASON.fullmatch(reason)):
        raise host.BarterReplyError("Invalid native NPC barter view receipt status")
    return {"status": status, "reason": reason}


def _body(rows):
    if any(re.search(r"[\x00-\x1f\x7f]", column) for row in rows for column in row):
        raise ValueError("Invalid native NPC barter view column")
    value = "".join("\t".join(row) + "\n" for row in rows).encode("utf-8")
    if len(value) > MAX_BODY:
        raise ValueError("The native NPC barter view exceeded its body limit")
    return value


def _catalog_body(report):
    offers, preferences = report["stock"], report["preferences"]
    accepts = {True: "1", False: "0"}[report["accepts_cash"]]
    rows = [
        ("catalog", report["stock_id"], str(report["cash"]), accepts, str(report["seed"]),
         str(report["minimum_weapon_value"]), str(len(offers)), str(len(preferences))),
    ]
    rows.extend(("item", row["guid"], row["class_path"], str(row["ammo"]), str(row["weight"]), str(row["value"]),
                 "1" if row["never_drop"] else "0", str(row["quote"]), row["text"]) for row in offers)
    rows.extend(("pref", item_class, str(weight)) for item_class, weight in preferences.items())
    body = _body(rows)
    host._catalog(rows, report)
    return body


def _exchange_body(report, confirmation, operation):
    transfers = report["transfers"]
    rows = [
        ("exchange", report["operation_id"], report["stock_id"], str(report["cash_before"]),
         str(report["cash"]), str(len(transfers))),
    ]
    for transfer in transfers:
        row = transfer["guest_row"]
        if row is not None and (row["guid"], row["class_path"]) != (
                transfer["guid"] if transfer["direction"] == "receive" else transfer["source_guid"],
                transfer["class_path"]):
            raise ValueError("Invalid native NPC barter guest row identity")
        rows.append(("moved", transfer["direction"], transfer["source_guid"], transfer["guid"], transfer["class_path"],
                     str(transfer["quantity"]), str(transfer["source_units"]), str(transfer["source_ammo"]),
                     "-" if row is None else row["text"]))
    body = _body(rows)
    host._exchange(rows, (operation, confirmation.stock_id, confirmation.give, confirmation.receive, confirmation.cash))
    return body


def _character(value):
    if isinstance(value, str) and len(value) in (32, 36):
        with contextlib.suppress(ValueError):
            return uuid.UUID(value).hex
    return None


def _local_menu(client, row):
    if (not isinstance(row, ScreenState) or row.state not in {"opening", "ready", "confirming"}
            or client.bridge.local_bridge is None or client.stock_interaction_scope() != row.screen.visit_key):
        return None
    save = client.last_game.get("save_scope")
    character = _character(client.invite.get("character_id"))
    if isinstance(save, str) and party.REQUEST_ID.fullmatch(save) and character:
        return Menu(row.screen, save, character)
    return None


async def _proof(client, command, menu, operation, target):
    budget = _CATALOG_REQUEST_SECONDS if command == host.CATALOG else _EXCHANGE_REQUEST_SECONDS
    async with asyncio.timeout(budget):
        response = await client.gameplay_action(command, operation, target, screen=menu.screen.opened)
    result = await host.read_response(client, command, target, operation, response)
    report = result[host.RESULT]
    screen = menu.screen
    # Unreal allocates the replicated pawn's object name independently on each process.
    if ((report.get("map"), _character(report.get("character"))) != (screen.area, menu.character)
            or not stock.pawn_in_map(report.get("pawn"), screen.area)):
        raise host.BarterReplyError("The NPC barter proof belonged to another character or map")
    return report


def _still_current(client, menu, state):
    row = client.last_game.get(SESSION)
    return _local_menu(client, row) == menu and row.state == state


def _same_owner(client, menu):
    return (client.last_game.get("save_scope") == menu.save
            and _character(client.invite.get("character_id")) == menu.character)


def _same_visit(client, menu):
    return client.stock_interaction_scope() == menu.screen.visit_key and _same_owner(client, menu)


def _waiting_for_link(client, menu):
    if client.stock_interaction_scope() is not None or not _same_owner(client, menu):
        return False
    local = client.native_bound_visit_scope()
    screen = menu.screen
    return (local is not None and local[1:] == (screen.session, screen.visit, screen.pawn)
            and client.last_game.get("map") == screen.area)


def _opening(client, menu):
    return (_still_current(client, menu, "opening")
            or client.last_game.get(SESSION) == ScreenState(menu.screen, "opening")
            and _waiting_for_link(client, menu))


async def _project(client, action, menu, *arguments, body=None):
    options = {} if body is None else {"catalog_body": body}
    return await client.bridge.command(action, *menu.bridge_fields, *arguments,
                                       timeout=1.5, update_status=False, **options)


class GuestBarter:
    """Schedule at most one scoped network and menu job for the stock screen."""

    def __init__(self):
        self.menu = None
        self.task = None
        self.exchange = None
        self.exchange_submitted = False
        self.stock_id = None
        self.open_attempted = False
        self.confirmation = None
        self.handled = 0
        self.wallet_after = 0.0
        self.settling = False
        self.retired = None

    async def _cancel_task(self):
        if self.task is not None:
            self.task.cancel()
            with contextlib.suppress(asyncio.CancelledError):
                await self.task
            self.task = None
        self.exchange = None
        self.exchange_submitted = False

    async def close(self):
        await self._cancel_task()
        self.__init__()

    def pending_window(self, scope):
        if self.exchange_submitted and self.mutation_pending(scope):
            return native_trade_screen.Window(scope, "barter", self.exchange.screen.opened, self.exchange.save)
        return None

    def mutation_pending(self, scope):
        return self.exchange is not None and self.exchange.screen.visit_key == scope and not self.task.done()

    async def flush_mutation(self, scope):
        if self.mutation_pending(scope):
            # Stock Save and Quit shares the guest loop. Let it return if the
            # exact trade is still pending, leaving recovery in the background.
            try:
                async with asyncio.timeout(_SAVE_WAIT_SECONDS):
                    await asyncio.shield(self.task)
            except TimeoutError as error:
                raise party.RuleError("native_session_leave_action_pending") from error

    async def sync(self, client, active, events=()):
        row = client.last_game.get(SESSION)
        menu = _local_menu(client, row) if active else None
        observed = menu or self.menu
        closed = observed is not None and any(event == ScreenState(observed.screen, "close") for event in events)
        if (menu is None and self.menu is not None and _waiting_for_link(client, self.menu)
                and (not closed or self.exchange_submitted)):
            return
        if menu is not None and self.retired == menu:
            return
        if self.exchange is not None and _same_visit(client, self.exchange):
            if (not self.task.done() and (self.exchange_submitted
                    or not closed and menu == self.exchange and row.state == "confirming")):
                return
            await self._cancel_task()
        if menu != self.menu or closed:
            wallet_after = self.wallet_after if self.menu is not None and _same_visit(client, self.menu) else 0.0
            await self.close()
            self.wallet_after = wallet_after
            self.menu = None if closed else menu
            if closed:
                self.retired = observed
        if self.menu is None:
            return
        for event in events:
            if (isinstance(event, Confirmation) and event.screen == menu.screen and event.sequence > self.handled
                    and (self.confirmation is None or event.sequence > self.confirmation.sequence)):
                self.confirmation = event
        if self.task is not None:
            if not self.task.done():
                return
            await self.task
            self.task = None
        if row.state == "opening" and self.settling:
            self._repaint()
        if row.state == "opening" and not self.open_attempted:
            self.open_attempted = True
            self.task = asyncio.create_task(self._run(client, self._open, menu))
        elif (row.state == "confirming" and self.confirmation is not None
                and self.confirmation.stock_id == self.stock_id and self.confirmation.sequence > self.handled):
            self.handled = self.confirmation.sequence
            self.exchange = menu
            self.task = asyncio.create_task(self._run(client, self._exchange, menu, self.confirmation))

    def _repaint(self):
        self.stock_id = None
        self.open_attempted = False
        self.settling = False

    async def _run(self, client, work, menu, *arguments):
        try:
            async with asyncio.timeout(_EXCHANGE_RECOVERY_SECONDS if arguments else None):
                await work(client, menu, *arguments)
        except (OSError, RuntimeError, ValueError, KeyError, TypeError) as error:
            with contextlib.suppress(OSError):
                client.control.event("native_resident_guest_barter_deferred", owner=menu.screen.owner,
                                     opened=menu.screen.opened, reason=str(error) or "barter_view_timed_out")

    async def _open(self, client, menu):
        screen = menu.screen
        catalog = None
        busy_rechecked = False
        while _opening(client, menu):
            if not _same_visit(client, menu):
                # A local catalogue can outlive the reservation during a link outage.
                catalog = None
                busy_rechecked = False
                await asyncio.sleep(.15)
                continue
            if catalog is None:
                try:
                    # Keep an operation's pages together, but recheck the live reservation on each new read.
                    report = await _proof(client, host.CATALOG, menu, uuid.uuid4().hex, screen.target)
                except (OSError, RuntimeError, ValueError) as error:
                    if str(error) == stock.HOST_TRADING:
                        if not busy_rechecked:
                            busy_rechecked = True
                            await asyncio.sleep(native_trade_screen.HANDOFF_RECHECK_SECONDS)
                            continue
                        await self._close_busy_menu(client, menu)
                        return
                    if str(error).startswith("barter_refused_"):
                        raise
                    await asyncio.sleep(.3)
                    continue
                catalog = report, _catalog_body(report), time.monotonic()
                busy_rechecked = False
            report, body, fetched = catalog
            if not _still_current(client, menu, "opening"):
                catalog = None
                continue
            now = time.monotonic()
            wallet = client.gameplay.get("shared_wallet")
            fresh = client.gameplay_seen >= self.wallet_after and now - client.gameplay_seen < 3
            if fresh and type(wallet) is int and wallet == report["cash"]:
                self.stock_id = report["stock_id"]
                try:
                    reply = await _project(client, PAINT, menu, body=body)
                except (OSError, RuntimeError, ValueError):
                    await asyncio.sleep(.2)
                    continue
                if reply["status"] == "accepted" or reply["reason"] == "barter_view_stock_already_rendered":
                    return
                if reply["reason"] != "barter_view_waiting_for_wallet":
                    raise host.BarterReplyError(reply["reason"])
            elif fresh and now - fetched >= .75:
                # Another trade may have changed the shared wallet while this catalog was in flight.
                catalog = None
            await asyncio.sleep(.15)

    async def _close_busy_menu(self, client, menu):
        while _opening(client, menu):
            if not _same_visit(client, menu):
                await asyncio.sleep(.15)
                continue
            try:
                reply = await _project(client, BUSY, menu, "-")
            except (OSError, RuntimeError, ValueError):
                await asyncio.sleep(.25)
                continue
            if reply["status"] == "accepted" or reply["reason"] == "barter_view_refusal_close_pending":
                return
            raise host.BarterReplyError(reply["reason"])

    async def _exchange(self, client, menu, confirmation):
        operation = menu.operation("exchange", confirmation.sequence)
        target = "@".join((menu.screen.target, confirmation.stock_id, confirmation.give,
                           confirmation.receive, confirmation.cash))
        offered = stock.selection(confirmation.give)
        body = None
        refusal = None
        while _same_visit(client, menu) or _waiting_for_link(client, menu):
            if not _same_visit(client, menu):
                await asyncio.sleep(.25)
                continue
            if body is None and refusal is None:
                first_submit = not self.exchange_submitted
                if first_submit:
                    if not _still_current(client, menu, "confirming"):
                        return
                    if offered and native_resident_combat.pending_item_combat(client, offered, removing=True):
                        await asyncio.sleep(.05)
                        continue
                    # The combat callback and the menu poll run independently.
                    # Read the latest native screen before the first send.
                    frame = client.bridge.snapshot()
                    if frame is None:
                        await asyncio.sleep(.05)
                        continue
                    if (frame.get(SESSION) != ScreenState(menu.screen, "confirming")
                            or frame.get(CONFIRM_ROW) != confirmation):
                        return
                    self.exchange_submitted = True
                try:
                    report = await _proof(client, host.EXCHANGE, menu, operation, target)
                except (OSError, RuntimeError, ValueError) as error:
                    code = str(error)
                    if first_submit and isinstance(error, RuntimeError) and code == "game_connection_unavailable":
                        # The guest rejected the request before calling the transport.
                        self.exchange_submitted = False
                    if (isinstance(error, ValueError) and _BUSINESS_REFUSAL.fullmatch(code)
                            and code != "barter_refused_operation_conflict"):
                        refusal = code
                    else:
                        await asyncio.sleep(.35)
                        continue
                else:
                    body = _exchange_body(report, confirmation, operation)
                    self.wallet_after = time.monotonic()

            showing = _still_current(client, menu, "confirming")
            if not _same_visit(client, menu):
                continue
            if refusal is not None and not showing:
                return
            fields = (str(confirmation.sequence),)
            try:
                if refusal is None:
                    self.settling = True
                    reply = await _project(client, SETTLE, menu, *fields, confirmation.stock_id, body=body)
                else:
                    action = BUSY if refusal == stock.HOST_TRADING else REFUSE
                    reply = await _project(client, action, menu, *fields)
            except (OSError, RuntimeError, ValueError):
                if refusal is None and _still_current(client, menu, "opening"):
                    return
                await asyncio.sleep(.25)
                continue
            if reply["status"] == "accepted":
                if refusal is None:
                    self._repaint()
                return
            if reply["reason"] == "barter_view_refusal_close_pending" and refusal is not None:
                return
            if refusal is None and reply["reason"] == "barter_view_exchange_scope_unavailable":
                await asyncio.sleep(.25)
                continue
            raise host.BarterReplyError(reply["reason"])

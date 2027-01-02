"""Keep the guest merchant screen tied to current, authenticated stock quotes."""

import asyncio
import contextlib
import math
import re
import time
import uuid

from . import native_inventory, native_menu_transaction, native_resident_combat, native_trade_screen, party
from .content_paths import item_class_name
from .local_bridge import LocalCommandNotSubmitted, LocalCommandReplyUnavailable
from .native_finite_shop import (
    CASTAWAY_ACTOR, HOST_TRADING, MAX_PRICE, PENDING, STOCK_REVISION, TRADE_REPORTS, merchant_in_map, parse_purchased_row,
    stock_merchant, valid_stock_revision,
)
from .native_gold import valid_guid


MAX_OFFERS = 128
RENDER_STOCK = "native-shop-view-render-stock"
REFRESH_STOCK = "native-shop-view-refresh-stock"
UNAVAILABLE = "native-shop-view-unavailable"
FINISH_UNLOAD = "native-shop-view-finish-unload"
PROJECT_ITEM = "native-resident-shop-item-project"
ITEM_REPLY = "native-resident-shop-item-reply"
COMPACT_ACTIONS = (RENDER_STOCK, REFRESH_STOCK, UNAVAILABLE, FINISH_UNLOAD)
REPLY = "native-shop-view-reply"
CATALOG_BODY_MAX_BYTES = 90_000
CATALOG_HEADER_MAX_BYTES = 1_024
STOCK_RECHECK_INTERVAL = 4
_SAVE_WAIT_SECONDS = 2
WAITING = {"open": "pending", "buy": "buying", "sell": "selling", "unload": "unloading"}
_CARD = re.compile(r"stock:(shelf|limited|buyback|backpack):([0-9A-F]{32})\Z")
_QUANTITY_CARD = re.compile(r"stock-(open|cancel|amount):(shelf|limited|buyback):([0-9A-F]{32})(?::([1-9][0-9]{0,9}))?\Z")
_UNLOAD_CARD = re.compile(r"stock-unload:([0-9A-F]{32})\Z")
_BRIDGE_BUSY = "finite_shop_refused_bridge_busy"
_BRIDGE_RETRY_SECONDS = .1
# Only pre-debit refusals and verified rollbacks can return to browsing.
# An unverified mutation or a lost trader binding still retires the window.
_REFRESH_AFTER_REFUSAL = {
    _BRIDGE_BUSY,
    "native_finite_shop_quote_changed", "native_finite_shop_item_unavailable", "insufficient_funds",
    "insufficient_merchant_funds", "finite_shop_refused_shop_quote_changed",
    "finite_shop_refused_shop_funds_unavailable", "finite_shop_refused_shop_offer_no_longer_available",
    "finite_shop_refused_shop_guest_backpack_unavailable", "finite_shop_refused_shop_inventory_guid_conflict",
    "finite_shop_refused_shop_purchase_row_unavailable", "finite_shop_refused_shop_shelf_transfer_guid_unavailable",
    "finite_shop_refused_shop_purchase_reputation_unqualified", "finite_shop_refused_shop_skinflint_effect_unavailable",
    "finite_shop_refused_shop_commit_readback_failed_rolled_back",
    "finite_shop_refused_shop_sale_stock_item_requires_special_handling",
    "finite_shop_refused_shop_sale_quote_changed", "finite_shop_refused_shop_sale_merchant_funds_unavailable",
    "finite_shop_refused_shop_sale_readback_failed_rolled_back",
    "native_scientist_purchase_profile_unavailable", "finite_shop_refused_shop_scientist_purchase_profile_unavailable",
    "native_finite_shop_invalid_quantity", "finite_shop_refused_shop_quantity_unavailable",
    "finite_shop_refused_shop_quantity_row_unverified", "finite_shop_refused_shop_quantity_remainder_unverified",
}


def valid_fixture(target):
    if not isinstance(target, str):
        return False
    match = _CARD.fullmatch(target)
    quantity = _QUANTITY_CARD.fullmatch(target)
    unload = _UNLOAD_CARD.fullmatch(target)
    return (target in {"open", "back"}
            or match is not None and valid_guid(match[2])
            or unload is not None and valid_guid(unload[1])
            or quantity is not None and valid_guid(quantity[3])
            and ((quantity[1] == "amount") == (quantity[4] is not None))
            and (quantity[4] is None or int(quantity[4]) <= MAX_PRICE))


def decimal(value, maximum):
    return (int(value) if isinstance(value, str) and value.isascii() and value.isdigit()
            and len(value) <= 10 and int(value) <= maximum else None)


def parse_stock_row(row):
    state, sequence, area, pawn, actor, wallet, total, visible, selection, guid, price = row[1:12]
    unloading = state == "unloading"
    view = dict(state=state, sequence=int(sequence), map=area, pawn=pawn, actor=actor,
                wallet=None if wallet == "-" else int(wallet), total=int(total), visible=int(visible),
                selection=int(selection), guid=None if guid == "-" else guid,
                price=None if unloading or price == "-" else int(price))
    if unloading:
        selected = native_inventory.take_ammo_target(f"{guid}|{price}")
        if selected is None:
            raise ValueError("Invalid merchant backpack Take Ammo status")
        view["rounds"] = selected[1]
    if len(row) == 13:
        if row[12] not in {"stock", "list"}:
            raise ValueError("Invalid merchant screen type")
        view["stock"] = row[12] == "stock"
    return view


def parse_request_row(row):
    _, sequence, area, pawn, actor, pending, rendered = row
    return dict(sequence=int(sequence), map=area, pawn=pawn, actor=actor,
                pending_event=int(pending), render_event=int(rendered))


def parse_item_reply(raw, fields):
    row = raw[:-1].split("\t") if raw.endswith("\n") and len(raw) <= 2048 else []
    identity = (ITEM_REPLY, "1", fields[0], *fields[2:9])
    if len(row) != 12 or tuple(row[:10]) != identity:
        raise LocalCommandReplyUnavailable("The stock merchant item receipt did not match the visit and item")
    if row[10:] != ["accepted", "-"]:
        raise RuntimeError(row[11] or "The native stock merchant item update failed")
    return {"guid": fields[8]}


def parse_resident_reply(raw, fields):
    rows = [line.split("\t") for line in raw[:-1].split("\n")] if raw.endswith("\n") and len(raw) <= 4096 else []
    if not rows or len(rows[0]) != 7 or rows[0][:4] != [REPLY, "1", fields[0], "connected"]:
        raise RuntimeError("The native shop UI receipt did not match the command")
    _, _, _, _, area, accepted, message = rows[0]
    if accepted != "accepted":
        raise RuntimeError(message or "The native shop UI command failed")
    expected_area = fields[3] if fields[1] == REFRESH_STOCK else fields[4]
    response = {REPLY: True, "map": area, "ack": {"message": message}}
    if expected_area != area:
        raise RuntimeError("The native shop UI receipt belonged to another map")
    if fields[1] == UNAVAILABLE and len(rows) == 1:
        return response
    if len(rows) != 3 or len(rows[1]) != 13 or rows[1][0] != "native-shop-view" or (
            len(rows[2]) != 7 or rows[2][0] != "native-shop-view-request"):
        raise RuntimeError("The native shop UI receipt omitted the current stock screen")
    try:
        view, pending = parse_stock_row(rows[1]), parse_request_row(rows[2])
        identity = (int(fields[2]), area, view["pawn"], view["actor"])
        if (any(tuple(row.get(key) for key in ("sequence", "map", "pawn", "actor")) != identity for row in (view, pending))
                or not stock_merchant(area, view["actor"]) or not view.get("stock")
                or fields[1] == RENDER_STOCK and (view["actor"], pending["render_event"]) != (fields[5], int(fields[3]))):
            raise ValueError("Stock shop UI scope mismatch")
    except ValueError as error:
        raise RuntimeError("The native shop UI receipt could not verify the screen") from error
    return {**response, "native_shop_view": view, "native_shop_view_request": pending}


def adopt_menu_reply(client, snapshot):
    if snapshot.get(REPLY):
        if client.last_game.get("map") == snapshot["map"]:
            client.last_game = {**client.last_game, **{name: snapshot[name]
                                for name in ("native_shop_view", "native_shop_view_request") if name in snapshot}}
    else:
        client.last_game = snapshot


class ShopView:
    def __init__(self):
        self.task = None
        self.loading_screen = None
        self.settling_window = None
        self.pending = None
        self.rendered = None
        self.refresh_after = 0.0
        self.stock_catalog = None
        self.stock_poll = None
        self.stock_poll_after = 0.0
        self.stock_revision = None
        self.stock_refresh_needed = False

    def _clear_stock_poll(self):
        if self.stock_poll is not None:
            self.stock_poll.cancel()
            self.stock_poll = None
        self.stock_catalog = None
        self.stock_revision = None
        self.stock_refresh_needed = False

    async def _poll_stock(self, client, catalog):
        scope = catalog[0]
        with contextlib.suppress(KeyError, TypeError, ValueError, OSError, RuntimeError):
            listing = await self._listing(client, scope, uuid.uuid4().hex)
            return (scope, listing["wallet_after"], listing["offers"]), listing.get("stock_revision")

    async def _sync_stock(self, client, epoch, game, now):
        catalog = self.stock_catalog
        save = client.last_game.get("save_scope")
        if (not catalog or not game.get("stock") or game.get("state") != "ready"
                or catalog[0] != (*epoch, *(game.get(key) for key in ("sequence", "map", "pawn", "actor")), save)):
            self._clear_stock_poll()
            return
        if self.stock_poll and self.stock_poll.done():
            result = self.stock_poll.result()
            self.stock_poll = None
            if result is not None:
                polled, revision = result
                if polled[0] == catalog[0]:
                    if polled != catalog:
                        self.stock_refresh_needed = True
                    elif valid_stock_revision(revision):
                        self.stock_revision = revision
        current = client.gameplay.get(STOCK_REVISION)
        current = current if isinstance(current, dict) else {}
        revisions = current.get("revisions")
        revision = revisions.get(game["actor"]) if isinstance(revisions, dict) else None
        scoped = (current.get("epoch"), current.get("map")) == (epoch[1], game["map"])
        revision_available = (scoped and valid_stock_revision(revision) and self.stock_revision is not None
                              and revision >= self.stock_revision)
        if revision_available and revision > self.stock_revision:
            self.stock_refresh_needed = True
        wallet = client.gameplay.get("shared_wallet")
        if type(wallet) is int and wallet != game.get("wallet"):
            self.stock_refresh_needed = True
        if self.stock_refresh_needed:
            if now >= self.refresh_after:
                self.refresh_after = now + .75
                resident = getattr(client, "last_game", {}).get("native_resident_guest_status") is True
                with contextlib.suppress(OSError, RuntimeError, ValueError):
                    snapshot = await client.bridge.command(REFRESH_STOCK,
                                                           str(game["sequence"]), game["map"], timeout=2)
                    if not resident or self._screen_current(client, catalog[0]):
                        adopt_menu_reply(client, snapshot)
                        if snapshot.get("ack", {}).get("message") == "stock shop refresh queued":
                            self.stock_refresh_needed = False
        elif not revision_available and self.stock_poll is None and now >= self.stock_poll_after:
            self.stock_poll_after = now + STOCK_RECHECK_INTERVAL
            self.stock_poll = asyncio.create_task(self._poll_stock(client, catalog))

    async def close(self):
        tasks = [task for task in (self.task, self.stock_poll) if task is not None]
        for task in tasks:
            task.cancel()
        if tasks:
            await asyncio.gather(*tasks, return_exceptions=True)
        self.__init__()

    async def poll(self, client, active):
        """Keep one stock screen job active without delaying guest world updates."""
        if self.task is not None:
            task = self.task
            if task.done():
                await task
            elif self.loading_screen is not None and not self._screen_current(client, self.loading_screen):
                task.cancel()
                await asyncio.gather(task, return_exceptions=True)
            else:
                return
            self.task = None
        events = client.bridge.native_shop_view_requests()
        if not active or client.last_game.get("native_resident_guest_status") is not True:
            await self.sync(client, active, events=events)
        elif events or self.pending or self.stock_catalog:
            self.task = asyncio.create_task(self.sync(client, active, events=events))

    def pending_window(self, client, visit):
        window = self.settling_window
        game = client.last_game
        if window is not None and (window.visit, window.save) == (visit, game.get("save_scope")):
            return window
        view = game.get("native_shop_view", {})
        sequence = view.get("sequence")
        if (view.get("stock") and view.get("state") in {"buying", "selling", "unloading"}
                and (view.get("map"), view.get("pawn")) == visit[2:]
                and native_trade_screen.valid_sequence(sequence)):
            return native_trade_screen.Window(visit, "shop", sequence, game.get("save_scope"))
        return None

    def mutation_pending(self, client, visit):
        return self.pending_window(client, visit) is not None

    async def flush_mutation(self, client, visit):
        if self.task is not None and visit and self.mutation_pending(client, visit):
            try:
                async with asyncio.timeout(_SAVE_WAIT_SECONDS):
                    await asyncio.shield(self.task)
            except TimeoutError as error:
                raise party.RuleError("native_session_leave_action_pending") from error

    async def sync(self, client, active, *, events=None):
        if events is None:
            events = client.bridge.native_shop_view_requests()
        epoch = client.host_session, client.zone_epoch
        if not active or client.stopping or not all(epoch):
            self.pending = self.rendered = None
            self._clear_stock_poll()
            return
        now = time.monotonic()
        game = client.last_game
        save = game.get("save_scope")
        binding = (*epoch, save)
        if events:
            self.pending = (binding, now, events[-1])
        if self.pending and (self.pending[0] != binding or now - self.pending[1] > 2):
            self.pending = None
        if not self.pending:
            await self._sync_stock(client, epoch, game.get("native_shop_view", {}), now)
            return
        event, sequence, kind, area, pawn, actor, guid, price = self.pending[2]
        scope = (*epoch, sequence, area, pawn, actor, save)
        if kind == "close":
            self.pending = None
            if self.rendered and self.rendered[0] == scope:
                self.rendered = None
            self._clear_stock_poll()
            return
        view = game.get("native_shop_view", {})
        resident = game.get("native_resident_guest_status") is True
        if (area != game.get("map") or not (stock_merchant if resident else merchant_in_map)(area, actor)
                or not view.get("stock") or pawn != game.get("pawns", {}).get("local", {}).get("name")
                or tuple(view.get(key) for key in ("sequence", "map", "pawn", "actor", "state"))
                != (sequence, area, pawn, actor, WAITING[kind])):
            return
        request = game.get("native_shop_view_request", {})
        if tuple(request.get(key) for key in ("sequence", "map", "pawn", "actor", "pending_event")) != (
                sequence, area, pawn, actor, event):
            return
        self.pending = None
        identifier = f"{epoch[0]}:{epoch[1]}:{pawn}:shop:{sequence}:{event}"
        if resident and save:
            identifier += f":{save}"
        operation = uuid.uuid5(client.bridge.input_namespace, identifier).hex
        try:
            self._validate_selection(kind, scope, guid, price, view)
            if kind == "open" and resident:
                self.loading_screen = scope
            visit = (*epoch, area, pawn)
            if kind != "open":
                self.settling_window = native_trade_screen.Window(visit, "shop", sequence, save)

            def selection_current():
                return (self._screen_current(client, scope)
                        and client.last_game.get("native_shop_view_request", {}).get("pending_event") == event
                        and client.last_game["native_shop_view"].get("state") == WAITING[kind])

            if resident and kind in ("sell", "unload"):
                if not await native_resident_combat.wait_for_item_combat(
                        client, visit, {guid}, removing=kind == "sell",
                        screen_current=selection_current):
                    return
            if kind == "unload":
                await self._settle_unload(client, scope, operation, event, guid, view["rounds"])
                return
            catalog = None
            if kind in {"buy", "sell"}:
                action = f"native-finite-shop-{kind}"
                options = {"merchant": actor} if resident or actor == CASTAWAY_ACTOR else {}
                if resident:
                    options["screen"] = sequence

                def send():
                    return client.gameplay_action(action, operation, f"{guid}@{price}", **options)

                try:
                    if resident:
                        result = await self._resident_request(client, scope, send, selection_current=selection_current)
                    else:
                        result = await send()
                except ValueError as error:
                    if str(error) not in _REFRESH_AFTER_REFUSAL:
                        raise
                    client.control.event("native_shop_view_trade_refused", operation_id=operation, reason=str(error),
                                         map=area, merchant=actor, action=kind, guid=guid, quote=price)
                    if resident and not selection_current():
                        return
                else:
                    if resident:
                        await self._project_transfer(client, scope, kind, guid, result)
                        catalog = self._trade_catalog(client, scope, result.get("native_finite_shop"))
                    client.control.event("native_shop_view_sold" if kind == "sell" else "native_shop_view_purchased",
                                         operation_id=operation, catalog_in_reply=catalog is not None,
                                         **{TRADE_REPORTS[action]: result[TRADE_REPORTS[action]]})
                self.settling_window = None
            await self._render(client, scope, operation, event, catalog=catalog, opening=kind == "open")
        except (KeyError, TypeError, ValueError, OSError, RuntimeError) as error:
            self.rendered = None
            client.control.event("native_shop_view_rejected", operation_id=operation, reason=str(error),
                                 map=area, merchant=actor, action=kind, guid=guid, quote=price)
            if not resident or self._screen_current(client, scope):
                with contextlib.suppress(OSError, RuntimeError, ValueError):
                    reason = ("busy",) if resident and str(error) == HOST_TRADING else ()
                    await client.bridge.command(UNAVAILABLE, str(sequence), str(event), area, *reason, timeout=2)
        finally:
            self.loading_screen = None
            self.settling_window = None

    @staticmethod
    def _screen_current(client, scope):
        session, visit, sequence, area, pawn, actor, save = scope
        game = client.last_game
        view = game.get("native_shop_view", {})
        return ((client.host_session, client.zone_epoch, game.get("map"),
                 game.get("pawns", {}).get("local", {}).get("name"), game.get("save_scope"))
                == (session, visit, area, pawn, save)
                and view.get("stock") and view.get("state") != "closed"
                and tuple(view.get(key) for key in ("sequence", "map", "pawn", "actor"))
                == (sequence, area, pawn, actor))

    def _validate_selection(self, kind, scope, guid, raw, view):
        if kind == "open":
            self.rendered = None
            return
        if not self.rendered or self.rendered[0] != scope:
            raise ValueError("The merchant view has no current rendered quotes")
        if kind == "unload":
            selection = native_inventory.take_ammo_target(f"{guid}|{raw}")
            if (selection is None or guid in self.rendered[1] or view.get("guid") != guid
                    or view.get("rounds") != selection[1]):
                raise ValueError("The merchant Take Ammo action did not match the guest backpack")
            return
        raw_price, slash, raw_quantity = raw.partition("/")
        amount = decimal(raw_price, MAX_PRICE)
        quantity = decimal(raw_quantity, MAX_PRICE) if slash else None
        if slash and (kind not in {"buy", "sell"} or not quantity):
            raise ValueError("The stock merchant selection has no confirmed quantity")
        quotes = self.rendered[1]
        if (amount is None or not valid_guid(guid) or view.get("guid") != guid or view.get("price") != amount
                or kind == "sell" and guid in quotes
                or kind == "buy" and (guid not in quotes or not slash and quotes[guid] != amount)):
            raise ValueError("The stock merchant selection did not match the displayed quote")

    async def _project_transfer(self, client, scope, kind, selected_guid, result):
        _, _, _, area, _, actor, _ = scope
        sale = kind == "sell"
        report = result["native_finite_sale" if sale else "native_finite_purchase"]
        offers = report["offers"]
        if ((report["state"], report["map"], report["actor"]) != ("sold" if sale else "purchased", area, actor)
                or len(offers) != 1):
            raise ValueError("The stock merchant transfer receipt did not match the counter")
        offer = offers[0]
        guid, item_class = offer["guid"], offer["class_path"]
        quantity, ammo = offer["quantity"], offer["ammo"]
        if (report.get("offer_guid", guid) != selected_guid or not valid_guid(guid) or not item_class_name(item_class, 512)
                or type(quantity) is not int or not 0 < quantity <= MAX_PRICE
                or type(ammo) is not int or not -2**31 <= ammo <= MAX_PRICE):
            raise ValueError("The stock merchant transfer receipt did not match the item")
        if sale and (remainder := report.get("inventory_remainder")) is not None:
            row = parse_purchased_row(("", remainder["guid"], remainder["class_path"], remainder["text"]))
            remaining = report.get("remaining_quantity")
            if ((row["guid"], row["class_path"]) != (selected_guid, item_class) or guid == selected_guid
                    or type(remaining) is not int or remaining <= 0 or remaining + quantity > MAX_PRICE):
                raise ValueError("The stock merchant sale did not carry the original stack's remainder")
            await self._project_item(client, scope, "reduce", selected_guid, item_class, quantity,
                                     str(remaining + quantity), row["text"])
            return
        tail = ()
        if not sale:
            row = report["inventory_row"]
            item = parse_purchased_row(("", row["guid"], row["class_path"], row["text"]))
            if (item["guid"], item["class_path"]) != (guid, item_class):
                raise ValueError("The stock merchant purchase did not carry the exact typed item")
            tail = (item["text"],)
        await self._project_item(client, scope, "remove" if sale else "receive",
                                 guid, item_class, quantity, str(ammo), *tail)

    async def _project_item(self, client, scope, kind, guid, item_class, quantity, *details):
        session, visit, _, area, pawn, _, private_save = scope
        expected = (session, visit, area, pawn)

        if not private_save:
            raise ValueError("The stock merchant item belongs to another visit")

        # The host already settled the trade. The native item operations accept the
        # exact resulting row (or confirmed absence), so replay only the local update.
        delay = .05
        while True:
            await native_menu_transaction.wait_for_visit(client, expected, private_save, timeout=None)
            try:
                await client.bridge.command(PROJECT_ITEM, session, visit, area, private_save, pawn,
                                            kind, guid, item_class, str(quantity), *details, timeout=3, skip_if_busy=True)
            except (LocalCommandNotSubmitted, LocalCommandReplyUnavailable, TimeoutError):
                await asyncio.sleep(delay)
                delay = min(delay * 2, .4)
            else:
                await native_menu_transaction.wait_for_visit(client, expected, private_save, timeout=None)
                return

    async def _settle_unload(self, client, scope, operation, event, guid, rounds):
        session, visit, _, area, pawn, _, private_save = scope
        expected_scope = (session, visit, area, pawn)
        target = f"{guid}|{rounds}"
        resident = client.last_game.get("native_resident_guest_status") is True
        display_finished = False
        if resident:
            if not private_save:
                raise ValueError("The merchant Take Ammo action belongs to another visit")
            await native_menu_transaction.wait_for_visit(client, expected_scope, private_save)
            local = await client.bridge.command(native_inventory.TAKE_AMMO_LOCAL, session, visit, area, private_save,
                                                pawn, guid, str(rounds), timeout=3)
            await native_menu_transaction.wait_for_visit(client, expected_scope, private_save)
            target = f"{visit}@{target}|{local['new_guid']}|{local['weapon_class']}|{local['class_path']}"
            try:
                await self._finish_unload(client, scope, event, local["new_guid"])
                display_finished = True
            except (OSError, RuntimeError, ValueError) as error:
                client.control.event("native_shop_view_unload_display_unverified", operation_id=operation, reason=str(error))

        def send():
            return client.gameplay_action(native_inventory.TAKE_AMMO, operation, target)

        try:
            if resident:
                result = await native_menu_transaction.request(client, expected_scope, private_save, send)
            else:
                try:
                    result = await send()
                except TimeoutError:
                    if client.stock_interaction_scope() != expected_scope:
                        raise
                    result = await send()
        except ValueError as error:
            result, ammo = None, "-"
            client.control.event("native_shop_view_unload_refused", operation_id=operation, reason=str(error))
        else:
            proof = result.get(native_inventory.TAKE_AMMO_KEY)
            if (not isinstance(proof, dict)
                    or tuple(proof.get(key) for key in ("state", "owner", "map", "source_guid", "quantity_before", "split", "remaining"))
                    != ("unloaded", client.invite["character_id"], area, guid, rounds, rounds, 0)
                    or not valid_guid(ammo := proof.get("new_guid")) or ammo == guid
                    or not native_inventory.valid_take_ammo_result(
                        proof.get("weapon_class"), proof.get("class_path"), rounds, reflected=resident)
                    or resident and any(proof.get(key) != value for key, value in local.items())):
                raise RuntimeError("The host did not verify Take Ammo in the guest backpack")
        if client.stock_interaction_scope() != expected_scope:
            raise ValueError("The merchant Take Ammo action belongs to another visit")
        if resident:
            if result is None:
                await self._project_item(client, scope, "restore-ammo", guid, local["weapon_class"], rounds,
                                         local["new_guid"], local["class_path"])
                if not display_finished:
                    raise RuntimeError("The stock shop needs to reopen after restoring the unloaded rounds")
                self.stock_refresh_needed = True
            else:
                if not display_finished:
                    await self._finish_unload(client, scope, event, ammo)
                client.control.event("native_shop_view_unloaded", operation_id=operation, **result)
            return
        await client.guest_ui.refresh(client)
        if client.stock_interaction_scope() != expected_scope:
            raise ValueError("The merchant Take Ammo action belongs to another visit")
        await self._finish_unload(client, scope, event, ammo)
        if result is not None:
            client.control.event("native_shop_view_unloaded", operation_id=operation, **result)

    async def _finish_unload(self, client, scope, event, ammo):
        _, _, sequence, area, pawn, actor, _ = scope
        resident = client.last_game.get("native_resident_guest_status") is True
        if resident and not self._screen_current(client, scope):
            return
        snapshot = await client.bridge.command(FINISH_UNLOAD, str(sequence), str(event), area, ammo, timeout=3)
        row = snapshot.get("native_shop_view", {})
        if tuple(row.get(key) for key in ("sequence", "map", "pawn", "actor", "state", "stock")) != (
                sequence, area, pawn, actor, "ready", True):
            raise RuntimeError("The merchant backpack could not verify Take Ammo")
        if not resident or self._screen_current(client, scope):
            adopt_menu_reply(client, snapshot)

    async def _resident_request(self, client, scope, send, *, selection_current=None):
        session, epoch, _, area, pawn, _, save = scope
        visit = session, epoch, area, pawn

        def screen_current():
            return selection_current() if selection_current is not None else self._screen_current(client, scope)

        async def request():
            if selection_current is not None:
                # A submitted trade needs its receipt even after the player closes the menu.
                return await native_menu_transaction.request(client, visit, save, send, pending=PENDING, keep_pending=True)
            return await native_menu_transaction.request(client, visit, save, send, screen=screen_current)

        try:
            return await request()
        except ValueError as error:
            if str(error) != _BRIDGE_BUSY:
                raise
            # The host never submitted this command. Give its bridge one more
            # chance, using the same operation and only the original selection.
            await asyncio.sleep(_BRIDGE_RETRY_SECONDS)
            if not screen_current() or client.stock_interaction_scope() != visit:
                raise
            return await request()

    async def _listing(self, client, scope, operation, *, recover=False):
        _, _, sequence, _, _, actor, _ = scope
        resident = getattr(client, "last_game", {}).get("native_resident_guest_status") is True
        options = {"merchant": actor} if resident or actor == CASTAWAY_ACTOR else {}
        if resident:
            options["screen"] = sequence

        def send():
            return client.gameplay_action("native-finite-shop-list", operation, None, **options)

        response = await self._resident_request(client, scope, send) if recover else await send()
        return self._checked_listing(scope, response["native_finite_shop"])

    @staticmethod
    def _checked_listing(scope, listing):
        area, actor = scope[3], scope[5]
        total, wallet, offers = listing["count"], listing["wallet_after"], listing["offers"]
        if (type(total) is not int or not 0 <= total <= MAX_OFFERS or type(wallet) is not int
                or not 0 <= wallet <= MAX_PRICE or type(offers) is not list or len(offers) != total
                or (listing.get("map"), listing.get("actor")) != (area, actor)):
            raise ValueError("The host returned an invalid native merchant catalog")
        return listing

    def _trade_catalog(self, client, scope, listing):
        if not isinstance(listing, dict) or not valid_stock_revision(revision := listing.get("stock_revision")):
            return None
        _, visit, _, area, _, actor, _ = scope
        current = client.gameplay.get(STOCK_REVISION)
        if isinstance(current, dict) and (current.get("epoch"), current.get("map")) == (visit, area):
            revisions = current.get("revisions")
            observed = revisions.get(actor) if isinstance(revisions, dict) else None
            if valid_stock_revision(observed) and observed > revision:
                return None
        if self.stock_revision is not None and self.stock_revision > revision:
            return None
        try:
            return self._checked_listing(scope, listing)
        except (KeyError, TypeError, ValueError):
            return None

    async def _render(self, client, scope, operation, event, *, catalog=None, opening=False):
        resident = client.last_game.get("native_resident_guest_status") is True
        if resident and not self._screen_current(client, scope):
            return
        listing = catalog
        if listing is None:
            try:
                listing = await self._listing(client, scope, operation, recover=resident)
            except ValueError as error:
                if not (resident and opening and str(error) == HOST_TRADING):
                    raise
                await asyncio.sleep(native_trade_screen.HANDOFF_RECHECK_SECONDS)
                if not self._screen_current(client, scope):
                    return
                # The first refusal can be cached. Recheck the same screen with a new read.
                retry = uuid.uuid5(uuid.UUID(hex=operation), "trade-handoff").hex
                listing = await self._listing(client, scope, retry, recover=True)
        if resident and not self._screen_current(client, scope):
            return
        revision = listing.get("stock_revision")
        if revision is not None and not valid_stock_revision(revision):
            raise ValueError("The host returned an invalid native merchant revision")
        await self._render_stock(client, scope, operation, event, listing["wallet_after"], listing["offers"], revision)

    async def _render_stock(self, client, scope, operation, event, wallet, offers, revision):
        expected_host, expected_visit, sequence, area, pawn, actor, _ = scope
        resident = client.last_game.get("native_resident_guest_status") is True
        lines, quotes = [], {}
        for offer in offers:
            guid, path, source = offer["guid"], offer["class_path"], offer["source"]
            price, value, ammo, weight, protected = (offer[key] for key in ("price", "value", "ammo", "weight", "never_drop"))
            markup = offer.get("markup")
            if (not valid_guid(guid) or guid in quotes or not item_class_name(path, 512)
                    or source not in {"shelf", "limited", "buyback"}
                    or type(price) is not int or not 0 <= price <= MAX_PRICE
                    or type(value) is not int or not 0 <= value <= MAX_PRICE
                    or type(ammo) is not int or not -2**31 <= ammo <= MAX_PRICE or type(protected) is not bool
                    or type(weight) not in {int, float} or not math.isfinite(weight) or not 0 <= weight <= 100000
                    or markup is not None and (type(markup) not in {int, float} or not 0 <= markup < 1e8
                                               or math.ceil(markup * value) != price)):
                raise ValueError("The host returned an invalid native merchant card")
            quotes[guid] = price
            fields = f"{guid}\t{path}\t{source}\t{price}\t{value}\t{ammo}\t{weight}\t{int(protected)}"
            lines.append((fields if markup is None else f"{fields}\t{markup!r}") + "\n")
        if not resident:
            await client.guest_ui.refresh(client)
        if (client.host_session, client.zone_epoch) != (expected_host, expected_visit):
            raise ValueError("The merchant catalog belongs to another visit")
        snapshot = await client.bridge.command(RENDER_STOCK, str(sequence), str(event), area, actor,
                                               str(wallet), str(len(offers)), catalog_body="".join(lines).encode("ascii"),
                                               timeout=5)
        if resident and not self._screen_current(client, scope):
            return
        observed = snapshot.get("native_shop_view", {})
        keys = ("sequence", "map", "pawn", "actor", "state", "visible", "stock", "wallet")
        if tuple(observed.get(key) for key in keys) != (sequence, area, pawn, actor, "ready", len(offers), True, wallet):
            raise RuntimeError("The stock shop screen could not verify the authenticated catalog")
        self.rendered = (scope, quotes)
        self._clear_stock_poll()
        now = time.monotonic()
        self.refresh_after = now + .75
        self.stock_poll_after = now + STOCK_RECHECK_INTERVAL
        self.stock_catalog = (scope, wallet, offers)
        self.stock_revision = revision
        adopt_menu_reply(client, snapshot)
        client.control.event("native_shop_view_rendered", operation_id=operation, sequence=sequence,
                             total=len(offers), offset=0, stock=True)

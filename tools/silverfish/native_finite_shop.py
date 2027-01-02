"""Settle the exact authored finite merchant against the shared stock wallet."""

import asyncio
import contextlib
import math
import re
import time
import uuid
from collections.abc import Awaitable, Callable
from dataclasses import dataclass

from . import native_loot, native_trade_screen, native_wallet, party
from .content_paths import actor_package, item_class_name
from .local_bridge import LocalCommandInvalidPayload, LocalCommandNotSubmitted, LocalCommandReplyUnavailable, command_with_receipt
from .native_map_preflight import valid_campaign_package
from .native_gold import valid_guid
from .native_tape_profiles import BLANK_CLASS
from .travel import OBSERVATORY, SCIENTIST_SHOP, SHOPKEEP


ACTOR = f"Shop_BP_C {OBSERVATORY}.Observitory_P:PersistentLevel.Shop_BP_C_2"
CASTAWAY_ACTOR = f"Shop_BP_C {OBSERVATORY}.Observitory_P:PersistentLevel.Shop_BP_C_3"
SCAV_BAR = "/Game/Classes/Maps/Maps_SafeZones/Shop_ScavBar_P"
BLACK_MARKET = "/Game/Classes/Maps/Maps_SafeZones/Shop_BlackMarket_01"
GUNSMITH = "/Game/Classes/Maps/Maps_SafeZones/Shop_Gunsmith_P"
SMUGGLER = "/Game/Classes/Maps/Maps_SafeZones/Shop_Smuggler_P"
CAMERA = "/Game/Classes/Equipment/Eqp_Camera.Eqp_Camera_C"
MERCHANTS = {
    OBSERVATORY: ACTOR,
    SCAV_BAR: f"Shop_BP_C {SCAV_BAR}.Shop_ScavBar_P:PersistentLevel.Shop_BP_C_2",
    BLACK_MARKET: f"Shop_BP_C {BLACK_MARKET}.Shop_BlackMarket_01:PersistentLevel.Shop_BP_C_1",
    SCIENTIST_SHOP: f"Shop_BP_C {SCIENTIST_SHOP}.Shop_Scientist_01:PersistentLevel.Shop_BP_C_2",
    GUNSMITH: f"Shop_BP_C {GUNSMITH}.Shop_Gunsmith_P:PersistentLevel.Shop_BP_C_1",
    SHOPKEEP: f"Shop_BP_C {SHOPKEEP}.Shop_ShopKeep_P:PersistentLevel.Shop_BP_C_1",
    SMUGGLER: f"Shop_BP_C {SMUGGLER}.Shop_Smuggler_P:PersistentLevel.Shop_BP_C_1",
}
ACTIONS = ("native-finite-shop-list", "native-finite-shop-buy", "native-finite-shop-sale-quote", "native-finite-shop-sell")
TRADE_REPORTS = {
    "native-finite-shop-buy": "native_finite_purchase",
    "native-finite-shop-sell": "native_finite_sale",
}
RECOVER = "native-finite-shop-recover"
PENDING = "native_finite_shop_unconfirmed"
_RECEIPT_UNAVAILABLE = "native_finite_shop_receipt_unavailable"
_REFUSAL = "native_finite_shop_refusal"
COMPACT_ACTIONS = (*ACTIONS, "native-finite-shop-buy-quantity", RECOVER, native_trade_screen.PRESENCE)
REPLY = "native-finite-shop-reply"
PURCHASED_ROW = "native-finite-shop-purchased-row"
REMAINING_ROW = "native-finite-shop-remaining-row"
MAX_PURCHASED_ITEM_BYTES = 8192
MAX_PRICE = (1 << 31) - 1
STOCK_REVISION = "native_finite_shop_stock_revision"
HOST_TRADING = "finite_shop_refused_host_is_trading"
STOCK_SOURCES = frozenset({"shelf", "limited", "buyback"})
_MAX_TRADES_PER_VISIT = 1024


def valid_stock_revision(value) -> bool:
    return type(value) is int and 0 < value < 2**53


def merchant_in_map(area, actor) -> bool:
    return isinstance(actor, str) and (actor == MERCHANTS.get(area) or (area, actor) == (OBSERVATORY, CASTAWAY_ACTOR))


def stock_merchant(area, actor) -> bool:
    # A streamed counter can belong to a sublevel. C++ verifies that the exact placed actor is visible here.
    if not valid_campaign_package(area) or not isinstance(actor, str) or len(actor) > 512:
        return False
    kind, separator, name = actor.partition(" ")
    return bool(separator and re.fullmatch(r"[A-Za-z0-9_-]+_C", kind) and actor_package(name))


def parse_stock_revision(fields, phase, area, *, resident=False) -> dict:
    _, destination, actor, value = fields
    if (phase != "hosting" or destination != area or not (stock_merchant if resident else merchant_in_map)(area, actor)
            or not value.isascii() or not value.isdecimal() or len(value) > 16 or not valid_stock_revision(int(value))):
        raise ValueError("Invalid stock merchant revision")
    return {"map": area, "actor": actor, "revision": int(value)}


def parse_summary(fields: list[str]) -> dict:
    return {"state": fields[1], "map": fields[2], "pawn": fields[3], "actor": fields[4],
            "wallet_before": int(fields[5]), "wallet_after": int(fields[6]),
            "merchant_cash_before": int(fields[7]), "merchant_cash_after": int(fields[8]),
            "count": int(fields[9]), "offers": []}


def parse_item(fields: list[str]) -> dict:
    item = {"guid": fields[1], "class_path": fields[2], "quantity": int(fields[3]),
            "value": int(fields[4]), "price": int(fields[5])}
    source, raw_ammo, raw_weight, never_drop, stacks = fields[6:11]
    ammo, weight = int(raw_ammo), float(raw_weight)
    if ((source not in STOCK_SOURCES and source != "backpack") or not -2**31 <= ammo <= MAX_PRICE
            or not math.isfinite(weight) or not 0 <= weight <= 100000 or never_drop not in {"0", "1"}
            or stacks not in {"0", "1"} or item["quantity"] != (ammo if stacks == "1" else 1)):
        raise ValueError("The merchant returned an invalid stock inventory row")
    item.update(source=source, ammo=ammo, weight=weight, never_drop=never_drop == "1", stackable=stacks == "1")
    if len(fields) == 12:
        markup = float(fields[11])
        if not 0 <= markup < 1e8 or math.ceil(markup * item["value"]) != item["price"]:
            raise ValueError("The merchant returned an invalid stock markup")
        item["markup"] = markup
    return item


def parse_purchased_row(fields: list[str]) -> dict:
    _, guid, class_path, text = fields
    if (not valid_guid(guid) or not item_class_name(class_path, 512)
            or not isinstance(text, str) or not text.startswith("(") or not text.endswith(")")
            or len(text.encode("utf-8")) > MAX_PURCHASED_ITEM_BYTES
            or any(ord(character) < 32 or ord(character) == 127 for character in text)):
        raise ValueError("Invalid native purchased inventory row")
    return {"guid": guid, "class_path": class_path, "text": text}


def parse_resident_reply(raw, fields):
    rows = [line.split("\t") for line in raw[:-1].split("\n")] if raw.endswith("\n") and len(raw) <= 96_000 else []
    if not rows or len(rows[0]) != 7 or rows[0][:4] != [REPLY, "1", fields[0], "hosting"]:
        raise LocalCommandReplyUnavailable("The native merchant receipt did not match its command")
    _, _, _, phase, area, accepted, message = rows[0]
    if accepted == "error" and len(rows) == 1:
        if fields[1] == RECOVER and message == _RECEIPT_UNAVAILABLE:
            raise LocalCommandReplyUnavailable(message)
        raise RuntimeError(message or "The native merchant request was refused")
    if fields[1] == native_trade_screen.PRESENCE:
        if accepted != "accepted" or len(rows) != 1 or area != fields[2]:
            raise LocalCommandReplyUnavailable("The trade window acknowledgement belonged to another visit")
        return {REPLY: True, "map": area}
    recovering = fields[1] == RECOVER
    if recovering:
        fields = (fields[0], *fields[2:])
    if accepted != "accepted" or len(rows) < 2 or len(rows[1]) != 10 or rows[1][0] != "native-finite-shop":
        raise LocalCommandReplyUnavailable("The native merchant receipt omitted the stock report")
    try:
        report = parse_summary(rows[1])
        revisions = {}
        purchased = remainder = current_wallet = None
        if not 0 <= report["count"] <= 128 or not stock_merchant(area, report["actor"]):
            raise ValueError("Invalid merchant catalog identity")
        for row in rows[2:]:
            if row[0] == "native-finite-shop-item" and len(row) in (11, 12):
                report["offers"].append(parse_item(row))
            elif row[0] == PURCHASED_ROW and len(row) == 4 and purchased is None:
                purchased = parse_purchased_row(row)
            elif row[0] == REMAINING_ROW and len(row) == 4 and remainder is None:
                remainder = parse_purchased_row(row)
            elif row[0] == "native-finite-shop-stock-revision" and len(row) == 4:
                rev = parse_stock_revision(row, phase, area, resident=True)
                revisions[rev["actor"]] = rev["revision"]
            elif recovering and row[0] == "wallet" and len(row) == 2 and current_wallet is None:
                current_wallet = int(row[1])
                if str(current_wallet) != row[1] or not native_wallet.MIN_CASH <= current_wallet <= native_wallet.MAX_CASH:
                    raise ValueError("Invalid current merchant wallet")
            else:
                raise ValueError("Unexpected stock merchant row")
        if recovering and current_wallet is None:
            raise ValueError("Missing current merchant wallet")
        if len(report["offers"]) != report["count"] or (report["map"], report["pawn"]) != (area, fields[2]):
            raise ValueError("Invalid merchant catalog scope")
        buying = fields[1] in {"native-finite-shop-buy", "native-finite-shop-buy-quantity"}
        if buying:
            if report["state"] != "purchased" or purchased is None or len(report["offers"]) != 1:
                raise ValueError("Missing native purchased inventory row")
            offer = report["offers"][0]
            if (purchased["guid"], purchased["class_path"]) != (offer["guid"], offer["class_path"]):
                raise ValueError("The purchased inventory row did not match the verified transfer")
            report["inventory_row"] = purchased
        elif purchased is not None:
            raise ValueError("Unexpected native purchased inventory row")
        if remainder is not None:
            if (fields[1] != "native-finite-shop-sell" or report["state"] != "sold"
                    or len(report["offers"]) != 1 or remainder["guid"] != fields[3]):
                raise ValueError("Unexpected native sale remainder")
            report["inventory_remainder"] = remainder
    except ValueError as error:
        raise LocalCommandReplyUnavailable("The native merchant receipt did not verify its stock rows") from error
    result = {"state": phase, "map": area, "native_finite_shop": report, STOCK_REVISION: revisions, REPLY: True}
    if current_wallet is not None:
        result["native_wallet"] = current_wallet
    return result


def matching_report(snapshot: dict, area: str, pawn: str, expected_state: str, *, guest: bool, merchant=None,
                    resident=False) -> dict:
    report = snapshot.get("native_finite_shop", {})
    offers = report.get("offers")
    if (snapshot.get("state") != "hosting" or snapshot.get("map") != area
            or tuple(report.get(key) for key in ("state", "map", "pawn", "actor")) != (
                expected_state, area, pawn, merchant or MERCHANTS[area])
            or type(offers) is not list or report.get("count") != len(offers) or len(offers) > 128
            or any(type(report.get(key)) is not int or not 0 <= report[key] <= MAX_PRICE for key in (
                "wallet_before", "wallet_after", "merchant_cash_before", "merchant_cash_after"))):
        raise RuntimeError("The stock finite merchant did not return the exact authoritative report")
    guids = set()
    blank_seen = False
    sources = {"backpack"} if expected_state in {"sale-quote", "sold"} else STOCK_SOURCES
    for offer in offers:
        guid, path = offer.get("guid"), offer.get("class_path")
        source = offer.get("source")
        if (not valid_guid(guid) or guid in guids or not item_class_name(path, 512) or not 1 <= offer["quantity"] <= MAX_PRICE
                or not 0 <= offer["price"] <= MAX_PRICE or type(offer.get("value")) is not int
                or source not in sources
                or source == "buyback" and offer["price"] != offer["value"]):
            raise RuntimeError("The finite merchant returned an invalid stock offer")
        if not resident and area == SCIENTIST_SHOP and expected_state != "listed":
            item = (path, offer["quantity"], offer["value"])
            if guest and item == (BLANK_CLASS, 1, 30) and offer["price"] <= 75 and not blank_seen:
                blank_seen = True
            elif item != (CAMERA, 1, 125):
                raise RuntimeError("The Scientist Shop did not return an exact qualified stock offer")
        guids.add(guid)
    return report


async def read_trade_catalog(bridge, transfer: dict) -> dict | None:
    """Read optional presentation after the transaction has committed."""
    area, pawn, actor = (transfer[key] for key in ("map", "pawn", "actor"))
    snapshot = await bridge.command(ACTIONS[0], pawn, actor, timeout=.05, update_status=False, skip_if_busy=True)
    listing = matching_report(snapshot, area, pawn, "listed", guest=True, merchant=actor, resident=True)
    revision = snapshot.get(STOCK_REVISION, {}).get(actor)
    if (not snapshot.get(REPLY) or not valid_stock_revision(revision)
            or listing["wallet_before"] != listing["wallet_after"]
            or listing["merchant_cash_before"] != listing["merchant_cash_after"]):
        return None
    return dict(listing, stock_revision=revision)


class TradeHistory:
    """Retain trade outcomes through unrelated activity in the shared receipt queue."""

    def __init__(self):
        self.epoch = None
        self.trades = {}

    def for_epoch(self, epoch):
        # A temporary mismatch in the observed save must not orphan a pending
        # settlement. Map, save, pawn and screen stay in the fingerprint.
        if self.epoch != epoch:
            self.epoch = epoch
            self.trades.clear()
        return self.trades


@dataclass
class PendingTrade:
    visit: tuple[str, str, str]
    request: tuple[str, str, tuple]
    command_id: str
    read: tuple[str, ...]
    finish: Callable[[dict], Awaitable[dict]]
    refuse: Callable[[str], None]
    retry_at: float = 0
    verdict_error: str | None = None

    def current(self, host):
        game = host.last_game
        return (host.pending_shop_trade is self and not (host.stopping or host.transitioning or host.native_checkpoint_unsafe)
                and (host.zone_epoch, game.get("map"), game.get("save_scope"), game.get("state")) == (*self.visit, "hosting"))


async def reconcile(host, bridge):
    pending = host.pending_shop_trade
    if pending is None or pending.retry_at > time.monotonic() or not pending.current(host):
        return
    pending.retry_at = time.monotonic() + 1
    try:
        snapshot = await bridge.command(*pending.read, timeout=.75, command_id=pending.command_id, update_status=False)
    except (OSError, RuntimeError, ValueError) as error:
        if not pending.current(host) or not str(error).startswith("finite_shop_refused_"):
            return
        pending.refuse(str(error))
    else:
        # The host can still collect cash or make a local trade while we wait.
        if not pending.current(host) or type(snapshot.get("native_wallet")) is not int:
            return
        try:
            await pending.finish(snapshot)
        except (RuntimeError, ValueError, KeyError, TypeError) as error:
            reason = str(error)
            if pending.verdict_error != reason:
                pending.verdict_error = reason
                with contextlib.suppress(OSError):
                    host.control.event("native_finite_shop_receipt_unverified", reason=reason, command_id=pending.command_id)
            return
    host.pending_shop_trade = None


async def perform(host, bridge, character: str, action: str, target: str | None, operation_id: str, *,
                  merchant=None, screen=None) -> dict:
    area = host.last_game.get("map")
    resident = getattr(host, "resident_native_host", False) is True
    if (not host.native_zones or not host.native_guest or host.native_profile is None or host.stopping
            or host.transitioning or host.native_checkpoint_unsafe or host.last_game.get("state") != "hosting"
            or not (stock_merchant(area, merchant) if resident and merchant else area in MERCHANTS)
            or time.monotonic() - host.last_seen > 3):
        raise party.RuleError("native_finite_shop_unavailable")
    if not isinstance(operation_id, str) or not party.REQUEST_ID.fullmatch(operation_id):
        raise party.RuleError("invalid_operation_id")
    guest = character != "host"
    if merchant is not None and (not guest or not resident and (area, merchant) != (OBSERVATORY, CASTAWAY_ACTOR)):
        raise party.RuleError("native_finite_shop_merchant_unavailable")
    if screen is not None and (not resident or not merchant or not native_trade_screen.valid_sequence(screen)):
        raise party.RuleError("finite_shop_refused_trade_scope")
    merchant_args = (merchant,) if merchant is not None else ()
    if screen is not None:
        merchant_args = (*merchant_args, str(screen))
    if not guest and (area != SCIENTIST_SHOP or action not in ACTIONS[:2]):
        raise party.RuleError("native_scientist_host_camera_purchase_only")
    pawn = native_loot._scope(host, character)
    if not pawn or host.party["wipe"] is not None or character in host.party["pending_spawns"]:
        reason = "native_finite_shop_host_unavailable" if character == "host" else "native_finite_shop_guest_unavailable"
        raise party.RuleError(reason)
    downed = host.party["players"][character]["downed"]
    if downed and (screen is None or action not in TRADE_REPORTS):
        raise party.RuleError("downed")
    visit = (host.zone_epoch, area, host.last_game.get("save_scope")) if resident else None

    def require_current_visit():
        if visit is None:
            return
        game = host.last_game
        player = host.party["players"].get(character)
        if (host.stopping or host.transitioning or host.native_checkpoint_unsafe or game.get("state") != "hosting"
                or (host.zone_epoch, game.get("map"), game.get("save_scope")) != visit
                or native_loot._scope(host, character) != pawn or not player or player["downed"]
                or host.party["wipe"] is not None or character in host.party["pending_spawns"]):
            raise party.RuleError("native_finite_shop_scope_changed")

    listing_only = action == "native-finite-shop-list"
    quote_only = action == "native-finite-shop-sale-quote"
    sale = quote_only or action == "native-finite-shop-sell"
    history = None

    def refuse(reason):
        if history is not None:
            history[character, operation_id] = fingerprint, {_REFUSAL: reason}
        return party.RuleError(reason)

    selected_quantity = None
    if not resident and area == SCIENTIST_SHOP and sale:
        raise party.RuleError("native_scientist_camera_purchase_only")
    if listing_only:
        if target is not None:
            raise party.RuleError("invalid_finite_shop_list_target")
    elif quote_only:
        if not valid_guid(target):
            raise party.RuleError("native_finite_shop_requires_guid")
        guid = target
    else:
        if not isinstance(target, str):
            raise party.RuleError("native_finite_shop_requires_guid_and_price")
        guid, separator, raw_quote = target.partition("@")
        raw_price, chosen_amount, raw_quantity = raw_quote.partition("/")
        if (not separator or not valid_guid(guid) or not raw_price.isascii() or not raw_price.isdigit()
                or len(raw_price) > 10 or (price := int(raw_price)) > MAX_PRICE):
            raise party.RuleError("native_finite_shop_requires_guid_and_price")
        fingerprint = [action, guid, price]
        if merchant is not None:
            fingerprint.append(merchant)
        if resident:
            # The window sequence alone can repeat on another pawn or visit.
            fingerprint.extend((screen, *visit, pawn))
        if chosen_amount:
            if (not guest or sale and not resident or not raw_quantity.isascii() or not raw_quantity.isdigit()
                    or len(raw_quantity) > 10 or not 1 <= (selected_quantity := int(raw_quantity)) <= MAX_PRICE):
                raise party.RuleError("native_finite_shop_invalid_quantity")
            fingerprint.append(selected_quantity)
        previous = next(((row["request"], row["result"]) for row in host.party["receipts"].get(character, [])
                         if row["id"] == operation_id), None)
        if resident:
            if getattr(host, "shop_trade_history", None) is None:
                host.shop_trade_history = TradeHistory()
            history = host.shop_trade_history.for_epoch(host.zone_epoch)
            previous = previous or history.get((character, operation_id))
        if previous is not None:
            request, result = previous
            if request != fingerprint:
                raise party.RuleError("operation_id_conflict")
            if refusal := result.get(_REFUSAL):
                raise party.RuleError(refusal)
            return result
        pending = getattr(host, "pending_shop_trade", None)
        if pending and pending.request[:2] == (character, operation_id):
            if pending.request[2] != tuple(fingerprint):
                raise party.RuleError("operation_id_conflict")
            raise party.RuleError(PENDING)
        if downed:
            raise party.RuleError("downed")
        if pending:
            raise party.RuleError(PENDING)
        if history is not None and len(history) >= _MAX_TRADES_PER_VISIT:
            raise party.RuleError("native_finite_shop_operation_capacity")
    if sale:
        preflight = "native-finite-shop-sale-quote"
        arguments = (pawn, guid)
    else:
        preflight = "native-finite-shop-list"
        arguments = (pawn,)
    try:
        snapshot = await bridge.command(preflight, *arguments, *merchant_args, timeout=6)
    except LocalCommandNotSubmitted as error:
        raise party.RuleError("finite_shop_refused_bridge_busy") from error
    except RuntimeError as error:
        if str(error).startswith("finite_shop_refused_"):
            raise refuse(str(error)) from error
        raise
    require_current_visit()
    listing = matching_report(snapshot, area, pawn, "sale-quote" if sale else "listed", guest=guest, merchant=merchant,
                              resident=resident)
    if (listing["wallet_before"] != listing["wallet_after"] or listing["merchant_cash_before"] != listing["merchant_cash_after"]
            or sale and (len(listing["offers"]) != 1 or listing["offers"][0]["guid"] != guid
                         or listing["offers"][0]["price"] != listing["offers"][0]["value"])):
        raise RuntimeError("The stock offer listing changed funds")
    if not snapshot.get(REPLY):
        host.last_game, host.last_seen = snapshot, time.monotonic()
    if listing_only:
        revision = snapshot.get(STOCK_REVISION, {}).get(listing["actor"])
        if valid_stock_revision(revision):
            listing = dict(listing, stock_revision=revision)
        return {"native_finite_shop": listing}
    if quote_only:
        return {"native_finite_sale_quote": listing}
    offer = next((row for row in listing["offers"] if row["guid"] == guid), None)
    if not offer:
        raise refuse("native_finite_shop_item_unavailable")
    if not resident and area == SCIENTIST_SHOP and (offer["class_path"] not in ((CAMERA, BLANK_CLASS) if guest else (CAMERA,))
                                  or offer["source"] == "buyback"
                                  or offer["class_path"] == BLANK_CLASS and offer["source"] != "shelf"):
        raise party.RuleError("native_scientist_purchase_profile_unavailable")
    quantity = offer["quantity"] if selected_quantity is None else selected_quantity
    if selected_quantity is not None and (not offer.get("stackable") or not sale and "markup" not in offer
                                          or offer["source"] != "shelf" and quantity > offer["quantity"]):
        raise refuse("native_finite_shop_invalid_quantity")
    if selected_quantity is None and price != offer["price"]:
        raise refuse("native_finite_shop_quote_changed")
    wallet = listing["wallet_before"]
    merchant_cash = listing["merchant_cash_before"]
    if not sale and wallet < price:
        raise refuse("insufficient_funds")
    if sale and merchant_cash < price:
        raise refuse("insufficient_merchant_funds")
    wallet_change = price if sale else -price
    result_name = "native_finite_sale" if sale else "native_finite_purchase"
    if guest:
        from .native_inventory import retain_guest_save

        try:
            defer_save = await retain_guest_save(host, bridge, character, pawn)
        except LocalCommandNotSubmitted as error:
            raise party.RuleError("finite_shop_refused_bridge_busy") from error
    else:
        defer_save = host.last_game.get("native_guest_save_retention") is True
    require_current_visit()
    if resident and not defer_save:
        raise party.RuleError("native_finite_shop_guest_retention_unavailable")
    if not defer_save:
        await host.checkpoint_native(bridge)

    def record(state, result):
        if history is not None:
            history[character, operation_id] = fingerprint, result
        receipts = state["receipts"].setdefault(character, [])
        receipts.append({"id": operation_id, "request": fingerprint, "result": result})
        del receipts[:-party.RECENT_ACTIONS]

    def verify_trade(snapshot):
        proof = dict(matching_report(snapshot, area, pawn, "sold" if sale else "purchased", guest=guest,
                                     merchant=merchant, resident=resident))
        if resident and not sale and (not snapshot.get(REPLY) or "inventory_row" not in proof):
            raise RuntimeError("The resident purchase omitted the verified inventory row")
        reported = proof["offers"]
        reusable = offer["source"] == "shelf"
        finite_split = selected_quantity is not None and not reusable and quantity < offer["quantity"]
        if "inventory_remainder" in proof and not (sale and finite_split):
            raise RuntimeError("The stock merchant returned an unexpected sale remainder")
        if sale and finite_split:
            if len(reported) != 1 or reported[0]["guid"] == guid:
                raise RuntimeError("The stock merchant sale has no distinct sold portion")
            remainder = proof.get("inventory_remainder")
            if not remainder or (remainder["guid"], remainder["class_path"]) != (guid, offer["class_path"]):
                raise RuntimeError("The stock merchant sale did not return the original stack's remainder")
            proof["offer_guid"] = guid
            reported = [dict(reported[0], guid=guid)]
        elif len(reported) == 1 and (reusable or finite_split):
            stock_guids = {row["guid"] for row in listing["offers"]}
            received_guid = reported[0]["guid"]
            if received_guid in stock_guids:
                raise RuntimeError("The merchant minted a GUID already in stock")
            proof["offer_guid"] = guid
            proof["stock_source"] = "stock_shelf" if reusable else "limited_stock"
            reported = [dict(reported[0], guid=guid)]
        exact_offer = reported == [offer]
        if selected_quantity is not None and len(reported) == 1:
            received = reported[0]
            exact_offer = all(received.get(key) == offer.get(key) for key in
                              ("guid", "class_path", "source", "stackable", "markup")) and (
                                  received["quantity"], received["ammo"], received["price"]) == (quantity, quantity, price)
            if sale:
                exact_offer &= received["value"] == price
            proof["requested_quantity"] = quantity
            if not reusable:
                proof["remaining_quantity"] = offer["quantity"] - quantity
        if (not exact_offer or proof["wallet_before"] != wallet or proof["wallet_after"] != wallet + wallet_change
                or proof["merchant_cash_before"] != merchant_cash or proof["merchant_cash_after"] != merchant_cash - wallet_change):
            raise RuntimeError("The finite merchant did not verify the exact transfer and wallet changes")
        return proof

    async def finish_trade(snapshot, *, proof=None):
        if proof is None:
            proof = verify_trade(snapshot)
        if not snapshot.get(REPLY):
            host.last_game, host.last_seen = snapshot, time.monotonic()
        candidate = party.load_party(host.party)
        balance = snapshot.get("native_wallet", proof["wallet_after"])
        candidate["economy"].update(wallet=balance, native_wallet_active=True)
        if sale:
            candidate["players"][character].get("native_inventory", {}).pop(guid, None)
        result = {result_name: proof}
        record(candidate, result)
        revision = None
        if defer_save:
            if not guest:
                host.pending_host_save = True
        else:
            required = frozenset({character}) if guest else frozenset()
            revision = await host.checkpoint_native(bridge, candidate, require_guest_frames=required)
        host.party = candidate
        game = host.last_game
        if (visit is not None and snapshot.get(REPLY) and game.get("state") == "hosting"
                and (host.zone_epoch, game.get("map"), game.get("save_scope")) == visit):
            # The compact receipt has no new full game frame. Publish the
            # verified shared values to waiting players while keeping the
            # current observation and any newer merchant revisions.
            revisions = dict(game.get(STOCK_REVISION, {}))
            for actor, revision in snapshot.get(STOCK_REVISION, {}).items():
                revisions[actor] = max(revisions.get(actor, 0), revision)
            host.last_game = {**game, "native_wallet": balance, STOCK_REVISION: revisions}
        if sale:
            host.native_pickup.forget_committed_row(character, guid)
        with contextlib.suppress(OSError):
            host.control.event(f"{result_name}_committed", character_id=character, revision=revision,
                               guid=guid, quantity=quantity, wallet=candidate["economy"]["wallet"], price=price)
        return result

    invocation = "native-finite-shop-buy-quantity" if not sale and selected_quantity is not None else action
    arguments = pawn, guid, str(quantity), str(price), str(wallet), *merchant_args
    read = RECOVER, invocation, *arguments
    command_id = uuid.uuid4().hex if resident else None
    host.native_checkpoint_unsafe = True
    try:
        try:
            if resident:
                snapshot = await command_with_receipt(bridge, (invocation, *arguments), read, timeout=7,
                                                      command_id=command_id)
            else:
                snapshot = await bridge.command(invocation, *arguments, timeout=7)
            try:
                game = host.last_game
                if resident and (host.zone_epoch, game.get("map"), game.get("save_scope"), game.get("state")) != (
                        *visit, "hosting"):
                    raise RuntimeError("The native merchant receipt belongs to another save or visit")
                proof = verify_trade(snapshot)
            except (RuntimeError, ValueError, KeyError, TypeError) as error:
                if not resident:
                    raise
                # The native mutation may have committed. Only its original
                # readback can settle it once the reply fails verification.
                raise LocalCommandReplyUnavailable(str(error)) from error
        except (LocalCommandInvalidPayload, LocalCommandNotSubmitted) as error:
            host.native_checkpoint_unsafe = False
            raise party.RuleError("finite_shop_refused_bridge_busy") from error
        except LocalCommandReplyUnavailable as error:
            if not resident or getattr(bridge, "local_bridge", None) is None:
                raise
            host.pending_shop_trade = PendingTrade(
                visit, (character, operation_id, tuple(fingerprint)), command_id, read,
                finish_trade, lambda reason: record(host.party, {_REFUSAL: reason}),
            )
            host.native_checkpoint_unsafe = False
            with contextlib.suppress(OSError):
                host.control.event(PENDING, character_id=character, operation_id=operation_id, reason=str(error))
            raise party.RuleError(PENDING) from error
        except RuntimeError as error:
            if str(error).startswith("finite_shop_refused_"):
                host.native_checkpoint_unsafe = False
                raise refuse(str(error)) from error
            raise
        result = await finish_trade(snapshot, proof=proof)
    except (OSError, RuntimeError, ValueError, asyncio.CancelledError):
        if host.native_checkpoint_unsafe:
            host.stopping = True
        raise
    host.native_checkpoint_unsafe = False
    return result

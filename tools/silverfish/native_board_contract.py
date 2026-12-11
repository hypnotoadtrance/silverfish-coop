"""Apply ordinary contract actions on the host board identified by the player."""

from collections import Counter
from contextlib import suppress
from dataclasses import dataclass
import re
import time
from typing import Callable
import uuid

from .content_paths import TABLE_OBJECT_PATH_LIMIT, item_class_name, quest_id, table_object_path
from . import native_computer_board, native_finite_shop, native_guest_inventory, native_inventory, native_inventory_layout, native_loot, native_rewards, native_shop_view, native_stock_quest_journal, party
from .local_bridge import LocalCommandInvalidPayload, LocalCommandNotSubmitted, LocalCommandReplyUnavailable, command_with_receipt
from .native_gold import valid_guid
from .native_map_preflight import valid_campaign_package
from .native_stock_quest_journal import runtime_source
from .travel import PLAYTEST_MAPS

COMMAND = "native-board-contract"
BROKER_COMMAND = "native-resident-broker-station"
BROKER_OFFER_COMMAND = "native-resident-broker-offer"
DIALOGUE_COMMAND = native_stock_quest_journal.DIALOGUE_TURNIN
KEY = "native_board_contract"
CATALOG = "native-board-contract-catalog"
CATALOG_KEY = "native_board_contract_catalog"
MENU_OPEN = "native-wire-board-stock-open"
MENU_RESULT = "native-wire-board-stock-result"
MENU_KEY = "native_wire_board_stock"
MENU_REPLY = "native-board-menu-reply"
REFUSAL = "stock_board_contract_"
PENDING = "native_board_contract_pending"
NO_RECEIPT = "native_board_contract_receipt_unavailable"
VISIT_ID = re.compile(r"[0-9a-f]{32}")
BOARD_PATH = re.compile(
    r"[A-Za-z0-9_-]+_C (?P<map>/[A-Za-z0-9_/-]+)\.(?P<level>[A-Za-z0-9_-]+)"
    r":PersistentLevel\.[A-Za-z0-9_-]+"
)
STREAM_PREFIX = "stream:"
COMPLETE = -10
MAX_OBJECTIVES = 16
MAX_FOLLOWUPS = 16
MAX_CATALOG_BODY = 64 * 1024
MAX_SETTLEMENT_BODY = 256 * 1024
INVENTORY_TAG = "native-board-inventory"
INVENTORY_KEY = "native_board_inventory"
INVENTORY_PAGE = INVENTORY_TAG + "-page"
INVENTORY_ACK = "native_board_inventory_ack"
MAX_INVENTORY_ROWS = MAX_OBJECTIVES + 8
_INSPECTED_FIELDS = ("step_before", "expected_step", "cash", "xp", "remaining")


def board_map(name):
    match = BOARD_PATH.fullmatch(name) if isinstance(name, str) and len(name) <= 512 else None
    if (match and valid_campaign_package(match["map"]) and match["map"] not in PLAYTEST_MAPS
            and match["map"].rsplit("/", 1)[-1] == match["level"]):
        return match["map"]
    return None


def _streamed_board_package(name):
    if not isinstance(name, str) or len(name) > 512 or not name.startswith(STREAM_PREFIX):
        return None
    match = BOARD_PATH.fullmatch(name.removeprefix(STREAM_PREFIX))
    if match and valid_campaign_package(match["map"]) and match["map"] not in PLAYTEST_MAPS:
        return match["map"]
    return None


def board_matches_map(board, area):
    if not valid_campaign_package(area) or area in PLAYTEST_MAPS:
        return False
    if board_map(board) == area:
        return True
    sublevel = _streamed_board_package(board)
    # The game-thread board checks verify that the named sublevel is visible in this world.
    return sublevel is not None and sublevel != area


def menu_selection(target):
    if not isinstance(target, str) or len(target) > 642:
        raise party.RuleError("native_board_contract_selection_invalid")
    visit, separator, remainder = target.partition("|")
    board, second, quest = remainder.partition("|")
    if (not separator or not second or not VISIT_ID.fullmatch(visit)
            or not (board_map(board) or _streamed_board_package(board)) or not quest_id(quest)):
        raise party.RuleError("native_board_contract_selection_invalid")
    return visit, board, quest


def menu_target(visit, board, quest):
    encoded = f"{visit}|{board}|{quest}"
    menu_selection(encoded)
    return encoded


def require_visit(host, visit):
    if visit is not None and visit != host.zone_epoch:
        raise party.RuleError("native_board_contract_stale_visit")


def parse(fields):
    if not 21 <= len(fields) <= 25:
        raise ValueError("Invalid native board result")
    proof = dict(zip(("verb", "mode", "map", "pawn", "board", "quest", "state"), fields[1:8], strict=True))
    proof.update(zip(("step_before", "step_after", "expected_step"),
                     (None if field == "-" else int(field) for field in fields[8:11]), strict=True))
    proof.update(zip(("cash_before", "cash_after", "xp_before", "xp_after", "cash", "xp"),
                     map(int, fields[11:17]), strict=True))
    proof["guid"], units, remaining, proof["consumed"] = fields[17:21]
    proof["units"] = None if units == "-" else int(units)
    proof["remaining"] = None if remaining == "-" else int(remaining)
    if (not quest_id(proof["quest"]) or proof["verb"] not in {"start", "turnin"}
            or proof["mode"] not in {"inspect", "apply"} or proof["state"] not in {"qualified", "already", "applied"}
            or min(proof["cash"], proof["xp"]) < 0):
        raise ValueError("Unqualified native board result")
    if proof["guid"] == "-":
        if proof["units"] is not None or proof["remaining"] is not None or proof["consumed"] != "-":
            raise ValueError("Unexpected board deposit result")
    elif not _valid_deposit(proof, proof):
        raise ValueError("Unqualified board deposit result")
    proof["additional_deposits"] = []
    extra = fields[21] if len(fields) >= 22 else "-"
    if extra != "-":
        # Two GUIDs, two int32 counts and four separators per additional deposit.
        if len(extra) > (MAX_OBJECTIVES - 1) * 88 or proof["guid"] == "-":
            raise ValueError("Unexpected additional board deposits")
        pending, spent = {proof["guid"]}, {proof["consumed"]}
        for row in extra.split(","):
            guid, count, left, consumed = row.split(":")
            part = {"guid": guid, "units": int(count), "remaining": int(left), "consumed": consumed}
            if (len(proof["additional_deposits"]) >= MAX_OBJECTIVES - 1 or not _valid_deposit(proof, part)
                    or guid in pending or (consumed != "-" and consumed in spent)):
                raise ValueError("Unqualified additional board deposit")
            pending.add(guid)
            spent.add(consumed)
            proof["additional_deposits"].append(part)
    raw_rewards = fields[22] if len(fields) >= 23 else "-"
    rewards = [] if raw_rewards == "-" else raw_rewards.split(",")
    if (len(rewards) > 8 or not all(map(item_class_name, rewards))
            or rewards and (proof["verb"] != "turnin" or proof["state"] == "already")):
        raise ValueError("Invalid stock board reward classes")
    proof["item_rewards"] = rewards
    proof["followups"] = _parse_followups(fields[23] if len(fields) >= 24 else "-", proof)
    if len(fields) == 25:
        if ((proof["verb"], proof["mode"], proof["state"]) != ("turnin", "apply", "applied")
                or not re.fullmatch(r"(?:0|-?[1-9][0-9]{0,9}),(?:0|[1-9][0-9]{0,9})", fields[24])):
            raise ValueError("Invalid board callback reward")
        cash, xp = map(int, fields[24].split(","))
        if (not (cash or xp) or not -2**31 <= cash < 2**31
                or not -2**31 <= proof["cash"] + cash < 2**31 or not 0 <= proof["xp"] + xp < 2**31
                or not all(0 <= proof[key] < 2**31 for key in ("cash_before", "cash_after"))):
            raise ValueError("Invalid board callback reward totals")
        proof["callback_rewards"] = cash, xp
    return proof


def _inventory_row(kind, guid, class_path, ammo, text):
    if (kind not in ("receive", "remove", "reduce") or not valid_guid(guid)
            or not item_class_name(class_path, 512) or type(ammo) is not int or not -1 <= ammo < 2**31
            or kind == "receive" and ammo != 0 or kind == "reduce" and ammo < 2):
        raise ValueError("Invalid stock board inventory operation")
    if kind == "remove":
        if text != "-":
            raise ValueError("An objective removal cannot carry an inventory row")
    else:
        native_finite_shop.parse_purchased_row((INVENTORY_TAG, guid, class_path, text))
    return kind, guid, class_path, ammo, text


def parse_inventory(rows, proof):
    if (not 1 <= len(rows) <= MAX_INVENTORY_ROWS or proof["verb"] != "turnin"
            or proof["mode"] != "apply" or proof["state"] != "applied"):
        raise ValueError("Unexpected stock board inventory operations")
    deposits = {part["guid"]: part for part in (proof, *proof["additional_deposits"]) if part["guid"] != "-"}
    spent = {part["consumed"] for part in deposits.values()}
    remaining_rewards = Counter(proof["item_rewards"])
    seen, operations = set(), []
    for tag, kind, guid, class_path, ammo, text in rows:
        if tag != INVENTORY_TAG or not re.fullmatch(r"-1|0|[1-9][0-9]{0,9}", ammo) or guid in seen:
            raise ValueError("Invalid stock board inventory receipt")
        amount = int(ammo)
        operation = _inventory_row(kind, guid, class_path, 0 if kind == "receive" else amount, text)
        if kind == "receive":
            # Stock can combine multiple authored rewards into one serialized stack.
            copies = 1 if amount == 0 else amount
            if guid in deposits or guid in spent or not 1 <= copies <= remaining_rewards[class_path]:
                raise ValueError("Unexpected stock board item reward")
            remaining_rewards[class_path] -= copies
        else:
            part = deposits.get(guid)
            if not part or operation[3] != part["units"] or (kind == "remove") != (part["remaining"] == 0):
                raise ValueError("The stock board deposit did not match the inventory receipt")
        seen.add(guid)
        operations.append(operation)
    if not deposits.keys() <= seen:
        raise ValueError("Missing stock board objective inventory receipt")
    if any(remaining_rewards.values()):
        raise ValueError("Missing stock board item rewards")
    return operations


class InventoryReceipts:
    """Page the exact native settlement rows without re-reading or saving a backpack."""

    def __init__(self):
        self.epoch = None
        self.by_ticket = {}

    def record(self, epoch, character, area, pawn, operations):
        if self.epoch != epoch:
            self.epoch = epoch
            self.by_ticket.clear()
        ticket = uuid.uuid4().hex
        self.by_ticket[ticket] = ((character, area, pawn), operations)

    def frame(self, host, character, pawn):
        if self.epoch != host.zone_epoch:
            self.by_ticket.clear()
            return None
        area = host.last_game.get("map")
        for ticket, (owner, operations) in self.by_ticket.items():
            if owner == (character, area, pawn):
                return {"ticket": ticket, "count": len(operations), "epoch": self.epoch, "character": character, "map": area}
        return None

    def acknowledge(self, host, character, pawn, ticket):
        if not isinstance(ticket, str) or self.epoch != host.zone_epoch:
            return
        frame = self.frame(host, character, pawn)
        if frame and frame["ticket"] == ticket:
            del self.by_ticket[ticket]

    def page(self, host, guest_id, character, ticket, target):
        if (not isinstance(ticket, str) or not VISIT_ID.fullmatch(ticket) or not isinstance(target, str)
                or not re.fullmatch(r"[0-9a-f]{32}@[0-9a-f]{32}@(0|[1-9][0-9]?)", target)):
            raise ValueError("native_board_inventory_invalid_request")
        session, epoch, index = target.split("@")
        visit = native_guest_inventory.HostSnapshots.visit(host, guest_id, character, session, epoch)
        entry = self.by_ticket.get(ticket)
        if not visit or epoch != self.epoch or not entry or entry[0] != (character, visit.area, visit.pawn):
            raise ValueError("native_board_inventory_scope_unavailable")
        index = int(index)
        if index >= len(entry[1]):
            raise ValueError("native_board_inventory_page_unavailable")
        return {"ticket": ticket, "index": index, "row": list(entry[1][index])}


class GuestInventoryReceipts:
    def __init__(self, client):
        self.client = client
        self.scope = None
        self.progress = None
        self.delivered = set()
        self.next_attempt = 0.

    def _binding(self):
        scope = self.client.stock_interaction_scope()
        save = self.client.last_game.get("save_scope")
        if scope and isinstance(save, str) and VISIT_ID.fullmatch(save):
            return (*scope, save)
        return None

    def _ticket(self, scope):
        frame = self.client.gameplay.get(INVENTORY_KEY)
        if (not isinstance(frame, dict) or not scope
                or (frame.get("epoch"), frame.get("map"), frame.get("character")) !=
                (scope[1], scope[2], self.client.invite.get("character_id"))):
            return None
        ticket, count = frame.get("ticket"), frame.get("count")
        if isinstance(ticket, str) and VISIT_ID.fullmatch(ticket) and type(count) is int and 1 <= count <= MAX_INVENTORY_ROWS:
            return ticket, count
        return None

    def acknowledge(self):
        scope = self._binding()
        if self.scope == scope and (current := self._ticket(scope)) and current[0] in self.delivered:
            return current[0]
        return None

    async def poll(self, active):
        client = self.client
        scope = self._binding() if active else None
        if not scope:
            return
        if self.scope != scope:
            self.scope = scope
            self.progress = None
            self.delivered.clear()
            self.next_attempt = 0.
        current = self._ticket(scope)
        if not current or current[0] in self.delivered:
            return
        if time.monotonic() < self.next_attempt:
            return
        session, visit, area, pawn, save = scope
        ticket, count = current
        index = self.progress[1] if self.progress and self.progress[0] == ticket else 0
        try:
            reply = await client.gameplay_action(INVENTORY_PAGE, ticket, f"{session}@{visit}@{index}")
            page = reply.get(INVENTORY_KEY)
            if (not isinstance(page, dict) or (page.get("ticket"), page.get("index")) != (ticket, index)
                    or not isinstance(page.get("row"), list) or len(page["row"]) != 5):
                raise ValueError("The stock board inventory page did not match the request")
            kind, guid, path, ammo, text = _inventory_row(*page["row"])
            if self._binding() != scope or self._ticket(scope) != current:
                return
            body = () if kind == "remove" else (text,)
            await client.bridge.command(native_shop_view.PROJECT_ITEM, session, visit, area, save, pawn,
                kind, guid, path, "1", str(ammo), *body, timeout=2, update_status=False)
        except (OSError, RuntimeError, ValueError, TimeoutError) as error:
            if self._binding() == scope and self._ticket(scope) == current:
                self.next_attempt = time.monotonic() + 1.
                client.control.event("native_board_inventory_deferred", index=index, reason=str(error))
            return
        if self._binding() != scope or self._ticket(scope) != current:
            return
        if index + 1 == count:
            self.delivered.add(ticket)
            self.progress = None
            client.guest_ui.queue_stock_inventory(client)
        else:
            self.progress = (ticket, index + 1)


def _parse_followups(raw, proof):
    if raw == "-":
        return []
    if (len(raw) > MAX_FOLLOWUPS * (112 + TABLE_OBJECT_PATH_LIMIT) or proof["verb"] != "turnin"
            or proof["state"] == "already"):
        raise ValueError("Unexpected stock board follow-ups")
    records = []
    seen = {proof["quest"].lower()}
    for entry in raw.split(","):
        fields = entry.split(":")
        if len(fields) not in (3, 4):
            raise ValueError("Invalid stock board follow-up")
        quest, step, present = fields[:3]
        template = fields[3] if len(fields) == 4 else None
        number = int(step)
        if (len(records) >= MAX_FOLLOWUPS or not quest_id(quest) or quest.lower() in seen or present not in {"0", "1"}
                or step != str(number) or not -2_147_483_648 <= number <= 2_147_483_647
                or (present == "0" and number < 1)
                or (template is not None and (present != "0" or not table_object_path(template)))):
            raise ValueError("Invalid stock board follow-up")
        record = {"quest_id": quest, "step": number, "present": present == "1"}
        if template is not None:
            record["template"] = template
        records.append(record)
        seen.add(quest.lower())
    return records


def _valid_deposit(proof, part):
    units, remaining, consumed = part["units"], part["remaining"], part["consumed"]
    return (proof["verb"] == "turnin" and valid_guid(part["guid"]) and units is not None
            and -1 <= units <= 2_147_483_647 and remaining in {0, max(0, units - 1)}
            and (consumed == "-" or proof["state"] == "applied" and valid_guid(consumed)))


def parse_catalog(fields):
    if len(fields) != 8:
        raise ValueError("Invalid stock board catalog")

    def entries(raw, size):
        records = [] if raw == "-" else raw.split(",")
        if (not size.isascii() or not size.isdigit() or len(size) > 3 or int(size) > 128
                or len(records) != int(size)):
            raise ValueError("Invalid stock board catalog entries")
        return records

    area, pawn, board, offers_count, ready_count, offers, ready = fields[1:]
    available, templates, displays, fallbacks = [], {}, {}, {}
    for entry in entries(offers, offers_count):
        name, separator, source = entry.partition("|")
        available.append(name)
        if separator:
            if source.startswith("~"):
                displays[name] = source
            else:
                table, marker, preview = source.partition("~")
                templates[name] = table
                if marker:
                    fallbacks[name] = marker + preview
    completed = entries(ready, ready_count)
    catalog_wire(available, completed, templates, displays, fallbacks=fallbacks)
    return {"map": area, "pawn": pawn, "board": board, "offers": available, "turnins": completed,
            **({"templates": templates} if templates else {}), **({"displays": displays} if displays else {}),
            **({"fallbacks": fallbacks} if fallbacks else {})}


def catalog_wire(offers, turnins, templates, displays=None, *, fallbacks=None):
    if displays is None:
        displays = {}
    if fallbacks is None:
        fallbacks = {}
    if (not isinstance(offers, list) or not isinstance(turnins, list)
            or len(offers) > 128 or len(turnins) > 128 or not all(map(quest_id, offers + turnins))
            or not isinstance(templates, dict) or not templates.keys() <= set(offers)
            or not all(map(table_object_path, templates.values()))
            or not isinstance(displays, dict) or not displays.keys() <= set(offers) or templates.keys() & displays.keys()
            or not all(map(runtime_source, displays.values()))
            or not isinstance(fallbacks, dict) or not fallbacks.keys() <= templates.keys()
            or not all(map(runtime_source, fallbacks.values()))):
        raise ValueError("Invalid stock board catalog entries")
    if len({name.lower() for name in offers + turnins}) != len(offers) + len(turnins):
        raise ValueError("A board contract cannot be listed twice or be both offered and ready")
    sources = templates | displays
    return (",".join(f"{name}|{sources[name]}{fallbacks.get(name, '')}" if name in sources else name
                     for name in offers) or "-",
            ",".join(turnins) or "-")


def valid_catalog_body(body):
    return (isinstance(body, bytes) and 3 < len(body) <= MAX_CATALOG_BODY and body.isascii()
            and body.endswith(b"\n") and body.count(b"\t") == 1
            and b"\n" not in body[:-1] and b"\r" not in body and b"\0" not in body)


def scope(host, actor, selected_board):
    player = host.party["players"].get(actor)
    area = host.last_game.get("map")
    board = native_computer_board.BOARDS.get(area) if selected_board is None else selected_board
    if (not area or area not in host.allowed_maps or not board_matches_map(board, area)
            or not host.native_profile or not host.native_zones or not host.native_guest
            or host.transitioning or host.stopping or host.native_checkpoint_unsafe or host.party["wipe"]
            or host.last_game.get("state") != "hosting" or time.monotonic() - host.last_seen > 3
            or not player or player["downed"] or actor in host.party["pending_spawns"]):
        raise party.RuleError("native_board_contract_unavailable")
    pawn = native_loot._scope(host, actor)
    if not pawn:
        raise party.RuleError("native_board_interactor_unavailable")
    return area, pawn, board


def broker_station_discovery(command, verb, mode, quest):
    return (command, verb, mode, quest) == (BROKER_COMMAND, "turnin", "inspect", "-")


async def _command(host, bridge, verb, mode, area, pawn, board, quest, *arguments, command=COMMAND,
                   command_id=None):
    request = command, verb, mode, pawn, board, quest, *arguments
    try:
        if mode == "apply":
            read = command, verb, "recover", pawn, board, quest
            snapshot = await command_with_receipt(bridge, request, read, timeout=5, command_id=command_id)
        else:
            snapshot = await bridge.command(*request, timeout=5)
    except LocalCommandNotSubmitted as error:
        # The game never claimed this command. The stock menu can keep the
        # offer open so the player can retry against the current journal.
        host.native_checkpoint_unsafe = False
        raise party.RuleError("native_board_bridge_busy") from error
    except LocalCommandInvalidPayload as error:
        host.native_checkpoint_unsafe = False
        raise party.RuleError("native_board_contract_payload_invalid") from error
    except RuntimeError as error:
        if str(error).startswith(REFUSAL):
            host.native_checkpoint_unsafe = False
            raise party.RuleError(str(error)) from error
        if mode == "apply" and str(error) == NO_RECEIPT:
            raise LocalCommandReplyUnavailable(NO_RECEIPT) from error
        raise
    try:
        proof = _proof(snapshot, command, verb, mode, area, pawn, board, quest)
    except (RuntimeError, ValueError, KeyError, TypeError) as error:
        if mode != "apply" or getattr(bridge, "local_bridge", None) is None:
            raise
        raise LocalCommandReplyUnavailable(str(error)) from error
    if not snapshot.get(MENU_REPLY):
        host.last_game, host.last_seen = snapshot, time.monotonic()
    elif mode == "apply" and "native_wallet" in snapshot:
        proof = {**proof, "current_wallet": snapshot["native_wallet"]}
    return proof


def _proof(snapshot, command, verb, mode, area, pawn, board, quest):
    proof = snapshot.get(KEY, {})
    if broker_station_discovery(command, verb, mode, quest) and quest_id(proof.get("quest")):
        quest = proof["quest"]
    if (snapshot.get("state"), snapshot.get("map"), *(proof.get(key) for key in
            ("verb", "mode", "map", "pawn", "board", "quest"))) != ("hosting", area, verb, mode, area, pawn, board, quest):
        raise RuntimeError("The stock board receipt did not identify the current actor and board")
    return proof


def _current_scope(host):
    game = host.last_game
    return host.control.generation, host.zone_epoch, game.get("map"), game.get("save_scope"), game.get("state")


@dataclass
class PendingContract:
    scope: tuple
    command_id: str
    read: tuple[str, ...]
    finish: Callable[[dict, int | None], dict]
    refuse: Callable[[str], dict]
    retry_at: float = 0.
    last_error: str | None = None

    def current(self, host):
        return (host.pending_board_contract is self and not (host.stopping or host.transitioning or host.native_checkpoint_unsafe)
                and _current_scope(host) == self.scope)


async def reconcile(host, bridge):
    pending = host.pending_board_contract
    if pending is None or pending.retry_at > time.monotonic() or not pending.current(host):
        return
    pending.retry_at = time.monotonic() + 1.
    command, verb, _, pawn, board, quest = pending.read
    try:
        snapshot = await bridge.command(*pending.read, timeout=.75, command_id=pending.command_id, update_status=False)
    except (OSError, RuntimeError, ValueError) as error:
        if not pending.current(host) or not str(error).startswith(REFUSAL):
            return
        pending.refuse(str(error))
    else:
        if not pending.current(host):
            return
        try:
            proof = _proof(snapshot, command, verb, "apply", pending.scope[2], pawn, board, quest)
            wallet = snapshot.get("native_wallet")
            if type(wallet) is not int or not 0 <= wallet < 2**31:
                raise RuntimeError("The recovered stock board receipt did not report the current wallet")
            pending.finish(proof, wallet)
        except (RuntimeError, ValueError, KeyError) as error:
            if pending.last_error != str(error):
                pending.last_error = str(error)
                with suppress(OSError):
                    host.control.event("native_board_contract_receipt_unverified", quest_id=quest, reason=str(error))
            return
    host.pending_board_contract = None


def _receipt(actor, before, result):
    step = before["expected_step"]
    if (result["state"], result["step_after"]) != ("applied", step):
        raise RuntimeError("The stock board action did not reach the qualified quest step")
    for key in (*_INSPECTED_FIELDS, "guid", "units"):
        if result[key] != before[key]:
            raise RuntimeError("The stock board action differs from its inspected recipe")
    if _additional_inspection(result) != _additional_inspection(before):
        raise RuntimeError("The stock board action differs from its inspected deposits")
    if result["item_rewards"] != before["item_rewards"]:
        raise RuntimeError("The stock board action differs from its inspected item rewards")
    if result.get("followups", []) != before.get("followups", []):
        raise RuntimeError("The stock board action differs from its inspected follow-ups")
    bonus_cash, bonus_xp = result.get("callback_rewards", (0, 0))
    cash, xp = result["cash"] + bonus_cash, result["xp"] + bonus_xp
    # Use the apply-time balances to verify both the inspected payout and the authored bonus.
    if (result["cash_after"] - result["cash_before"], result["xp_after"] - result["xp_before"]) != (cash, xp):
        raise RuntimeError("The stock board action did not reconcile cash and XP")
    record = {"quest_id": result["quest"], "step": step, "actor": actor}
    if step == COMPLETE:
        record.update(cash=cash, xp=xp, wallet=result["cash_after"])
        if result["item_rewards"]:
            record.update(item_rewards=result["item_rewards"], item_reward_owner=actor)
        if followups := result.get("followups"):
            record["followups"] = followups
        if result["guid"] != "-":
            deposits = [_deposit_receipt(actor, part) for part in (result, *result["additional_deposits"])]
            record.update(deposits[0])
            if len(deposits) > 1:
                record["objective_deposits"] = deposits
    return record


def _deposit_receipt(actor, part):
    guid, left, consumed = part["guid"], part["remaining"], part["consumed"]
    if ((left == 0 and consumed != guid)
            or (left > 0 and actor == "host" and consumed != "-")
            or (left > 0 and actor != "host" and consumed in {"-", guid})):
        raise RuntimeError("The stock board action reported the wrong consumed or remaining item")
    record = dict(objective_guid=guid, objective_owner=actor, objective_units_before=left + 1,
                  objective_units_consumed=1, objective_units_remaining=left)
    if consumed != "-":
        record["consumed_guid"] = consumed
    return record


def _additional_inspection(proof):
    return ",".join(f"{part['guid']}:{part['units']}:{part['remaining']}" for part in proof["additional_deposits"])


def apply_arguments(proof):
    def encode(value):
        return "-" if value is None else str(value)

    inspected = "|".join(encode(proof[key]) for key in _INSPECTED_FIELDS)
    additional = _additional_inspection(proof)
    if additional:
        inspected = f"{inspected}|{additional}"
    if followups := proof.get("followups"):
        entries = ",".join(f"{row['quest_id']}:{row['step']}:{int(row['present'])}" +
                           (f":{row['template']}" if "template" in row else "") for row in followups)
        inspected = f"{inspected}|followups={entries}"
    fields = (proof["guid"], encode(proof["units"]), inspected)
    return (*fields, ",".join(proof["item_rewards"])) if proof["item_rewards"] else fields


def _present(proof):
    step = proof["step_after"]
    if (step is None or step != proof["step_before"] or (proof["verb"] == "turnin" and step != COMPLETE)
            or proof["expected_step"] is not None or proof["cash"] or proof["xp"] or proof["guid"] != "-"
            or proof["cash_after"] != proof["cash_before"] or proof["xp_after"] != proof["xp_before"]):
        raise RuntimeError("The stock board did not confirm an unchanged quest")
    return {"effect": "native_quest_present", "quest_id": proof["quest"], "step": step}


async def catalog(host, bridge, actor, selected_board=None, *, specialized=(), excluded=()):
    area, pawn, board = scope(host, actor, selected_board)
    policies = (",".join(sorted(specialized)) or "-", ",".join(sorted(excluded)) or "-")
    try:
        snapshot = await bridge.command(CATALOG, pawn, board, *policies, timeout=5)
    except RuntimeError as error:
        if str(error).startswith(REFUSAL):
            raise party.RuleError(str(error)) from error
        raise
    proof = snapshot.get(CATALOG_KEY, {})
    if (snapshot.get("state"), snapshot.get("map"), proof.get("map"), proof.get("pawn"), proof.get("board")) != (
            "hosting", area, area, pawn, board):
        raise RuntimeError("The stock board catalog did not identify the current actor and board")
    if not snapshot.get(MENU_REPLY):
        host.last_game, host.last_seen = snapshot, time.monotonic()
    return {CATALOG_KEY: proof}


async def dialogue_turnin(host, bridge, guest_id, character, operation, target):
    journal = native_stock_quest_journal
    parsed = native_inventory_layout.scoped_target(target, journal.DIALOGUE_TURNIN_LIMIT)
    selected = journal.dialogue_turnin_selection(parsed[3]) if parsed else None
    if not selected or not native_inventory_layout._token(operation):
        raise party.RuleError("native_board_contract_selection_invalid")
    session, epoch, sequence, selection = parsed
    speaker, quest = selected
    visit = native_guest_inventory.HostSnapshots.visit(host, guest_id, character, session, epoch)
    if (visit is None or not host.resident_native_host or bridge.local_bridge is None
            or not board_matches_map(speaker, visit.area)):
        raise party.RuleError("native_board_contract_unavailable")
    # Use the same receipt path for immediate and background settlement.
    result = await perform(host, bridge, character, "turnin", quest, board=speaker, visit=epoch,
                           command=DIALOGUE_COMMAND, operation=operation, fingerprint=[DIALOGUE_COMMAND, target])
    if native_guest_inventory.HostSnapshots.visit(host, guest_id, character, session, epoch) != visit:
        raise party.RuleError("native_board_contract_stale_visit")
    host.stock_quest_journal.next_capture = 0.
    return {**result, journal.DIALOGUE_TURNIN_RESULT: {
        "session": session, "visit": epoch, "map": visit.area, "character": character,
        "sequence": sequence, "operation_id": operation, "selection": selection,
        "status": "applied" if result["effect"] == "native_quest_changed" else "already-applied",
    }}


async def perform(host, bridge, actor, verb, quest, *, board=None, visit=None, command=COMMAND, inspected=None,
                  operation=None, fingerprint=None):
    if verb not in {"start", "turnin"} or not quest_id(quest):
        raise party.RuleError("native_board_contract_arguments")
    require_visit(host, visit)
    area, pawn, board = scope(host, actor, board)
    turning_in = verb == "turnin"
    if operation is not None:
        if not isinstance(operation, str) or not party.REQUEST_ID.fullmatch(operation):
            raise party.RuleError("invalid_operation_id")
        if fingerprint is None:
            fingerprint = [f"native-quest-{verb}", menu_target(visit, board, quest)]
        for receipt in host.party["receipts"].get(actor, []):
            if receipt["id"] == operation:
                if receipt["request"] != fingerprint:
                    raise party.RuleError("operation_id_conflict")
                if refusal := receipt["result"].get("board_refusal"):
                    raise party.RuleError(refusal)
                return receipt["result"]
    if getattr(host, "pending_board_contract", None) is not None:
        raise party.RuleError(PENDING)

    def remember(result):
        if operation is not None:
            receipts = host.party["receipts"].setdefault(actor, [])
            receipts.append({"id": operation, "request": fingerprint, "result": result})
            del receipts[:-party.RECENT_ACTIONS]
        return result

    def require_current_interactor():
        require_visit(host, visit)
        if actor != "host" and native_loot._scope(host, actor) != pawn:
            raise party.RuleError("native_board_interactor_unavailable")

    host.transitioning = True
    try:
        before = inspected if inspected is not None else await _command(
            host, bridge, verb, "inspect", area, pawn, board, quest, command=command)
        if inspected is not None and tuple(before.get(key) for key in ("map", "pawn", "board", "quest")) != (
                area, pawn, board, quest):
            raise party.RuleError("native_board_interactor_unavailable")
        require_current_interactor()
        if before["state"] == "already":
            present = _present(before)
            # The live journal can reopen a contract through another stock source.
            # A retained receipt only describes the current action if stock still reports completion.
            prior = host.party.get("native_quests", {}).get(quest, {})
            if turning_in and command != DIALOGUE_COMMAND and prior.get("step") == COMPLETE:
                present = {"effect": "native_quest_already_settled", **prior}
            return remember(present)
        if (before["state"] != "qualified" or before["expected_step"] is None
                or (before["expected_step"] == COMPLETE) != turning_in
                or (before["cash_before"], before["xp_before"], before["step_before"]) !=
                (before["cash_after"], before["xp_after"], before["step_after"])):
            raise RuntimeError("The stock board did not return a qualified inspection")

        recipients = sorted(set(host.roles().values()) & host.party["players"].keys()) if turning_in else []
        if turning_in and actor not in recipients:
            raise party.RuleError("native_board_interactor_unavailable")
        if turning_in and (before["guid"] != "-" or before["item_rewards"]) and actor != "host":
            if not await native_inventory.retain_guest_save(host, bridge, actor, pawn):
                raise party.RuleError("native_board_objective_retention_unavailable")
            require_current_interactor()

        def finish(result, current_wallet=None):
            require_visit(host, visit)
            try:
                already = result["state"] == "already"
                record = _present(result) if already else _receipt(actor, before, result)
            except (RuntimeError, ValueError, KeyError, TypeError) as error:
                if getattr(bridge, "local_bridge", None) is None:
                    raise
                raise LocalCommandReplyUnavailable(str(error)) from error
            if already:
                return remember(record)
            # A late receipt belongs to the captured recipients, but the party
            # can change while recovery is waiting on the game thread.
            candidate = party.load_party(host.party)
            if turning_in:
                record["recipients"] = recipients
                for character in recipients:
                    player = candidate["players"][character]
                    player["quest_xp"] = player.get("quest_xp", 0) + record["xp"]
                    if character != "host":
                        native_rewards.queue(player, record["xp"])
                wallet = record["wallet"] if current_wallet is None else current_wallet
                candidate["economy"].update(wallet=wallet, native_wallet_active=True)
            candidate.setdefault("native_quests", {})[quest] = record
            if actor != "host" and (operations := result.get(INVENTORY_KEY)):
                host.board_inventory.record(host.zone_epoch, actor, area, pawn, operations)
            host.party = candidate
            host.pending_host_save = bool(host.pending_host_save or
                                          (actor == "host" and ("objective_guid" in record or "item_rewards" in record)))
            with suppress(OSError):
                host.control.event("native_board_contract_applied", board=board, **record,
                                   bridge_reply_bytes=result.get("bridge_reply_bytes"))
            return remember({"effect": "native_quest_changed", **record})

        mutation_scope = _current_scope(host)
        host.native_checkpoint_unsafe = True
        command_id = uuid.uuid4().hex
        try:
            result = await _command(host, bridge, verb, "apply", area, pawn, board, quest, *apply_arguments(before),
                                    command=command, command_id=command_id)
            receipt = finish(result, result.get("current_wallet"))
        except LocalCommandReplyUnavailable as error:
            if getattr(bridge, "local_bridge", None) is None:
                raise
            host.pending_board_contract = PendingContract(
                mutation_scope, command_id, (command, verb, "recover", pawn, board, quest), finish,
                lambda reason: remember({"board_refusal": reason}),
            )
            host.native_checkpoint_unsafe = False
            with suppress(OSError):
                host.control.event(PENDING, quest_id=quest, operation_id=operation, reason=str(error))
            raise party.RuleError(PENDING) from error
        host.native_checkpoint_unsafe = False
        return receipt
    except (OSError, RuntimeError, ValueError, KeyError):
        if host.native_checkpoint_unsafe:
            host.stopping = True
        raise
    finally:
        host.transitioning = False

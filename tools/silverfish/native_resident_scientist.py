"""Share stock Mosby dialogue progress and reconcile the exact Scientist hand-in."""

from dataclasses import dataclass
import re
import time
import uuid

from . import native_finite_shop, native_shop_view, party
from .native_gold import valid_guid
from .travel import SCIENTIST_SHOP


ACTION = "native-resident-scientist-progress"
KEY = "native_resident_scientist_progress"
AWARD_TAG = "native-board-scientist-award"
AWARD_KEY = "native_scientist_award"
BOARD = f"BountyBoard_BP_C {SCIENTIST_SHOP}.Shop_Scientist_01:PersistentLevel.BountyBoard_BP_C_2"
RECIPES = {
    "Clt_Tape_StoneMaze_01": (
        "/Game/Classes/Items/DataTapes/DataTape_StoneMaze_01.DataTape_StoneMaze_01_C",
        "/Game/Classes/Armor_Items/Armor_HazOp.Armor_HazOp_C",
    ),
    "Clt_DrillHead": (
        "/Game/Classes/Items/Artifacts/Art_DrillHead.Art_DrillHead_C",
        "/Game/Classes/Armor_Items/Armor_HazzardSuit.Armor_HazzardSuit_C",
    ),
}
_SCOPE = re.compile(r"[0-9a-f]{32}")
_AMMO = re.compile(r"0|[1-9][0-9]{0,9}")


def _token(value):
    return isinstance(value, str) and _SCOPE.fullmatch(value) is not None and value != "0" * 32


def parse_progress(fields):
    if len(fields) != 3 or not all(isinstance(value, str) and _AMMO.fullmatch(value) for value in fields):
        raise ValueError("Invalid stock Scientist progress")
    topics, readings, drill = map(int, fields)
    if topics > 127 or readings > 2 or drill > 3:
        raise ValueError("Invalid stock Scientist progress")
    return topics, readings, drill


def needs_projection(canonical, personal):
    topics, readings, drill = canonical
    wanted_drill = 3 if drill == 3 else min(drill, 1)
    return bool(topics & ~personal[0]) or min(readings, 1) > personal[1] or wanted_drill > personal[2]


def has_progress_report(canonical, personal):
    return bool(personal[0] & ~canonical[0]) or personal[1] > canonical[1] or personal[2] > canonical[2]


def parse_reply(raw, request):
    rows = [line.split("\t") for line in raw[:-1].split("\n")] if len(raw) <= 2048 and raw.endswith("\n") else []
    if (len(request) != 9 or not rows or len(rows[0]) != 11
            or tuple(rows[0][:-1]) != (ACTION + "-reply", "1", request[0], *request[2:])):
        raise RuntimeError("The Scientist progress reply did not identify the current seat")
    if rows[0][-1] != "accepted" or len(rows) != 2 or rows[1][0] != ACTION:
        raise RuntimeError("The stock Scientist progress is unavailable")
    return {KEY: parse_progress(rows[1][1:])}


def parse_award(row, proof):
    if len(row) != 7:
        raise ValueError("Invalid stock Scientist award row")
    tag, quest, objective, units, guid, item_class, text = row
    recipe = RECIPES.get(quest)
    if (tag != AWARD_TAG or not recipe or proof.get("board") != BOARD or proof.get("quest") != quest
            or proof.get("mode") != "apply" or proof.get("state") != "applied" or proof.get("verb") != "turnin"
            or not valid_guid(objective) or not valid_guid(guid) or objective == guid
            or not (_AMMO.fullmatch(units) or units == "-1")
            or int(units) > 2**31 - 1 or proof.get("guid") != objective or proof.get("units") != int(units)
            or proof.get("remaining") != 0 or proof.get("consumed") != objective or item_class != recipe[1]
            or proof.get("item_rewards") != [item_class]):
        raise ValueError("The Scientist award did not match the stock deposit")
    item = native_finite_shop.parse_purchased_row(("", guid, item_class, text))
    return {"quest": quest, "objective": objective, "ammo": int(units), "item": item}


async def settle(host, bridge, character, target):
    fields = target.split("@") if isinstance(target, str) and len(target) <= 48 else []
    if len(fields) != 4 or not _token(fields[0]) or fields[0] != host.zone_epoch:
        raise party.RuleError("stock_scientist_scope_changed")
    progress = parse_progress(fields[1:])
    game = host.last_game
    owner = host.native_recipients().get(character, {})
    scope, pawn = game.get("save_scope"), owner.get("pawn")
    if (not _token(scope) or not pawn or not owner.get("connected") or host.transitioning or host.stopping
            or host.native_checkpoint_unsafe or host.party.get("wipe") or KEY not in game
            or (game.get("state"), game.get("map")) != ("hosting", SCIENTIST_SHOP)):
        raise party.RuleError("stock_scientist_scope_changed")
    result = await bridge.command(ACTION, SCIENTIST_SHOP, scope, character, pawn, *map(str, progress),
                                  timeout=1, update_status=False)
    if host.zone_epoch != fields[0] or host.last_game.get("save_scope") != scope:
        raise party.RuleError("stock_scientist_scope_changed")
    if tuple(host.last_game.get(KEY, ())) != result[KEY]:
        host.last_game[KEY] = result[KEY]
        host.pending_host_save = True
    return result


@dataclass(frozen=True)
class Award:
    scope: tuple
    data: dict
    expires: float


class GuestScientist:
    def __init__(self, client):
        self.client = client
        self.reported = None
        self.pending = {}
        self.next_check = 0.

    def record(self, scope, owner, award):
        if (scope is not None and scope[2] == SCIENTIST_SHOP and isinstance(award, dict)
                and owner == self.client.invite["character_id"] and award.get("quest") in RECIPES):
            self.pending[award["quest"]] = Award(scope, award, time.monotonic() + 12)
            self.next_check = 0.

    async def _apply_award(self, scope, award):
        client = self.client
        session, visit, area, pawn = scope
        save = client.last_game.get("save_scope")
        if not _token(save) or client.stock_interaction_scope() != scope:
            return False
        data = award.data
        objective_class, armor_class = RECIPES[data["quest"]]
        item = data["item"]
        if (not valid_guid(data["objective"]) or not valid_guid(item["guid"]) or data["objective"] == item["guid"]
                or item["class_path"] != armor_class or type(data["ammo"]) is not int or not -1 <= data["ammo"] < 2**31):
            raise ValueError("The Scientist award is invalid")
        apply = client.bridge.command
        await apply(native_shop_view.PROJECT_ITEM, session, visit, area, save, pawn, "remove", data["objective"],
                    objective_class, "1", str(data["ammo"]), timeout=2)
        if client.stock_interaction_scope() != scope:
            return False
        await apply(native_shop_view.PROJECT_ITEM, session, visit, area, save, pawn, "receive", item["guid"],
                    armor_class, "1", "0", item["text"], timeout=2)
        return client.stock_interaction_scope() == scope

    async def poll(self, active):
        client = self.client
        if client.bridge.resident_guest_native_status is not True:
            return
        scope = client.stock_interaction_scope() if active else None
        if not scope or scope[2] != SCIENTIST_SHOP:
            self.reported = None
            self.pending.clear()
            return
        now = time.monotonic()
        if now < self.next_check:
            return
        self.next_check = now + .4
        for quest, award in tuple(self.pending.items()):
            try:
                if award.scope != scope or award.expires <= now or await self._apply_award(scope, award):
                    self.pending.pop(quest, None)
            except (OSError, RuntimeError, ValueError, TimeoutError) as error:
                client.control.event("native_scientist_award_deferred", quest=quest, reason=str(error))
        local = client.last_game.get(KEY)
        shared = client.gameplay.get("host_world", {}).get(KEY)
        if not isinstance(local, (list, tuple)) or not isinstance(shared, (list, tuple)):
            return
        try:
            personal = parse_progress(list(map(str, local)))
            canonical = parse_progress(list(map(str, shared)))
            session, visit, area, pawn = scope
            save = client.last_game.get("save_scope")
            if not _token(save):
                return
            if needs_projection(canonical, personal):
                result = await client.bridge.command(ACTION, area, visit, f"{session}@{save}@{pawn}", pawn,
                                                     *map(str, canonical), timeout=1, update_status=False)
                personal = result[KEY]
            candidate = (scope, canonical, personal)
            if self.reported != candidate and has_progress_report(canonical, personal) and client.stock_interaction_scope() == scope:
                operation = uuid.uuid5(client.bridge.input_namespace, f"scientist:{visit}:{personal}").hex
                await client.gameplay_action(ACTION, operation, "@".join((visit, *map(str, personal))))
                self.reported = candidate
        except (OSError, RuntimeError, ValueError, TimeoutError) as error:
            client.control.event("native_scientist_progress_deferred", reason=str(error))

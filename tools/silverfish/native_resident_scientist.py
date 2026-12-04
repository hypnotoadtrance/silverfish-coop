"""Share stock Mosby dialogue and tape-station progress."""

import re
import time
import uuid

from . import party
from .travel import SCIENTIST_SHOP


ACTION = "native-resident-scientist-progress"
KEY = "native_resident_scientist_progress"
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


class GuestScientist:
    def __init__(self, client):
        self.client = client
        self.reported = None
        self.next_check = 0.

    async def poll(self, active):
        client = self.client
        if client.bridge.resident_guest_native_status is not True:
            return
        scope = client.stock_interaction_scope() if active else None
        if not scope or scope[2] != SCIENTIST_SHOP:
            self.reported = None
            return
        now = time.monotonic()
        if now < self.next_check:
            return
        self.next_check = now + .4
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

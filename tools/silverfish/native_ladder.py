"""Carry ladder mount and release edges to the matching listen-host pawn."""

import asyncio
import re
import time
import uuid
from contextlib import nullcontext

from . import native_inventory_layout, party
from .content_paths import named_actor
from .local_bridge import LocalCommandNotSubmitted, LocalCommandReplyUnavailable


ACTION = "native-ladder-state"
COMMAND = "native-resident-ladder"
REPLY = "native-resident-ladder-reply"
INPUT = b"native-resident-ladder-input\t"
WAITING_FOR_SNAP = "ladder_stock_release_waiting_snap"
REPLY_UNAVAILABLE = "ladder_receipt_unavailable"
_TARGET = re.compile(r"ladder:(mount|release):(-?[0-9]{1,8}),(-?[0-9]{1,8}),(-?[0-9]{1,8})")


def target_parts(target):
    match = _TARGET.fullmatch(target) if isinstance(target, str) else None
    if match and all(abs(int(value)) <= 10_000_000 for value in match.groups()[1:]):
        return match.groups()
    return None


def _resident_presses(bridge):
    for raw in bridge.resident_ladder_records():
        press = native_inventory_layout.scoped_input(raw.removesuffix(b"\n"), INPUT)
        if press and target_parts(press[2]):
            scope, serial, target = press
            yield *scope, serial, target


def resident_inputs(client, visit, deferred):
    for session, epoch, scope, _, _, serial, target in client.match_resident_stock_presses(
            visit, deferred, _resident_presses(client.bridge)):
        operation = uuid.uuid5(client.bridge.input_namespace, f"{session}:{epoch}:{scope}:ladder:{serial}")
        yield operation.hex, target


def parse_reply(raw, request):
    row = raw[:-1].split("\t") if raw.endswith("\n") else []
    if len(row) != 11 or row[:9] != [REPLY, "1", request[0], *request[2:7], request[11]]:
        raise RuntimeError("The native ladder reply did not match the current visit and pawn")
    state, message = row[9:]
    expected = "mounted" if request[7] == "mount" else "released"
    if state == "error" and message.startswith("ladder_"):
        raise RuntimeError(message)
    if state != "accepted" or message != expected:
        raise RuntimeError("The native ladder command did not verify the stock outcome")
    return {"ack": {"message": message}}


async def report(client, visit, operation, target, *, save_scope=None, retryable=()):
    """Keep ladder edges ordered across a link pause and the host's stock snap."""
    deadline = None
    target = f"{visit[1]}@{target}"
    while (client._same_stock_input_visit(visit, save_scope) if save_scope is not None
           else client.stock_interaction_scope() == visit):
        try:
            if save_scope is not None:
                return await client.request_resident_stock_outcome(
                    visit, save_scope, ACTION, operation, target, slots=nullcontext(), retryable=retryable)
            return await client.gameplay_action(ACTION, operation, target)
        except ValueError as error:
            if str(error) != WAITING_FOR_SNAP and (save_scope is None or str(error) != REPLY_UNAVAILABLE):
                raise
            now = time.monotonic()
            if deadline is None:
                deadline = now + 2
            elif now >= deadline:
                raise
        await asyncio.sleep(.05)
    raise ValueError("ladder_scope_unavailable")


async def apply(host, bridge, character, target, operation):
    epoch, _, payload = (target or "").partition("@")
    edge = target_parts(payload)
    owner = host.native_recipients().get(character)
    player = host.party["players"].get(character)
    if (not edge or not host.native_zones or not host.native_guest or not owner or not owner["connected"]
            or not player or (edge[0] == "mount" and player["downed"])
            or host.stopping or host.transitioning or host.party["wipe"]
            or host.last_game.get("state") != "hosting" or time.monotonic() - host.last_seen >= 2
            or not epoch or epoch != host.zone_epoch):
        raise party.RuleError("ladder_scope_unavailable")
    action, arguments = ACTION, (owner["pawn"], *edge)
    if getattr(host, "resident_native_host", False):
        game = host.last_game
        scope, area = game.get("save_scope"), game.get("map")
        if (not isinstance(scope, str) or not party.REQUEST_ID.fullmatch(scope)
                or not isinstance(operation, str) or not party.REQUEST_ID.fullmatch(operation)
                or not named_actor(area, owner["pawn"], "Player_FP_C")):
            raise party.RuleError("ladder_scope_unavailable")
        action, arguments = COMMAND, (scope, epoch, area, character, owner["pawn"], *edge, operation)
    try:
        snapshot = await bridge.command(action, *arguments, timeout=2, update_status=False)
    except (OSError, RuntimeError, TimeoutError) as error:
        unavailable = isinstance(error, (LocalCommandNotSubmitted, LocalCommandReplyUnavailable, TimeoutError))
        reason = REPLY_UNAVAILABLE if action == COMMAND and unavailable else str(error)
        raise party.RuleError(reason) from error
    expected = "mounted" if edge[0] == "mount" else "released"
    if snapshot.get("ack", {}).get("message") != expected:
        raise party.RuleError(REPLY_UNAVAILABLE)
    return {"native_ladder": {"state": expected}}


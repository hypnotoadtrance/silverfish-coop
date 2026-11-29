"""Carry ladder mount and release edges to the matching listen-host pawn."""

import asyncio
import re
import time
import uuid

from . import party
from .content_paths import named_actor


ACTION = "native-ladder-state"
COMMAND = "native-resident-ladder"
REPLY = "native-resident-ladder-reply"
INPUT = b"native-resident-ladder-input\t"
WAITING_FOR_SNAP = "ladder_stock_release_waiting_snap"
_TARGET = re.compile(r"ladder:(mount|release):(-?[0-9]{1,8}),(-?[0-9]{1,8}),(-?[0-9]{1,8})")


def target_parts(target):
    match = _TARGET.fullmatch(target) if isinstance(target, str) else None
    if match and all(abs(int(value)) <= 10_000_000 for value in match.groups()[1:]):
        return match.groups()
    return None


def resident_inputs(client, visit):
    selected = client.last_game.get("save_scope")
    for raw in client.bridge.resident_ladder_records():
        try:
            fields = raw.removesuffix(b"\n").decode("ascii").split("\t")
        except UnicodeError:
            continue
        if len(fields) != 8 or fields[0] != INPUT[:-1].decode():
            continue
        _, session, epoch, scope, area, pawn, serial, target = fields
        if ((session, epoch, area, pawn) != visit or scope != selected
                or not all(party.REQUEST_ID.fullmatch(value) for value in (session, epoch, scope))
                or not named_actor(area, pawn, "Player_FP_C")
                or not 0 < len(serial) <= 16 or not serial.isdecimal()
                or not 0 < int(serial) < 2**53 or not target_parts(target)):
            continue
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


async def report(client, visit, operation, target):
    """Retry a release in the ordered ladder lane while the host finishes its stock snap."""
    deadline = None
    while client.stock_interaction_scope() == visit:
        try:
            return await client.gameplay_action(ACTION, operation, f"{visit[1]}@{target}")
        except ValueError as error:
            if str(error) != WAITING_FOR_SNAP:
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
        raise party.RuleError(str(error)) from error
    expected = "mounted" if edge[0] == "mount" else "released"
    if snapshot.get("ack", {}).get("message") != expected:
        raise party.RuleError("ladder_receipt_unavailable")
    return {"native_ladder": {"state": expected}}


"""Deliver stock hit feedback only to the guest who took authoritative damage."""

import asyncio
from contextlib import suppress

from .native_guest_drop_record import valid_id
from .local_bridge import LocalCommandNotSubmitted

KEY = "native_guest_hurt"
COMMAND = "native-guest-hurt-play"
RESIDENT = "native-resident-guest-hurt"
REPLY = "native-resident-hurt-reply"
LIMIT = 12
STATUS_LIMIT = 4 * LIMIT
PSYCHE = 16
FLASH = 32
HIT_OFFSET_LIMIT = 1e9


def valid_cue(cue):
    if not isinstance(cue, list) or len(cue) != 6:
        return False
    serial, amount, x, y, z, mask = cue
    return (type(serial) is int and 0 < serial < 2**53
            and type(amount) in (int, float) and 1 <= amount <= 1000
            and all(type(value) in (int, float) and abs(value) <= HIT_OFFSET_LIMIT for value in (x, y, z))
            and type(mask) is int and (0 <= mask < PSYCHE
                                      or mask == PSYCHE and amount <= 10 and x == y == z == 0
                                      or mask == FLASH and amount <= 10 and x in (0, 1) and y == z == 0))


def parse(fields):
    serial, pawn, amount, x, y, z, mask = fields[1:]
    cue = [int(serial), float(amount), float(x), float(y), float(z), int(mask)]
    if 12 < len(pawn) <= 512 and pawn.startswith("Player_FP_C /Game/") and valid_cue(cue):
        return pawn, cue


def frame(game, epoch, pawn, *, save_scope=None):
    if (game.get("state") != "hosting" or not valid_id(epoch)
            or (save_scope is not None and not valid_id(save_scope))):
        return None
    cues = [cue for victim, cue in game.get(KEY, ()) if victim == pawn and valid_cue(cue)]
    if not cues:
        return None
    result = {"map": game["map"], "epoch": epoch, "pawn": pawn, "cues": cues[-LIMIT:]}
    if save_scope is not None:
        result["save_scope"] = save_scope
    return result


def parse_reply(raw, request):
    row = raw[:-1].split("\t") if len(raw) <= 1024 and raw.endswith("\n") and "\n" not in raw[:-1] else []
    if len(request) != 14 or len(row) != 6 or row[:4] != [REPLY, "1", request[0], request[7]]:
        raise RuntimeError("The native hurt reply did not match the victim cue")
    if row[4] != "accepted" or row[5] not in ("guest hurt feedback played", "guest hurt feedback already played"):
        raise RuntimeError(row[5] or "The game refused the victim cue")
    return {"ack": {"id": row[2], "message": row[5]}}


class Playback:
    def __init__(self):
        self.scope = None
        self.last = {}
        self.resident_task = None

    async def close(self):
        pending, self.resident_task = self.resident_task, None
        if pending is not None:
            task = pending[1]
            task.cancel()
            with suppress(asyncio.CancelledError):
                await task

    async def poll_resident(self, client, visit):
        game = client.last_game
        scope = (*visit, game.get("save_scope")) if visit else None
        if self.resident_task is not None:
            running_scope, task = self.resident_task
            if running_scope != scope:
                await self.close()
            elif task.done():
                await task
                self.resident_task = None
            else:
                return
        if scope is None:
            return
        incoming = client.gameplay.get(KEY)
        if not isinstance(incoming, dict) or (incoming.get("map"), incoming.get("epoch")) != (visit[2], visit[1]):
            return
        cues = incoming.get("cues")
        previous = self.last.get(0, 0) if self.scope == scope else 0
        if not isinstance(cues, list) or len(cues) > LIMIT or not any(
                valid_cue(cue) and cue[0] > previous and cue[-1] < PSYCHE for cue in cues):
            return

        async def play():
            if (client.stock_interaction_scope() == visit
                    and client.last_game.get("save_scope") == scope[-1]):
                await self.sync(client.bridge, client.control, game, incoming, visit[1], resident_visit=visit)

        self.resident_task = scope, asyncio.create_task(play())
        # Let an available bridge take the cue before the next projection submits.
        await asyncio.sleep(0)

    async def sync(self, bridge, control, game, incoming, epoch, *, resident_visit=None):
        if game.get("state") != "connected" or not valid_id(epoch) or not isinstance(incoming, dict):
            return game
        area = game.get("map")
        identity = game.get("pawns", {}).get("local", {}).get("name")
        if not identity or (incoming.get("map"), incoming.get("epoch")) != (area, epoch):
            return game
        if resident_visit:
            session, visit, selected_area, pawn = resident_visit
            selected = game.get("save_scope")
            # The host's actor name can differ from the local pawn name after travel.
            victim_matches = (incoming["save_scope"] == selected if "save_scope" in incoming
                              else incoming.get("pawn") == identity)
            if (not valid_id(session) or not valid_id(selected) or (visit, selected_area, pawn) != (epoch, area, identity)
                    or bridge.local_bridge is None or not victim_matches):
                return game
            scope = (*resident_visit, selected)
        else:
            if incoming.get("pawn", identity) != identity:
                return game
            scope = (area, epoch, identity)
        cues = incoming.get("cues")
        if not isinstance(cues, list) or len(cues) > LIMIT:
            return game
        if self.scope != scope:
            self.scope, self.last = scope, {}
        latest = {}
        physical = {}
        physical_mask = 0
        hurt_voice = False
        for cue in cues:
            if not valid_cue(cue):
                continue
            kind = cue[-1] if cue[-1] >= PSYCHE else 0
            if (resident_visit and kind) or cue[0] <= self.last.get(kind, 0):
                continue
            if not kind:
                physical[cue[0]] = cue[1]
                physical_mask |= cue[-1]
                hurt_voice |= cue[1] >= 40
            if kind not in latest or cue[0] > latest[kind][0]:
                latest[kind] = cue
        for kind, cue in sorted(latest.items(), key=lambda item: item[1][0]):
            serial, amount, x, y, z, mask = cue
            if not kind:
                mask = physical_mask
            play_voice = int(not kind and hurt_voice)
            parameters = tuple(map(str, (serial, amount, x, y, z, mask, play_voice)))
            try:
                if resident_visit:
                    reply = await bridge.command(RESIDENT, session, epoch, area, selected, identity, *parameters,
                                                 timeout=1, update_status=False, skip_if_busy=True)
                else:
                    game = reply = await bridge.command(COMMAND, area, epoch, identity, *parameters, timeout=1.5)
            except LocalCommandNotSubmitted:
                return game
            except (OSError, RuntimeError) as error:
                control.event("native_guest_hurt_unavailable", reason=str(error))
                continue
            message = reply.get("ack", {}).get("message")
            if message in {"guest hurt feedback played", "guest hurt feedback already played",
                           "guest flashbang feedback played"}:
                self.last[kind] = serial
            if message == "guest flashbang feedback played":
                control.event("native_guest_flashbang_feedback_played", serial=serial, duration=amount,
                              looking_at_it=bool(x))
            if message == "guest hurt feedback played":
                merged = [[index, physical[index]] for index in sorted(physical) if index != serial] if not kind else []
                control.event("native_guest_hurt_played", serial=serial, damage=amount, sound_mask=mask,
                              hit_direction=[x, y, z], **({"coalesced": merged} if merged else {}))
        return game

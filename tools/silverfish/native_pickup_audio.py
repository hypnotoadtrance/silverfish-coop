"""Play stock pickup sounds and cash notices from committed host claims."""

from collections import deque
from heapq import merge
import math
import time

from .authored_cash import CASH_RANGES
from .native_guest_drop_record import valid_class, valid_id, valid_position
from .local_bridge import LocalCommandDeferred, PRESENTATION_PLAY, spatial_cue_matches


KEY = "native_pickup_sounds"
COMMAND = "native-sound-pickup"
RESIDENT_CASH = "native-resident-cash-popup"
MAX_CUES = 16
MAX_CASH_NOTICES = 16
_MAX_FRAME_CUES = MAX_CUES + MAX_CASH_NOTICES
AUDIBLE_RADIUS = 1800
CUE_LIFETIME = 2.5
CASH_NOTICE_LIFETIME = 8


def stock_cash_amount(class_path, amount):
    bounds = CASH_RANGES.get(class_path)
    return type(amount) is int and bounds is not None and bounds[0] <= amount <= bounds[1]


def committed(host, pawn, operation, class_path, *, credit=None):
    queue = getattr(host, "pickup_audio", None)
    if queue is not None:
        queue.append(host.last_game, host.zone_epoch, pawn, operation, class_path,
                     amount=credit["amount"] if credit else None)


class PickupAudio:
    def __init__(self):
        self._sounds = deque(maxlen=MAX_CUES)
        self._cash_notices = deque(maxlen=MAX_CASH_NOTICES)

    def append(self, game, epoch, pawn, operation, class_path, *, amount=None):
        if game.get("state") != "hosting" or not valid_id(epoch) or not valid_id(operation) or not valid_class(class_path):
            return
        location = next((row.get("location") for row in game.get("pawns", {}).values() if row.get("name") == pawn), None)
        location = [round(axis, 2) for axis in location] if valid_position(location) else None
        cash = amount if stock_cash_amount(class_path, amount) else None
        if location is not None or cash is not None:
            queue = self._sounds if cash is None else self._cash_notices
            queue.append((time.monotonic(), game.get("map"), epoch, operation, class_path, location, cash))

    def frame(self, game, epoch, *, operation=None):
        area = game.get("map")
        now = time.monotonic()
        for queue, lifetime in ((self._sounds, CUE_LIFETIME), (self._cash_notices, CASH_NOTICE_LIFETIME)):
            while queue and queue[0][0] + lifetime <= now:
                queue.popleft()
        cues, cash = [], {}
        for created, source, visit, identity, class_path, location, amount in merge(
                self._sounds, self._cash_notices, key=lambda cue: cue[0]):
            if (source, visit) != (area, epoch) or (operation is not None and identity != operation):
                continue
            if created + CUE_LIFETIME <= now:
                location = None
            if location is not None or amount is not None:
                cues.append([identity, class_path, location])
            if amount is not None:
                cash[identity] = amount
        if cues:
            frame = {"map": area, "epoch": epoch, "cues": cues}
            if cash:
                frame["cash"] = cash
            return frame


class Playback:
    def __init__(self):
        self.scope = None
        self.seen = deque(maxlen=2 * _MAX_FRAME_CUES)
        self.pending = set()
        self.cash_seen = deque(maxlen=4 * MAX_CASH_NOTICES)
        self.cash_pending = set()

    def _set_scope(self, generation, area, epoch):
        scope = generation, area, epoch
        if scope != self.scope:
            self.scope = scope
            self.seen.clear()
            self.pending = set()
            self.cash_seen.clear()
            self.cash_pending = set()

    def remember_preview(self, control, area, epoch, generation, operation):
        """Remember a stock cue played by this seat before reporting the claim."""
        self._set_scope(generation, area, epoch)
        self.acknowledge(control, area, {operation: None}, operation)

    def prepare(self, game, frame, epoch, generation, *, native=False):
        if not isinstance(frame, dict) or game.get("state") not in {"hosting", "connected"}:
            return [], {}
        area = game.get("map")
        if (frame.get("map"), frame.get("epoch")) != (area, epoch) or not valid_id(epoch):
            return [], {}
        self._set_scope(generation, area, epoch)
        origin = game.get("pawns", {}).get("local", {}).get("location")
        listener_position_available = valid_position(origin)
        cues = frame.get("cues")
        if not isinstance(cues, list) or len(cues) > _MAX_FRAME_CUES:
            return [], {}
        cash = frame.get("cash", {}) if game["state"] == "connected" else {}
        if not isinstance(cash, dict):
            cash = {}
        confirmed_cash = frame.get("cash")
        args, asked = [], {}
        for cue in cues:
            if len(args) >= MAX_CUES:
                break
            if not isinstance(cue, list) or len(cue) != 3:
                continue
            operation, class_path, location = cue
            if (not valid_id(operation) or operation in self.seen or operation in self.pending
                    or operation in asked or not valid_class(class_path)):
                continue
            if native and isinstance(confirmed_cash, dict) and operation in confirmed_cash:
                continue
            amount = cash.get(operation)
            if amount is not None and not stock_cash_amount(class_path, amount):
                continue
            if not listener_position_available or not valid_position(location):
                if amount is not None:
                    asked[operation] = amount
                    args.append(f"{operation}|{class_path}|cash|{amount}")
            elif amount is not None or math.dist(origin, location) <= AUDIBLE_RADIUS:
                asked[operation] = amount
                prefix = (operation, "pickup", class_path) if native else (operation, class_path)
                encoded = "|".join((*prefix, *map(str, location)))
                args.append(encoded if amount is None else f"{encoded}|{amount}")
            else:
                self.seen.append(operation)
        return args, asked

    def acknowledge(self, control, area, asked, message):
        for operation in sorted(asked.keys() & set(message.split(","))):
            if operation in self.seen:
                continue
            self.seen.append(operation)
            if asked[operation] is None:
                control.event("native_pickup_sound_played", operation_id=operation, map=area)
            else:
                control.event("native_cash_popup_queued", operation_id=operation, map=area, amount=asked[operation])

    async def sync(self, bridge, control, game, frame, epoch, generation):
        resident_guest = game.get("native_resident_guest_status") is True
        resident = resident_guest or game.get("native_resident_host_status") is True
        area = game.get("map")
        if resident:
            save = game.get("save_scope")
            pawn = game.get("pawns", {}).get("local", {}).get("name")
            if (not valid_id(generation) or not valid_id(save) or not isinstance(pawn, str) or not pawn or "@" in pawn):
                return game
        args, asked = self.prepare(game, frame, epoch, generation, native=resident)
        # Reserve the sounds before yielding to the cash notice command. A
        # claim reply and a world snapshot can carry the same cues concurrently.
        pending = self.pending
        pending.update(asked)
        try:
            if resident_guest:
                await self.sync_resident_cash(bridge, control, game, frame, epoch, generation)
            if not args or pending is not self.pending:
                return game
            if resident:
                snapshot = await bridge.command(PRESENTATION_PLAY, area, epoch, "@".join((generation, save, pawn)),
                                                *args, timeout=.18, update_status=False, skip_if_busy=True)
                if not spatial_cue_matches(game, snapshot):
                    return game
            else:
                snapshot = await bridge.command(COMMAND, area, epoch, *args, timeout=1.5)
        except LocalCommandDeferred:
            return game
        except (OSError, RuntimeError, TimeoutError) as error:
            control.event("native_pickup_sound_unavailable", reason=str(error))
            return game
        finally:
            pending.difference_update(asked)
        if pending is not self.pending:
            return game
        self.acknowledge(control, area, asked, snapshot.get("ack", {}).get("message", ""))
        return snapshot if not resident and "state" in snapshot else game

    async def sync_resident_cash(self, bridge, control, game, frame, epoch, generation):
        area, save = game.get("map"), game.get("save_scope")
        pawn = game.get("pawns", {}).get("local", {}).get("name")
        if (not isinstance(frame, dict) or (frame.get("map"), frame.get("epoch")) != (area, epoch)
                or game.get("state") != "connected" or not valid_id(epoch) or not valid_id(save)
                or not valid_id(generation) or not isinstance(pawn, str) or "@" in pawn
                or not isinstance(cues := frame.get("cues"), list) or len(cues) > _MAX_FRAME_CUES
                or not isinstance(cash := frame.get("cash"), dict) or len(cash) > MAX_CASH_NOTICES):
            return
        self._set_scope(generation, area, epoch)
        args, asked = [], {}
        for cue in cues:
            if not isinstance(cue, list) or len(cue) != 3:
                continue
            operation, class_path, _ = cue
            if (not valid_id(operation) or not valid_class(class_path)
                    or operation in asked or operation in self.cash_seen or operation in self.cash_pending):
                continue
            amount = cash.get(operation)
            if not stock_cash_amount(class_path, amount):
                continue
            asked[operation] = amount
            args.append(f"{operation}|{class_path}|{amount}")
            if len(args) == 8:
                break
        if not args:
            return
        pending = self.cash_pending
        pending.update(asked)
        try:
            reply = await bridge.command(RESIDENT_CASH, area, epoch, "@".join((generation, save, pawn)),
                                         *args, timeout=.18, update_status=False, skip_if_busy=True)
        except (OSError, RuntimeError, TimeoutError):
            return
        finally:
            pending.difference_update(asked)
        if pending is not self.cash_pending or not spatial_cue_matches(game, reply):
            return
        for operation in asked.keys() & set(reply.get("ack", {}).get("message", "").split(",")):
            self.cash_seen.append(operation)
            control.event("native_cash_popup_queued", operation_id=operation, map=area, amount=asked[operation])

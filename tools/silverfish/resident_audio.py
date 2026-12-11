"""Play committed spatial audio without waiting for it in the gameplay loop."""

import asyncio
from contextlib import suppress
import time

from .native_guest_drop_record import valid_id


class Playback:
    def __init__(self, pickup, voice):
        self.pickup = pickup
        self.voice = voice
        self.task = None
        self.scope = None

    @staticmethod
    def _scope(owner):
        game = owner.last_game
        save = game.get("save_scope")
        if owner.stopping or not valid_id(save):
            return None
        if game.get("state") == "hosting":
            if owner.transitioning or owner.native_checkpoint_unsafe:
                return None
            area = game.get("map")
            pawn = game.get("pawns", {}).get("local", {}).get("name")
            if not area or not pawn:
                return None
            visit = owner.control.generation, owner.zone_epoch, area, pawn
        elif game.get("state") == "connected":
            visit = owner.stock_interaction_scope()
            if visit is None or time.monotonic() - owner.gameplay_seen >= 3:
                return None
        else:
            return None
        return (*visit, save)

    def poll(self, owner, bridge, pickups, voices):
        scope = self._scope(owner)
        if self.task is not None:
            if not self.task.done():
                if scope != self.scope and not self.task.cancelling():
                    self.task.cancel()
                return
            with suppress(asyncio.CancelledError):
                self.task.result()
            self.task = None
        if scope is None or not (pickups or voices):
            return

        async def play():
            game = owner.last_game
            session, epoch = scope[:2]
            try:
                if pickups and self._scope(owner) == scope:
                    await self.pickup.sync(bridge, owner.control, game, pickups, epoch, session)
                if voices and self._scope(owner) == scope:
                    await self.voice.sync(bridge, owner.control, owner.last_game, voices, epoch,
                                          resident_session=session)
            except (OSError, RuntimeError, ValueError) as error:
                owner.control.event("native_spatial_audio_deferred", reason=str(error)[:200])

        self.scope = scope
        self.task = asyncio.create_task(play())

    async def close(self):
        pending, self.task = self.task, None
        self.scope = None
        if pending is not None:
            pending.cancel()
            with suppress(asyncio.CancelledError):
                await pending

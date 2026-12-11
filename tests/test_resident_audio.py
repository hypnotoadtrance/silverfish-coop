import asyncio
from types import SimpleNamespace
import time
import unittest
from unittest.mock import AsyncMock, Mock

from tools.silverfish import native_pickup_audio, native_voice, resident_audio
from tools.silverfish.authored_cash import SMALL_STACK
from tools.silverfish.local_bridge import PRESENTATION_PLAY
from tools.silverfish.travel import OBSERVATORY


class ResidentAudioTests(unittest.IsolatedAsyncioTestCase):
    def owner(self, phase):
        session, epoch, save = (letter * 32 for letter in "abc")
        pawn = "Player_FP_C local-pawn"
        game = {"state": phase, "map": OBSERVATORY, "save_scope": save,
                "native_resident_host_status": phase == "hosting",
                "native_resident_guest_status": phase == "connected",
                "pawns": {"local": {"name": pawn, "location": [0, 0, 0]}}}
        return SimpleNamespace(last_game=game, stopping=False, transitioning=False, native_checkpoint_unsafe=False,
                               zone_epoch=epoch, gameplay_seen=time.monotonic(),
                               control=SimpleNamespace(generation=session, event=Mock()),
                               stock_interaction_scope=lambda: (session, epoch, OBSERVATORY, pawn))

    async def test_delayed_audio_does_not_hold_up_host_or_guest_polling(self):
        for phase in ("hosting", "connected"):
            with self.subTest(phase=phase):
                owner = self.owner(phase)
                dispatched, release = asyncio.Event(), asyncio.Event()
                pickup, cash, voice = (letter * 32 for letter in "def")
                sound = "/Game/Classes/Items/Item_Bandage.Item_Bandage_C"
                frames = dict(map=OBSERVATORY, epoch=owner.zone_epoch)
                pickups = {**frames, "cues": [[pickup, sound, [3, 4, 5]]]}
                if phase == "connected":
                    pickups["cues"].append([cash, SMALL_STACK.class_path, None])
                    pickups["cash"] = {cash: 45}
                voices = {**frames, "cues": [[voice, "cough", "Masc_01", 1, [4, 0, 0]]]}

                async def play(_command, area, epoch, identity, *rows, **options):
                    self.assertEqual(epoch, owner.zone_epoch)
                    self.assertEqual(identity, f"{owner.control.generation}@{'c' * 32}@Player_FP_C local-pawn")
                    self.assertEqual(options, dict(timeout=.18, update_status=False, skip_if_busy=True))
                    dispatched.set()
                    await release.wait()
                    return {"state": phase, "map": area, "pawn": "Player_FP_C local-pawn",
                            "ack": {"message": ",".join(row.split("|")[0] for row in rows)}}

                bridge = SimpleNamespace(command=AsyncMock(side_effect=play))
                audio = resident_audio.Playback(native_pickup_audio.Playback(), native_voice.Playback())
                self.addAsyncCleanup(audio.close)
                audio.poll(owner, bridge, pickups, voices)
                await asyncio.wait_for(dispatched.wait(), 1)
                first = audio.task
                for sequence in range(4):
                    owner.last_game = {**owner.last_game, "sequence": sequence}
                    audio.poll(owner, bridge, pickups, voices)
                    self.assertIs(audio.task, first)
                    self.assertFalse(first.done())
                    bridge.command.assert_awaited_once()
                release.set()
                await first
                commands = [entry.args[0] for entry in bridge.command.await_args_list]
                expected = [PRESENTATION_PLAY, native_voice.RESIDENT_PLAY]
                if phase == "connected":
                    expected.insert(0, native_pickup_audio.RESIDENT_CASH)
                self.assertEqual(commands, expected)
                self.assertEqual(owner.last_game["sequence"], 3)

                audio.poll(owner, bridge, pickups, voices)
                await audio.task
                self.assertEqual(bridge.command.await_count, len(expected))
                self.assertEqual(owner.control.event.call_count, len(expected))

    async def test_replacement_save_does_not_play_the_old_queued_voice(self):
        owner = self.owner("connected")
        dispatched, completed = asyncio.Event(), asyncio.Event()

        async def play_pickup(*args):
            dispatched.set()
            await completed.wait()

        pickup = SimpleNamespace(sync=AsyncMock(side_effect=play_pickup))
        voice = SimpleNamespace(sync=AsyncMock())
        audio = resident_audio.Playback(pickup, voice)
        self.addAsyncCleanup(audio.close)
        audio.poll(owner, object(), {"pickup": True}, {"old": True})
        await asyncio.wait_for(dispatched.wait(), 1)
        owner.last_game = {**owner.last_game, "save_scope": "d" * 32}
        completed.set()
        await audio.task
        voice.sync.assert_not_awaited()

        audio.poll(owner, object(), None, {"new": True})
        await audio.task
        voice.sync.assert_awaited_once()
        self.assertEqual(voice.sync.await_args.args[2:4], (owner.last_game, {"new": True}))

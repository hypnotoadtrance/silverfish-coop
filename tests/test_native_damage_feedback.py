import asyncio
import unittest
from types import SimpleNamespace
from unittest.mock import AsyncMock, Mock

from tools.silverfish import native_damage_feedback as hurt
from tools.silverfish.local_bridge import LocalCommandNotSubmitted
from tools.silverfish.travel import OBSERVATORY


SESSION, EPOCH, SAVE = (digit * 32 for digit in "123")
PAWN = f"Player_FP_C {OBSERVATORY}.Observitory_P:PersistentLevel.Player_FP_C_1"
OTHER = PAWN[:-1] + "2"
SCOPE = SESSION, EPOCH, OBSERVATORY, PAWN


class RecipientTests(unittest.TestCase):
    def test_host_publishes_only_the_selected_players_recent_cues(self):
        cues = [[index, 10, 0, 0, 0, 4] for index in range(1, 18)]
        game = {"state": "hosting", "map": OBSERVATORY,
                hurt.KEY: [(PAWN, cue) for cue in cues] + [(OTHER, [40, 1, 0, 0, 0, 0])]}
        self.assertEqual(hurt.frame(game, EPOCH, PAWN),
                         {"map": OBSERVATORY, "epoch": EPOCH, "pawn": PAWN, "cues": cues[-hurt.LIMIT:]})
        self.assertEqual(hurt.frame(game, EPOCH, OTHER)["cues"], [[40, 1, 0, 0, 0, 0]])
        self.assertIsNone(hurt.frame(game, "stale visit", PAWN))
        scoped = hurt.frame(game, EPOCH, OTHER, save_scope=SAVE)
        self.assertEqual((scoped["pawn"], scoped["save_scope"], scoped["cues"]),
                         (OTHER, SAVE, [[40, 1, 0, 0, 0, 0]]))
        self.assertIsNone(hurt.frame(game, EPOCH, OTHER, save_scope="invalid"))

    def test_receipt_must_match_exact_serial_and_command(self):
        request = ("receipt", hurt.RESIDENT, SESSION, EPOCH, OBSERVATORY, SAVE, PAWN, "24", "10",
                   "0", "0", "0", "4", "0")
        reply = f"{hurt.REPLY}\t1\treceipt\t24\taccepted\tguest hurt feedback played\n"
        self.assertEqual(hurt.parse_reply(reply, request)["ack"]["message"], "guest hurt feedback played")
        with self.assertRaisesRegex(RuntimeError, "did not match"):
            hurt.parse_reply(reply.replace("\t24\t", "\t25\t"), request)
        with self.assertRaisesRegex(RuntimeError, "scope_changed"):
            hurt.parse_reply(reply.replace("accepted\tguest hurt feedback played", "error\tnative_hurt_victim_scope_changed"),
                             request)


class ResidentHurtTests(unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        self.game = {"state": "connected", "map": OBSERVATORY, "save_scope": SAVE, "sequence": 100,
                     "pawns": {"local": {"name": PAWN, "health": 55, "regen": 71}}}
        self.frame = {"map": OBSERVATORY, "epoch": EPOCH, "pawn": OTHER, "save_scope": SAVE,
                      "cues": [[8, 44, 20, 0, 0, 1], [9, 5, 1, 2, 3, 4]]}
        self.bridge = SimpleNamespace(local_bridge=object(), command=AsyncMock(
            return_value={"ack": {"message": "guest hurt feedback played"}}))
        self.control = SimpleNamespace(event=Mock())
        self.playback = hurt.Playback()

    async def sync(self, frame=None, scope=SCOPE):
        return await self.playback.sync(self.bridge, self.control, self.game,
                                        self.frame if frame is None else frame, EPOCH, resident_visit=scope)

    async def test_local_playback_keeps_both_stock_health_values_and_claims_the_cue_once(self):
        self.assertIs(await self.sync(), self.game)
        self.assertIs(await self.sync(), self.game)
        self.bridge.command.assert_awaited_once_with(
            hurt.RESIDENT, SESSION, EPOCH, OBSERVATORY, SAVE, PAWN,
            "9", "5", "1", "2", "3", "5", "1", timeout=1, update_status=False, skip_if_busy=True)
        self.assertEqual(self.game["pawns"]["local"], {"name": PAWN, "health": 55, "regen": 71})
        self.control.event.assert_called_once_with("native_guest_hurt_played", serial=9, damage=5, sound_mask=5,
                                                   hit_direction=[1, 2, 3], coalesced=[[8, 44]])

    async def test_foreign_seat_previous_visit_and_special_cues_do_not_play(self):
        await self.sync({**self.frame, "pawn": PAWN, "save_scope": "b" * 32})
        await self.sync({key: value for key, value in self.frame.items() if key != "save_scope"})
        await self.sync({**self.frame, "epoch": "a" * 32})
        await self.sync(scope=(SESSION, EPOCH, OBSERVATORY, OTHER))
        await self.sync({**self.frame, "cues": [[10, 2, 0, 0, 0, hurt.PSYCHE], [11, 2, 1, 0, 0, hurt.FLASH]]})
        self.bridge.command.assert_not_awaited()

    async def test_busy_bridge_leaves_the_cue_eligible_when_the_next_snapshot_arrives(self):
        self.bridge.command.side_effect = [LocalCommandNotSubmitted(), self.bridge.command.return_value]
        await self.sync()
        await self.sync()
        await self.sync()
        self.assertEqual(self.bridge.command.await_count, 2)
        self.control.event.assert_called_once()

    async def test_guest_poll_uses_one_background_hurt_command_and_rechecks_the_visit(self):
        started, release = asyncio.Event(), asyncio.Event()

        async def hold_reply(*args, **options):
            started.set()
            await release.wait()
            return {"ack": {"message": "guest hurt feedback played"}}

        self.bridge.command.side_effect = hold_reply
        visit = SCOPE
        client = SimpleNamespace(bridge=self.bridge, control=self.control, last_game=self.game,
                                 gameplay={hurt.KEY: self.frame}, stock_interaction_scope=lambda: visit)
        self.addAsyncCleanup(self.playback.close)
        await asyncio.wait_for(self.playback.poll_resident(client, visit), .05)
        self.assertTrue(started.is_set())
        new_cue = [10, 12, 3, 2, 1, 0]
        client.gameplay[hurt.KEY] = {**self.frame, "cues": [*self.frame["cues"], new_cue]}
        await asyncio.wait_for(self.playback.poll_resident(client, visit), .05)
        self.bridge.command.assert_awaited_once()
        release.set()
        await self.playback.resident_task[1]
        await self.playback.poll_resident(client, visit)
        await self.playback.resident_task[1]
        await self.playback.poll_resident(client, visit)
        self.assertEqual([entry.args[6] for entry in self.bridge.command.await_args_list], ["9", "10"])
        self.assertEqual(self.game["pawns"]["local"]["health"], 55)

        started.clear()
        release.clear()
        client.gameplay[hurt.KEY] = {**self.frame, "cues": [[11, 4, 1, 2, 3, 0]]}
        await self.playback.poll_resident(client, visit)
        old_task = self.playback.resident_task[1]
        await asyncio.wait_for(started.wait(), 1)
        visit = SESSION, "4" * 32, OBSERVATORY, PAWN
        await self.playback.poll_resident(client, visit)
        self.assertTrue(old_task.cancelled())
        self.assertIsNone(self.playback.resident_task)
        self.assertEqual(self.control.event.call_count, 2)

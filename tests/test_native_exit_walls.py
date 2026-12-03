import unittest
from types import SimpleNamespace
from unittest.mock import AsyncMock, patch

from tools.silverfish import native_exit_walls as walls


SHAPE = "-999999999,0,1,100,6000,1000000,-36000,45,36000"
LARGER = SHAPE.replace(",6000,", ",6001,")
VISIT = ("e" * 32, "a" * 32, "/Game/Maps/Fixture", "Player_FP_C Fixture")
SAVE_SCOPE = "b" * 32


class ExitWallsTests(unittest.IsolatedAsyncioTestCase):
    def test_shapes_require_a_bounded_ordered_geometry(self):
        self.assertTrue(walls.valid_shapes("-"))
        self.assertTrue(walls.valid_shapes(f"{SHAPE}|{LARGER}"))
        for payload in (None, "", SHAPE.rsplit(",", 1)[0], SHAPE + "|", f"{LARGER}|{SHAPE}", f"{SHAPE}|{SHAPE}",
                        SHAPE.replace(",100,", ",0,"), SHAPE.replace(",45,", ",10000000,"),
                        SHAPE.replace(",45,", ",nan,")):
            with self.subTest(payload=payload):
                self.assertFalse(walls.valid_shapes(payload))

    async def test_projection_renews_fresh_geometry_and_clears_after_an_uncertain_reply(self):
        now = [100.]
        playback = walls.Playback()
        bridge = SimpleNamespace(command=AsyncMock(return_value={walls.KEY: True}))
        client = SimpleNamespace(gameplay_seen=100., stock_interaction_scope=lambda: VISIT,
                                 bridge=bridge, last_game={"save_scope": SAVE_SCOPE})
        frame = {"map": VISIT[2], "epoch": VISIT[1], "shapes": SHAPE}
        with patch.object(walls.time, "monotonic", side_effect=lambda: now[0]):
            await playback.project(client, {**frame, "shapes": "-"}, VISIT)
            bridge.command.assert_not_called()
            await playback.project(client, frame, VISIT)
            bridge.command.assert_awaited_once_with(walls.PROJECT, VISIT[2], VISIT[0], VISIT[1], SAVE_SCOPE,
                                                    VISIT[3], SHAPE, timeout=.35, update_status=False,
                                                    skip_if_busy=True)
            now[0] += .8
            await playback.project(client, frame, VISIT)
            self.assertEqual(bridge.command.await_count, 1)
            now[0] += .3
            await playback.project(client, frame, VISIT)
            self.assertEqual(bridge.command.await_count, 2)
            now[0] += .6
            await playback.project(client, frame, VISIT)
            self.assertEqual(bridge.command.await_count, 2)

            client.gameplay_seen = now[0]
            bridge.command.side_effect = [RuntimeError("lost reply"), {walls.KEY: True}]
            await playback.project(client, {**frame, "shapes": LARGER}, VISIT)
            now[0] += .25
            await playback.project(client, {**frame, "shapes": "-"}, VISIT)
            self.assertEqual(bridge.command.await_count, 4)
            self.assertEqual(bridge.command.await_args.args[-1], "-")
            stale = (VISIT[0], "c" * 32, *VISIT[2:])
            await playback.project(client, frame, stale)
            self.assertEqual(bridge.command.await_count, 4)

    def test_reply_confirms_the_exact_scope(self):
        session, visit, area, pawn = VISIT
        fields = ("ticket", walls.PROJECT, area, session, visit, SAVE_SCOPE, pawn, SHAPE)
        reply = f"native-runtime-exit-walls-reply\t1\tticket\t{area}\t{visit}\taccepted\n"
        self.assertEqual(walls.parse_reply(reply, fields), {walls.KEY: True})
        with self.assertRaises(RuntimeError):
            walls.parse_reply(reply.replace(visit, "c" * 32), fields)

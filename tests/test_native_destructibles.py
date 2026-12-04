import unittest
from types import SimpleNamespace
from unittest.mock import AsyncMock, patch

from tools.silverfish.native_destructibles import Playback, RESIDENT_COMMAND, resident_reply, valid_roster
from tools.silverfish.travel import OBSERVATORY


class DestructiblesTests(unittest.IsolatedAsyncioTestCase):
    def test_stream_actor_needs_its_exact_scope_marker(self):
        level = "/CoopPack/Maps/Dock.RedDock:PersistentLevel"
        actor = level + ".Plank_C_1"
        self.assertTrue(valid_roster(["Plank_C_1"]))
        self.assertTrue(valid_roster([level, actor, "Plank_C_1"]))
        self.assertTrue(valid_roster([level, "Plank_C_1"]))
        self.assertFalse(valid_roster([actor, "Plank_C_1"]))
        self.assertFalse(valid_roster([level, level.replace("RedDock", "OtherDock") + ".Plank_C_1"]))
        self.assertFalse(valid_roster([level, level]))

    async def test_resident_guest_projects_a_covered_empty_level_once(self):
        session, epoch, save = "a" * 32, "b" * 32, "c" * 32
        visit = session, epoch, OBSERVATORY, "Player_FP_C guest"
        close_scope = None
        projection = {"native_destructible_view": {"map": OBSERVATORY, "epoch": epoch}}
        command = AsyncMock(return_value=projection)
        client = SimpleNamespace(bridge=SimpleNamespace(command=command), last_game={"save_scope": save},
                                 stock_interaction_scope=lambda: close_scope)
        view = Playback()
        frame = {"map": OBSERVATORY, "epoch": epoch, "actors": []}
        await view.project_resident(client, frame, visit)
        command.assert_not_awaited()
        close_scope = visit
        with patch("tools.silverfish.native_destructibles.valid_roster", wraps=valid_roster) as validate:
            for _ in range(2):
                await view.project_resident(client, frame, visit)
            validate.assert_called_once_with([])
        command.assert_awaited_once_with(RESIDENT_COMMAND, OBSERVATORY, session, epoch, save, visit[3],
                                         "-", timeout=1.5, update_status=False)

        client.last_game["save_scope"] = "d" * 32
        await view.project_resident(client, frame, visit)
        self.assertEqual(command.await_count, 2)
        level = "/CoopPack/Maps/Dock.RedDock:PersistentLevel"
        await view.project_resident(client, {**frame, "actors": [level + ".Plank_C_1"]}, visit)
        self.assertEqual(command.await_count, 2)
        frame["actors"].append(level)
        await view.project_resident(client, frame, visit)
        self.assertEqual(command.await_count, 3)
        self.assertEqual(command.await_args.args[-1], level)

    def test_bound_resident_receipt_rejects_stale_epoch_and_error(self):
        nonce, session, epoch, save = ("a" * 32, "b" * 32, "c" * 32, "d" * 32)
        fields = (nonce, RESIDENT_COMMAND, OBSERVATORY, session, epoch, save, "Player_FP_C guest", "-")
        raw = f"native-resident-breakables-reply\t1\t{nonce}\t{OBSERVATORY}\t{epoch}\taccepted\n"
        self.assertEqual(resident_reply(raw, fields), {"native_destructible_view": {"map": OBSERVATORY, "epoch": epoch}})
        with self.assertRaisesRegex(RuntimeError, "another visit"):
            resident_reply(raw.replace(epoch, "0" * 32), fields)
        with self.assertRaisesRegex(RuntimeError, "could not be applied"):
            resident_reply(raw.replace("accepted", "error"), fields)

    async def test_projection_reapplies_after_local_stream_visibility_changes(self):
        epoch = "a" * 32
        game = {"state": "connected", "map": OBSERVATORY,
                "native_destructible_view": {"map": OBSERVATORY, "epoch": "-"}}
        frame = {"map": OBSERVATORY, "epoch": epoch, "actors": ["/CoopPack/Maps/Dock.RedDock:PersistentLevel"]}
        applied = dict(game, native_destructible_view={"map": OBSERVATORY, "epoch": epoch})
        bridge = AsyncMock()
        bridge.command.return_value = applied

        playback = Playback()
        self.assertIs(await playback.project(bridge, game, frame, epoch), applied)
        self.assertIs(await playback.project(bridge, applied, frame, epoch), applied)
        bridge.command.assert_awaited_once()
        self.assertIs(await playback.project(bridge, game, frame, epoch), applied)
        self.assertEqual(bridge.command.await_count, 2)

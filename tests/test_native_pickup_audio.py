import asyncio
import unittest
from unittest.mock import AsyncMock, Mock, call, patch

from tools.silverfish import native_world_loot as loot
from tools.silverfish.native_pickup_audio import COMMAND, RESIDENT_CASH, PickupAudio, Playback
from tools.silverfish.native_weapon_fire_view import RESIDENT_PLAY
from tools.silverfish.travel import OBSERVATORY


class NativePickupAudioTests(unittest.IsolatedAsyncioTestCase):
    async def test_resident_host_plays_the_stock_item_sound_once(self):
        epoch, operation, session, save = (letter * 32 for letter in "abcd")
        path = "/Game/Classes/Items/Item_Bandage.Item_Bandage_C"
        pawn = "Player_FP_C exact-local-host"
        game = {"state": "hosting", "map": OBSERVATORY, "save_scope": save,
                "native_resident_host_status": True, "pawns": {"local": {"name": pawn, "location": [0, 0, 0]}}}
        frame = {"map": OBSERVATORY, "epoch": epoch, "cues": [[operation, path, [3, 4, 5]]]}
        bridge = Mock(command=AsyncMock(return_value={"state": "hosting", "map": OBSERVATORY, "pawn": pawn,
                                                       "ack": {"message": operation}}))
        control, playback = Mock(), Playback()
        self.assertIs(await playback.sync(bridge, control, game, frame, epoch, session), game)
        await playback.sync(bridge, control, game, frame, epoch, session)
        bridge.command.assert_awaited_once_with(
            RESIDENT_PLAY, OBSERVATORY, epoch, f"{session}@{save}@{pawn}", f"{operation}|pickup|{path}|3|4|5",
            timeout=.18, update_status=False, skip_if_busy=True)
        control.event.assert_called_once_with("native_pickup_sound_played", operation_id=operation, map=OBSERVATORY)

    async def test_resident_cash_coalesces_commit_reply_and_world_snapshot(self):
        from tools.silverfish.authored_cash import SMALL_STACK

        epoch, operation, session, save = (letter * 32 for letter in "abcd")
        path, pawn = SMALL_STACK.class_path, "Player_FP_C exact-local-guest"
        game = {"state": "connected", "map": OBSERVATORY, "save_scope": save,
                "native_resident_guest_status": True, "pawns": {"local": {"name": pawn}}}
        frame = {"map": OBSERVATORY, "epoch": epoch, "cues": [[operation, path, None]], "cash": {operation: 45}}
        dispatched, accepted = asyncio.Event(), asyncio.Event()

        async def local_command(*args, **kwargs):
            dispatched.set()
            await accepted.wait()
            return {"state": "connected", "map": OBSERVATORY, "pawn": pawn, "ack": {"message": operation}}

        bridge, control, playback = Mock(command=AsyncMock(side_effect=local_command)), Mock(), Playback()
        await playback.sync(bridge, control, game, {**frame, "cash": {operation: 200}}, epoch, session)
        bridge.command.assert_not_awaited()
        async with asyncio.TaskGroup() as tasks:
            tasks.create_task(playback.sync(bridge, control, game, frame, epoch, session))
            await dispatched.wait()
            duplicate = tasks.create_task(playback.sync(bridge, control, game, frame, epoch, session))
            await asyncio.sleep(0)
            accepted.set()
        self.assertIs(duplicate.result(), game)
        await playback.sync(bridge, control, game, frame, epoch, session)
        bridge.command.assert_awaited_once_with(
            RESIDENT_CASH, OBSERVATORY, epoch, f"{session}@{save}@{pawn}", f"{operation}|{path}|45",
            timeout=.18, update_status=False, skip_if_busy=True)
        control.event.assert_called_once_with("native_cash_popup_queued", operation_id=operation,
                                              map=OBSERVATORY, amount=45)

    async def test_claim_reply_and_snapshot_share_one_in_flight_cash_notice(self):
        from tools.silverfish.authored_cash import SMALL_STACK

        epoch, operation = "a" * 32, "b" * 32
        path = SMALL_STACK.class_path
        game = {"state": "connected", "map": OBSERVATORY}
        frame = {"map": OBSERVATORY, "epoch": epoch, "cues": [[operation, path, None]], "cash": {operation: 45}}
        dispatched, accepted = asyncio.Event(), asyncio.Event()

        async def local_command(*args, **kwargs):
            dispatched.set()
            await accepted.wait()
            return {"ack": {"message": operation}}

        bridge, control, playback = Mock(command=AsyncMock(side_effect=local_command)), Mock(), Playback()
        async with asyncio.TaskGroup() as tasks:
            tasks.create_task(playback.sync(bridge, control, game, frame, epoch, "host"))
            await dispatched.wait()
            duplicate = tasks.create_task(playback.sync(bridge, control, game, frame, epoch, "host"))
            await asyncio.sleep(0)
            accepted.set()
        self.assertIs(duplicate.result(), game)
        bridge.command.assert_awaited_once_with(COMMAND, OBSERVATORY, epoch, f"{operation}|{path}|cash|45", timeout=1.5)
        control.event.assert_called_once_with("native_cash_popup_queued", operation_id=operation, map=OBSERVATORY, amount=45)

    async def test_committed_cash_reuses_the_stock_widget_at_any_distance_on_the_guest(self):
        from tools.silverfish.authored_cash import SMALL_STACK

        epoch, operation = "a" * 32, "b" * 32
        host = {"state": "hosting", "map": OBSERVATORY,
                "pawns": {"local": {"name": "host pawn", "location": [0, 0, 0]}}}
        game = {"state": "connected", "map": OBSERVATORY,
                "pawns": {"local": {"name": "guest pawn", "location": [10000, 0, 0]}}}
        notices = PickupAudio()
        path = SMALL_STACK.class_path
        notices.append(host, epoch, "host pawn", operation, path, amount=45)
        frame = notices.frame(host, epoch, operation=operation)
        self.assertEqual(frame["cash"], {operation: 45})
        sender = Playback()
        self.assertEqual(sender.prepare(host, frame, epoch, "host")[0], [f"{operation}|{path}|0|0|0"])

        bridge = Mock(command=AsyncMock(return_value={**game, "ack": {"message": operation}}))
        control, receiver = Mock(), Playback()
        await receiver.sync(bridge, control, game, {**frame, "cash": {operation: 200}}, epoch, "host")
        bridge.command.assert_not_awaited()
        for _ in range(2):
            await receiver.sync(bridge, control, game, frame, epoch, "host")
        bridge.command.assert_awaited_once_with(
            COMMAND, OBSERVATORY, epoch, f"{operation}|{path}|0|0|0|45", timeout=1.5)
        control.event.assert_called_once_with("native_cash_popup_queued", operation_id=operation, map=OBSERVATORY, amount=45)

    async def test_cash_notice_survives_missing_positions_and_the_sound_window(self):
        from tools.silverfish.authored_cash import SMALL_STACK

        epoch, positioned, unpositioned, sound = (letter * 32 for letter in "abcd")
        path = SMALL_STACK.class_path
        host = {"state": "hosting", "map": OBSERVATORY,
                "pawns": {"local": {"name": "host pawn", "location": [0, 0, 0]}}}
        guest = {"state": "connected", "map": OBSERVATORY}
        cues = PickupAudio()
        with patch("tools.silverfish.native_pickup_audio.time.monotonic") as clock:
            clock.return_value = 100
            cues.append(host, epoch, "host pawn", positioned, path, amount=45)
            cues.append(host, epoch, "guest pawn", unpositioned, path, amount=40)
            cues.append(host, epoch, "host pawn", sound, path)
            self.assertEqual(Playback().prepare(guest, cues.frame(host, epoch), epoch, "host")[0],
                             [f"{positioned}|{path}|cash|45", f"{unpositioned}|{path}|cash|40"])
            clock.return_value = 103
            frame = cues.frame(host, epoch)
            self.assertEqual(frame["cues"], [[positioned, path, None], [unpositioned, path, None]])
            self.assertEqual(Playback().prepare(host, frame, epoch, "host"), ([], {}))
            self.assertEqual(Playback().prepare(guest, frame, "e" * 32, "host"), ([], {}))
            clock.return_value = 109
            self.assertIsNone(cues.frame(host, epoch))

        guest = {**host, "state": "connected"}
        bridge = Mock(command=AsyncMock(return_value={"ack": {"message": f"{positioned},{unpositioned}"}}))
        control, receiver = Mock(), Playback()
        for _ in range(2):
            self.assertIs(await receiver.sync(bridge, control, guest, frame, epoch, "host"), guest)
        bridge.command.assert_awaited_once_with(
            COMMAND, OBSERVATORY, epoch, f"{positioned}|{path}|cash|45", f"{unpositioned}|{path}|cash|40",
            timeout=1.5)
        self.assertEqual(control.event.call_args_list, [
            call("native_cash_popup_queued", operation_id=positioned, map=OBSERVATORY, amount=45),
            call("native_cash_popup_queued", operation_id=unpositioned, map=OBSERVATORY, amount=40),
        ])

    def test_cash_and_sound_bursts_cannot_evict_each_other(self):
        from tools.silverfish.authored_cash import SMALL_STACK

        epoch, sound, cash = (letter * 32 for letter in "abc")
        item = "/Game/Classes/Items/Item_Bandage.Item_Bandage_C"
        pawn = "host pawn"
        game = {"state": "hosting", "map": OBSERVATORY,
                "pawns": {"local": {"name": pawn, "location": [0, 0, 0]}}}
        cues = PickupAudio()
        with patch("tools.silverfish.native_pickup_audio.time.monotonic") as clock:
            clock.return_value = 100
            cues.append(game, epoch, pawn, cash, SMALL_STACK.class_path, amount=45)
            for index in range(1, 18):
                cues.append(game, epoch, pawn, f"{index:032x}", item)
            frame = cues.frame(game, epoch)
            self.assertEqual(frame.get("cash"), {cash: 45})
            self.assertEqual(len(frame["cues"]), 17)
            self.assertEqual(cues.frame(game, epoch, operation=cash)["cues"],
                             [[cash, SMALL_STACK.class_path, [0, 0, 0]]])

            clock.return_value = 101
            cues.append(game, epoch, pawn, sound, item)
            for index in range(18, 35):
                cues.append(game, epoch, pawn, f"{index:032x}", SMALL_STACK.class_path, amount=45)
            self.assertEqual(cues.frame(game, epoch, operation=sound)["cues"], [[sound, item, [0, 0, 0]]])
            self.assertEqual(len(cues.frame(game, epoch)["cash"]), 16)

            clock.return_value = 103.5
            frame = cues.frame(game, epoch)
            self.assertEqual(len(frame["cues"]), 16)
            self.assertTrue(all(location is None for _, _, location in frame["cues"]))
            clock.return_value = 109
            self.assertIsNone(cues.frame(game, epoch))

    async def test_mixed_pickup_batches_respect_both_native_command_limits(self):
        from tools.silverfish.authored_cash import SMALL_STACK

        epoch, session, save = (letter * 32 for letter in "abc")
        pawn = "Player_FP_C local guest"
        game = {"state": "connected", "map": OBSERVATORY, "save_scope": save,
                "native_resident_guest_status": True, "pawns": {"local": {"name": pawn, "location": [0, 0, 0]}}}
        item = "/Game/Classes/Items/Item_Bandage.Item_Bandage_C"
        cash = {f"{index:032x}": 45 for index in range(1, 17)}
        sounds = [f"{index:032x}" for index in range(17, 33)]
        frame = {"map": OBSERVATORY, "epoch": epoch, "cash": cash,
                 "cues": [[identity, SMALL_STACK.class_path, None] for identity in cash]
                 + [[identity, item, [0, 0, 0]] for identity in sounds]}

        async def local_command(_command, _area, _epoch, _scope, *args, **kwargs):
            message = ",".join(arg.split("|", 1)[0] for arg in args)
            return {"state": "connected", "map": OBSERVATORY, "pawn": pawn, "ack": {"message": message}}

        bridge, control, playback = Mock(command=AsyncMock(side_effect=local_command)), Mock(), Playback()
        for _ in range(3):
            await playback.sync(bridge, control, game, frame, epoch, session)
        commands = [command.args for command in bridge.command.await_args_list]
        self.assertEqual([(command[0], len(command[4:])) for command in commands],
                         [(RESIDENT_CASH, 8), (RESIDENT_PLAY, 16), (RESIDENT_CASH, 8)])
        self.assertCountEqual([arg.split("|", 1)[0] for command in commands for arg in command[4:]],
                              [*cash, *sounds])

        legacy = Playback()
        for expected in (list(cash), sounds, []):
            args, asked = legacy.prepare(game, frame, epoch, session)
            self.assertEqual(list(asked), expected)
            self.assertEqual(len(args), len(expected))
            legacy.acknowledge(control, OBSERVATORY, asked, ",".join(asked))

    async def test_delayed_cash_reply_cannot_reopen_the_previous_visit(self):
        from tools.silverfish.authored_cash import SMALL_STACK

        old_epoch, new_epoch, session, save, cash, old_sound, new_sound = (letter * 32 for letter in "abcdef0")
        pawn = "Player_FP_C local guest"
        game = {"state": "connected", "map": OBSERVATORY, "save_scope": save,
                "native_resident_guest_status": True, "pawns": {"local": {"name": pawn, "location": [0, 0, 0]}}}
        item = "/Game/Classes/Items/Item_Bandage.Item_Bandage_C"
        old_frame = {"map": OBSERVATORY, "epoch": old_epoch, "cash": {cash: 45},
                     "cues": [[cash, SMALL_STACK.class_path, None], [old_sound, item, [0, 0, 0]]]}
        new_frame = {"map": OBSERVATORY, "epoch": new_epoch, "cues": [[new_sound, item, [0, 0, 0]]]}
        dispatched, accepted = asyncio.Event(), asyncio.Event()

        async def local_command(command, _area, _epoch, _scope, arg, **kwargs):
            if command == RESIDENT_CASH:
                dispatched.set()
                await accepted.wait()
            return {"state": "connected", "map": OBSERVATORY, "pawn": pawn,
                    "ack": {"message": arg.split("|", 1)[0]}}

        bridge, control, playback = Mock(command=AsyncMock(side_effect=local_command)), Mock(), Playback()
        async with asyncio.TaskGroup() as tasks:
            tasks.create_task(playback.sync(bridge, control, game, old_frame, old_epoch, session))
            await asyncio.wait_for(dispatched.wait(), timeout=1)
            await playback.sync(bridge, control, game, new_frame, new_epoch, session)
            accepted.set()
        await playback.sync(bridge, control, game, new_frame, new_epoch, session)
        self.assertEqual([(entry.args[0], entry.args[2]) for entry in bridge.command.await_args_list],
                         [(RESIDENT_CASH, old_epoch), (RESIDENT_PLAY, new_epoch)])
        control.event.assert_called_once_with("native_pickup_sound_played", operation_id=new_sound, map=OBSERVATORY)

    async def test_committed_sound_uses_claimant_position_and_is_not_replayed(self):
        epoch = "a" * 32
        claim = "b" * 32
        item = "/Game/Classes/Weapons/Wep_LightPistol.Wep_LightPistol_C"
        host = {"state": "hosting", "map": OBSERVATORY, "pawns": {
            "local": {"name": "host pawn", "location": [100, 200, 42]},
            "guest": {"name": "exact guest pawn", "location": [250, 210, 44]},
        }}
        cues = PickupAudio()
        cues.append(host, epoch, "not a participant", claim, item)
        self.assertIsNone(cues.frame(host, epoch))
        cues.append(host, epoch, "exact guest pawn", claim, item)
        frame = cues.frame(host, epoch)
        self.assertEqual(frame["cues"], [[claim, item, [250, 210, 44]]])
        self.assertEqual(cues.frame(host, epoch, operation=claim), frame)
        self.assertIsNone(cues.frame(host, epoch, operation="c" * 32))
        self.assertIsNone(cues.frame(host, "c" * 32))

        game = {**host, "state": "connected"}
        bridge, control = Mock(), Mock()
        bridge.command = AsyncMock(return_value={**game, "ack": {"message": claim}})
        receiver = Playback()
        await receiver.sync(bridge, control, game, frame, epoch, "host-session")
        await receiver.sync(bridge, control, game, frame, epoch, "host-session")
        bridge.command.assert_awaited_once_with(
            COMMAND, OBSERVATORY, epoch, f"{claim}|{item}|250|210|44", timeout=1.5)
        control.event.assert_called_once_with("native_pickup_sound_played", operation_id=claim, map=OBSERVATORY)

        bridge.command.reset_mock()
        distant = {**game, "pawns": {"local": {"location": [5000, 210, 44]}}}
        await Playback().sync(bridge, control, distant, frame, epoch, "host-session")
        bridge.command.assert_not_awaited()

        with patch("tools.silverfish.native_pickup_audio.time.monotonic", return_value=10**12):
            self.assertIsNone(cues.frame(host, epoch))

    async def test_unacknowledged_sound_can_retry(self):
        epoch, claim = "a" * 32, "b" * 32
        item = "/Game/Classes/Items/Item_CannedBeans.Item_CannedBeans_C"
        frame = {"map": OBSERVATORY, "epoch": epoch, "cues": [[claim, item, [0, 0, 0]]]}
        game = {"state": "connected", "map": OBSERVATORY,
                "pawns": {"local": {"location": [0, 0, 0]}}}
        bridge, control = Mock(), Mock()
        bridge.command = AsyncMock(side_effect=[TimeoutError(), {**game, "ack": {"message": claim}}])
        receiver = Playback()
        for _ in range(3):
            await receiver.sync(bridge, control, game, frame, epoch, "host-session")
        self.assertEqual(bridge.command.await_count, 2)
        self.assertEqual(control.event.call_args.args[0], "native_pickup_sound_played")


class HostPickupPresentationTests(unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        self.projection_epoch = "a" * 32
        self.identity = "b" * 32
        self.audio_epoch = "c" * 32
        self.operation = "d" * 32
        self.guid = "A" * 32
        self.item = "/Game/Classes/Items/Item_CannedBeans.Item_CannedBeans_C"
        self.crate = "the selected stock container"
        self.game = {"state": "hosting", "map": OBSERVATORY, loot.PRESENTATION: True,
                     "pawns": {"local": {"name": "host", "location": [0, 0, 0]}}}
        self.cues, self.playback, self.control = PickupAudio(), Playback(), Mock(generation="host-session")
        self.cues.append(self.game, self.audio_epoch, "host", self.operation, self.item)
        self.host = Mock(last_game=self.game, pickup_audio=self.cues, pickup_playback=self.playback,
                         control=self.control, zone_epoch=self.audio_epoch)
        self.projection = loot.Projection()
        self.projection.epoch = self.projection_epoch
        self.projection.items[self.identity] = loot.Item(
            self.identity, self.item, {}, loot.CRATE_CLAIM, f"{self.guid}@{self.crate}", 1)
        self.result = {"native_loot_claim": {"claimed_by": "host", "class_path": self.item, "guid": self.guid},
                       "native_loot_crate": self.crate}
        self.bridge = Mock(local_bridge=object(), command=AsyncMock())
        self.args = f"{self.operation}|{self.item}|0|0|0"
        self.played = call("native_pickup_sound_played", operation_id=self.operation, map=OBSERVATORY)
        self.batch = call(loot.PRESENT_CLAIM, self.projection_epoch, self.identity, OBSERVATORY,
                          self.audio_epoch, self.args, timeout=3)

    async def retire(self):
        self.host.last_game = await self.projection.present_host_claim(
            self.host, self.bridge, (self.projection_epoch, self.identity), self.operation, self.result)
        self.assertNotIn(self.identity, self.projection.items)
        self.assertIn(self.identity, self.projection.retired)

    async def pending_sound(self):
        game = self.host.last_game
        await self.playback.sync(self.bridge, self.control, game, self.cues.frame(game, self.audio_epoch),
                                 self.audio_epoch, self.control.generation)

    async def test_host_batch_preserves_network_cue_and_avoids_local_replay(self):
        self.bridge.command.return_value = {**self.game, "ack": {"message": f"retired|{self.operation}"}}
        await self.retire()
        await self.pending_sound()
        self.assertEqual(self.bridge.command.await_args_list, [self.batch])
        self.assertEqual(self.control.event.call_args_list, [self.played])
        self.assertEqual(self.cues.frame(self.game, self.audio_epoch)["cues"][0][0], self.operation)

    async def test_local_preview_is_not_replayed_and_other_seats_still_get_the_cue(self):
        target = f"world-loot:{self.projection_epoch}:{self.identity}:42"
        self.assertEqual(loot.target_parts(target + ":heard"), loot.target_parts(target))
        self.assertIsNone(loot.target_parts(target.rsplit(":", 1)[0] + ":heard"))
        self.bridge.command.return_value = {"ack": {"message": "stock world loot retired"}}
        self.playback.remember_preview(self.control, OBSERVATORY, self.audio_epoch,
                                       self.control.generation, self.operation)
        await self.retire()
        await self.pending_sound()
        self.bridge.command.assert_awaited_once_with(loot.RETIRE, self.projection_epoch, self.identity, timeout=3)
        self.assertEqual(self.control.event.call_args_list, [self.played])
        frame = self.cues.frame(self.game, self.audio_epoch)
        guest = Playback()
        args, _ = guest.prepare(self.game, frame, self.audio_epoch, "guest-session")
        self.assertEqual(args, [self.args])
        args, _ = self.playback.prepare(self.game, frame, self.audio_epoch, "new-session")
        self.assertEqual(args, [self.args])

    async def test_short_retirement_receipts_remove_only_the_verified_item(self):
        other = "c" * 32
        game = dict(self.game, **{loot.KEY: {self.identity: {}, other: {}}})
        self.host.last_game = game
        self.bridge.command.return_value = {"ack": {"message": f"retired|{self.operation}"}}
        await self.retire()
        self.assertEqual(self.host.last_game, dict(game, **{loot.KEY: {other: {}}}))
        self.assertIn(self.identity, game[loot.KEY])
        self.assertEqual(self.control.event.call_args_list, [self.played])

        self.bridge.command.return_value = {"ack": {"message": "stock world loot retired"}}
        result = await self.projection.retire_claim(self.bridge, game, (self.projection_epoch, self.identity))
        self.assertEqual(result, self.host.last_game)
        self.bridge.command.return_value = {"ack": {"message": "unexpected proof"}}
        with self.assertRaisesRegex(RuntimeError, "did not verify retirement"):
            await self.projection.retire_claim(self.bridge, game, (self.projection_epoch, self.identity))

    async def test_retirement_failure_still_acknowledges_stock_sound(self):
        self.bridge.command.return_value = {
            **self.game, loot.KEY: {self.identity: {}},
            "ack": {"message": f"world_loot_retirement_pending|{self.operation}"}}
        await self.retire()
        await self.pending_sound()
        self.assertEqual(self.bridge.command.await_args_list, [self.batch])
        self.assertEqual(self.control.event.call_args_list, [
            self.played, call("native_world_loot_retirement_deferred", reason="world_loot_retirement_pending")])

    async def test_missing_loaded_sound_uses_regular_playback(self):
        self.bridge.command.side_effect = [
            {**self.game, "ack": {"message": "retired|"}},
            {**self.game, "ack": {"message": self.operation}},
        ]
        await self.retire()
        await self.pending_sound()
        self.assertEqual(self.bridge.command.await_args_list, [
            self.batch, call(COMMAND, OBSERVATORY, self.audio_epoch, self.args, timeout=1.5)])
        self.assertEqual(self.control.event.call_args_list, [self.played])

    async def test_unavailable_bridge_batch_keeps_the_normal_retirement(self):
        self.bridge.local_bridge = None
        self.bridge.command.return_value = self.game
        await self.retire()
        self.bridge.command.assert_awaited_once_with(loot.RETIRE, self.projection_epoch, self.identity, timeout=3)
        self.control.event.assert_not_called()

    async def test_unconfirmed_batch_leaves_retirement_and_sound_recoverable(self):
        self.bridge.command.side_effect = [TimeoutError("receipt timed out"),
                                           {**self.game, "ack": {"message": self.operation}}]
        await self.retire()
        await self.pending_sound()
        self.assertEqual(self.bridge.command.await_args_list, [
            self.batch, call(COMMAND, OBSERVATORY, self.audio_epoch, self.args, timeout=1.5)])
        self.assertEqual(self.control.event.call_args_list, [
            call("native_world_loot_retirement_deferred", reason="receipt timed out"), self.played])

    async def test_older_lua_keeps_the_normal_retirement(self):
        del self.game[loot.PRESENTATION]
        self.bridge.command.return_value = self.game
        await self.retire()
        self.bridge.command.assert_awaited_once_with(loot.RETIRE, self.projection_epoch, self.identity, timeout=3)
        self.control.event.assert_not_called()

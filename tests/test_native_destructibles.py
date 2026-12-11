import asyncio
import time
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import AsyncMock, Mock, patch

from tools.silverfish import (
    native_anomaly_effects, native_destructibles, native_drum_fire, native_exit_walls, native_loot, native_stock_switch,
    runtime, service,
)
from tools.silverfish.local_bridge import LocalCommandDeferred
from tools.silverfish.native_destructibles import Playback, RESIDENT_COMMAND, resident_reply, valid_roster
from tools.silverfish.travel import CROSSROADS, OBSERVATORY


class DestructiblesTests(unittest.IsolatedAsyncioTestCase):
    async def test_persistent_world_views_reapply_after_a_stock_rejoin_with_the_same_pawn_name(self):
        session, epoch, save = "a" * 32, "b" * 32, "c" * 32
        pawn = "Player_FP_C guest"
        visit = session, epoch, CROSSROADS, pawn
        room = "/Coop-Pack/Maps/Warehouse.Warehouse:PersistentLevel"
        door = ("stream:BasicDoor_Master_C /Game/Classes/Maps/Maps_OverWorld/CrossRoads_Office."
                "CrossRoads_Office:PersistentLevel.BasicDoor_Master_C_7")
        actor = "Prop_TV_01_C " + room + ".Prop_TV_01_C_1"
        device = {"powered": True, "media": "TV.mov", "angles": [0, 0, 0], "panel": "-", "lights": {},
                  native_stock_switch.OBSERVED: 4, native_stock_switch.MEDIA_ORIGIN: 1000}
        frame = {"map": CROSSROADS, "epoch": epoch}
        connected = {**frame, "state": "connected", "sequence": 10, "save_scope": save}

        def connected_client(ack):
            bridge = SimpleNamespace(command=AsyncMock(return_value=ack))
            client = service.Client(Mock(), SimpleNamespace(address=("127.0.0.1", 7780)),
                                    {"native_zones": True}, bridge)
            client.host_session, client.zone_epoch, client.expected_zone = visit[:3]
            client.stock_interaction_scope = Mock(return_value=visit)
            client.gameplay_seen = time.monotonic()
            client._complete_game_link(connected)
            return client, bridge.command

        receipt = {"map": CROSSROADS, "epoch": epoch}
        cases = (
            (Playback().project_resident, {**frame, "actors": [], "retired": [room + ".Plank_C_1"]},
             {"native_destructible_view": receipt}),
            (native_anomaly_effects.AcidPoolPlayback().project_resident, {**frame, "actors": ["AcidPool_BP_C_1:f"]},
             {native_anomaly_effects.ACID_POOL_VIEW: receipt}),
            (native_drum_fire.ResidentPlayback().project, {**frame, "revision": 1, "fields": []},
             {native_drum_fire.VIEW: receipt}),
            (native_exit_walls.Playback().project, {**frame, "shapes": "0,0,0,100,100,100,0,0,0"},
             {native_exit_walls.KEY: True}),
            (native_loot.CrateUnlockView().project, {"visit": epoch, "actors": [door]},
             {native_loot.CRATE_UNLOCKS: [door]}),
        )
        for project, data, ack in cases:
            with self.subTest(view=type(project.__self__).__name__):
                client, command = connected_client(ack)
                await project(client, data, visit)
                client.stock_interaction_scope.return_value = None
                await project(client, data, visit)
                client.stock_interaction_scope.return_value = visit
                await project(client, data, visit)
                self.assertEqual(command.await_count, 1)

                client._complete_game_link({**connected, "sequence": 12})

                def late_reply(*args, **options):
                    client._complete_game_link({**connected, "sequence": 14})
                    return ack

                command.side_effect = late_reply
                await project(client, data, visit)
                self.assertEqual(command.await_count, 2)
                command.side_effect = None
                await project(client, data, visit)
                await project(client, data, visit)
                self.assertEqual(command.await_count, 3)

        with self.subTest(view="media"):
            switch = native_stock_switch.GuestView()
            switch.note_media_clock({"zone": CROSSROADS, "zone_epoch": epoch, native_stock_switch.MEDIA_CLOCK: 1400},
                                    time.monotonic())
            before = {**connected, runtime.NATIVE_RESIDENT_GUEST_STATUS: True,
                      native_stock_switch.KEY: {actor: device}, "pawns": {"local": {"name": pawn}}}
            client, command = connected_client({**before, "sequence": 20, service.native_stock_door.LOCAL_SCOPE: pawn})
            client._complete_game_link(before)
            media_frame = {**frame, "switches": {actor: device}}
            client.last_game = await switch.project_resident(client, media_frame)
            await switch.project_resident(client, media_frame)
            command.assert_awaited_once()
            client._complete_game_link({**before, "sequence": 20})
            await switch.project_resident(client, media_frame)
            self.assertEqual(command.await_count, 2)

    def test_stream_actor_needs_its_exact_scope_marker(self):
        level = "/Coop-Pack/Maps/Dock-Instance.Red-Dock:PersistentLevel"
        persistent = "Mod-Plank_C_1"
        actor = level + "." + persistent
        self.assertTrue(valid_roster(["Plank_C_1"]))
        self.assertTrue(valid_roster([level, actor, persistent]))
        self.assertTrue(valid_roster([level, "Plank_C_1"]))
        self.assertFalse(valid_roster([actor, "Plank_C_1"]))
        self.assertFalse(valid_roster([level, level.replace("Red-Dock", "Other-Dock") + ".Plank_C_1"]))
        self.assertFalse(valid_roster([level, level]))
        self.assertFalse(valid_roster(["-"]))
        self.assertFalse(valid_roster([level, level + ".-"]))
        self.assertFalse(valid_roster([level, level + "." + "x" * 97]))
        self.assertFalse(valid_roster([persistent, persistent + ".Other-Plank"]))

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
                                         "-", timeout=.35, update_status=False, skip_if_busy=True)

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

    async def test_late_guest_gets_broken_streamed_room_after_host_streams_it_out(self):
        store = Mock(status=Mock(return_value={"world": {}}), character_names=Mock(return_value={}))
        host = service.Host(store, Mock(generation="a" * 32),
                            "build", None, "127.0.0.1", 0, False, None,
                            native_backend="cpp", native_events=False, native_guest=True, native_zones=True)
        host.roles = lambda: {"host": "host", "guest": "late-scout"}
        pawn = "Player_FP_C guest"
        host.native_recipients = lambda: {"late-scout": {"connected": True, "pawn": pawn}}
        host.game_link_connected = Mock(return_value=True)
        transport = Mock(spec=service.link.HostLink)
        room = "/CoopPack/Maps/Warehouse.Warehouse:PersistentLevel"
        plank = room + ".Plank_C_1"
        persistent = "Plank_C_1"
        key = native_destructibles.KEY
        world = {"state": "hosting", "map": OBSERVATORY, service.NATIVE_RESIDENT_HOST_STATUS: True}

        def observe(roster):
            host.last_seen = time.monotonic()
            host.last_game = {**world, **({key: roster} if roster is not None else {})}
            host.publish_gameplay_change(transport)

        observe([room, plank, persistent])
        observe([room, persistent])
        crowded = [f"Plank_C_{i:03}" for i in range(512)]
        observe(crowded)
        save = "d" * 32
        visit = host.control.generation, host.zone_epoch, OBSERVATORY, pawn
        command = AsyncMock(return_value={"native_destructible_view": {"map": OBSERVATORY, "epoch": host.zone_epoch}})
        guest = SimpleNamespace(last_game={"save_scope": save}, bridge=SimpleNamespace(command=command),
                                stock_interaction_scope=lambda: visit)
        playback = Playback()
        extra = native_destructibles.OVERFLOW_KEY
        gameplay = host.snapshot_for_guest("late-guest-id", "guest")["gameplay"]
        self.assertEqual(gameplay[key]["actors"], crowded)
        self.assertEqual(gameplay[extra]["actors"], [room])
        for malformed in (
            {**gameplay[extra], "epoch": "f" * 32},
            {**gameplay[extra], "actors": [plank]},
            {**gameplay[extra], "actors": [persistent]},
            {**gameplay[extra], "actors": [room, crowded[0]]},
        ):
            await playback.project_resident(guest, gameplay[key], visit, overflow=malformed)
        await playback.project_resident(guest, {**gameplay[key], "actors": [room, persistent]}, visit,
                                        overflow=gameplay[extra])
        command.assert_not_awaited()
        for _ in range(2):
            await playback.project_resident(guest, gameplay[key], visit, overflow=gameplay[extra])
        command.assert_awaited_once_with(RESIDENT_COMMAND, OBSERVATORY, *visit[:2], save, pawn, "@",
                                         catalog_body=f"{'|'.join(crowded)}\n{room}\n".encode("ascii"),
                                         timeout=.35, update_status=False, skip_if_busy=True)

        observe([persistent])
        after_unload = host.snapshot_for_guest("late-guest-id", "guest")["gameplay"]
        self.assertEqual(after_unload[key]["actors"], [room, persistent])
        self.assertNotIn(extra, after_unload)
        observe(None)
        command.reset_mock()
        frame = host.snapshot_for_guest("late-guest-id", "guest")["gameplay"][key]
        self.assertEqual(frame["actors"], [room, persistent])
        await playback.project_resident(guest, frame, visit)
        command.assert_awaited_once_with(RESIDENT_COMMAND, OBSERVATORY, *visit[:2], save, pawn,
                                         f"{room}|{persistent}", timeout=.35, update_status=False, skip_if_busy=True)

        observe([room, plank, persistent])
        frame = host.snapshot_for_guest("late-guest-id", "guest")["gameplay"][key]
        self.assertEqual(frame["actors"], [room, plank, persistent])
        await playback.project_resident(guest, frame, visit)
        self.assertEqual(command.await_args.args[-1], f"{room}|{plank}|{persistent}")

        host.zone_epoch = "f" * 32
        observe([persistent])
        frame = host.snapshot_for_guest("late-guest-id", "guest")["gameplay"][key]
        self.assertEqual(frame["actors"], [persistent])

    async def test_late_join_receives_exact_retirement_without_covering_an_unseen_room(self):
        store = Mock(status=Mock(return_value={"world": {}}), character_names=Mock(return_value={}))
        host = service.Host(store, Mock(generation="a" * 32),
                            "build", None, "127.0.0.1", 0, False, None,
                            native_backend="cpp", native_events=False, native_guest=True, native_zones=True)
        host.roles = lambda: {"host": "host", "guest": "late-scout"}
        pawn = "Player_FP_C guest"
        host.native_recipients = lambda: {"late-scout": {"connected": True, "pawn": pawn}}
        host.game_link_connected = Mock(return_value=True)
        transport = Mock(spec=service.link.HostLink)
        room = "/Coop-Pack/Maps/Warehouse.Warehouse:PersistentLevel"
        plank = room + ".Plank_C_1"
        bridge = runtime.Bridge(Path("."), Mock())

        def observe(sequence, roster_line):
            host.last_game = bridge._parse_status(
                f"schema\t1\nseq\t{sequence}\nsession\thost\thosting\t{OBSERVATORY}\t0\t0\n"
                + roster_line, cache=False)
            host.last_game[service.NATIVE_RESIDENT_HOST_STATUS] = True
            host.last_seen = time.monotonic()
            host.publish_gameplay_change(transport)

        persistent = "Plank_C_1"
        observe(1, f"native-destructible-roster\t{OBSERVATORY}\t{persistent}\t{plank}\n")
        observe(2, "")
        key = native_destructibles.KEY
        frame = host.snapshot_for_guest("late-guest-id", "guest")["gameplay"][key]
        self.assertEqual(frame["actors"], [persistent])
        self.assertEqual(frame["retired"], [plank])

        save = "d" * 32
        visit = host.control.generation, host.zone_epoch, OBSERVATORY, pawn
        command = AsyncMock(return_value={"native_destructible_view": {"map": OBSERVATORY, "epoch": host.zone_epoch}})
        guest = SimpleNamespace(last_game={"save_scope": save}, bridge=SimpleNamespace(command=command),
                                stock_interaction_scope=lambda: visit)
        playback = Playback()
        for invalid in ([room], [persistent], [plank, plank]):
            await playback.project_resident(guest, {**frame, "retired": invalid}, visit)
        command.assert_not_awaited()
        for _ in range(2):
            await playback.project_resident(guest, frame, visit)
        command.assert_awaited_once_with(RESIDENT_COMMAND, OBSERVATORY, *visit[:2], save, pawn, "@",
                                         catalog_body=f"{persistent}\n-\n{plank}\n".encode("ascii"),
                                         timeout=.35, update_status=False, skip_if_busy=True)

        observe(3, f"native-destructible-roster\t{OBSERVATORY}\t{room}|{persistent}\t{plank}\n")
        covered = host.snapshot_for_guest("late-guest-id", "guest")["gameplay"][key]
        self.assertEqual(covered["actors"], [room, persistent])
        self.assertNotIn("retired", covered)

        host.zone_epoch = "f" * 32
        observe(4, f"native-destructible-roster\t{OBSERVATORY}\t{persistent}\n")
        self.assertNotIn("retired", host.snapshot_for_guest("late-guest-id", "guest")["gameplay"][key])

    def test_streamed_history_never_publishes_partial_coverage_to_fit_the_roster(self):
        census = native_destructibles.HostRoster()
        epoch = "a" * 32
        game = {"map": OBSERVATORY}
        room = "/CoopPack/Maps/Dock.RedDock:PersistentLevel"
        initial = [room, room + ".Plank_C_1"]
        stock = [f"Plank_C_{i:03}" for i in range(511)]
        key = native_destructibles.KEY
        self.assertEqual(census.observe({**game, key: initial}, epoch), initial)
        self.assertEqual(census.observe({**game, key: stock}, epoch), stock)
        self.assertTrue(valid_roster(stock))

        sparse = ["OtherPlacedPlank_C_1"]
        self.assertEqual(census.observe({**game, key: sparse}, epoch), [*initial, *sparse])
        self.assertEqual(census.observe({**game, key: [room, *sparse]}, epoch), [room, *sparse])
        full = [f"Plank_C_{i:03}" for i in range(512)]
        self.assertEqual(census.observe({**game, key: full}, epoch), full)
        self.assertEqual(census.observe({**game, key: sparse}, epoch), [room, *sparse])
        self.assertEqual(census.observe({**game, key: sparse}, "b" * 32), sparse)

    def test_confirmed_break_survives_room_unload_before_the_next_roster(self):
        bridge = runtime.Bridge(Path("."), Mock())
        census = native_destructibles.HostRoster()
        epoch = "a" * 32
        room = "/CoopPack/Maps/Dock.RedDock:PersistentLevel"
        other_room = "/CoopPack/Maps/Office.Office:PersistentLevel"
        intact, broken = room + ".Plank_C_1", room + ".Plank_C_2"
        unrelated = other_room + ".Plank_C_2"
        initial = sorted((room, intact, broken, other_room, unrelated))

        def observe(sequence, roster, retired=None, *, area=OBSERVATORY, visit=epoch):
            line = f"native-destructible-roster\t{area}\t{roster}"
            if retired is not None:
                line += f"\t{retired}"
            status = bridge._parse_status(
                f"schema\t1\nseq\t{sequence}\nsession\thost\thosting\t{OBSERVATORY}\t0\t0\n{line}\n",
                cache=False)
            return census.observe(status, visit)

        self.assertEqual(observe(1, "|".join(initial)), initial)
        self.assertEqual(observe(2, "-"), initial)
        self.assertEqual(observe(3, "-", other_room), initial)
        self.assertEqual(observe(4, "-", broken, area="/Game/Other"), initial)
        expected = sorted((room, intact, other_room, unrelated))
        self.assertEqual(observe(5, "-", broken), expected)
        self.assertEqual(observe(6, "-"), expected)
        self.assertEqual(observe(7, "|".join(initial), broken), initial)
        self.assertEqual(observe(8, "-", broken, visit="b" * 32), [])

    def test_streamed_history_evicts_whole_oldest_rooms_when_history_is_full(self):
        census = native_destructibles.HostRoster()
        epoch = "a" * 32
        first, second = (f"/CoopPack/Room{i}.Room{i}:PersistentLevel" for i in (1, 2))
        rooms = ([first, first + ".Plank_C_1"], [second, second + ".Plank_C_2"])
        key = native_destructibles.KEY
        with patch.object(native_destructibles, "_MAX_ACTORS", 3):
            for rows in rooms:
                self.assertEqual(census.observe({"map": OBSERVATORY, key: rows}, epoch), rows)
            self.assertEqual(census.observe({"map": OBSERVATORY, key: []}, epoch), rooms[-1])
            self.assertEqual(tuple(census.streamed), (second,))

    def test_bound_resident_receipt_rejects_stale_epoch_and_error(self):
        nonce, session, epoch, save = ("a" * 32, "b" * 32, "c" * 32, "d" * 32)
        fields = (nonce, RESIDENT_COMMAND, OBSERVATORY, session, epoch, save, "Player_FP_C guest", "-")
        raw = f"native-resident-breakables-reply\t1\t{nonce}\t{OBSERVATORY}\t{epoch}\taccepted\n"
        self.assertEqual(resident_reply(raw, fields), {"native_destructible_view": {"map": OBSERVATORY, "epoch": epoch}})
        with self.assertRaisesRegex(RuntimeError, "another visit"):
            resident_reply(raw.replace(epoch, "0" * 32), fields)
        with self.assertRaisesRegex(RuntimeError, "could not be applied"):
            resident_reply(raw.replace("accepted", "error"), fields)

    async def test_busy_resident_projection_yields_and_applies_the_newest_roster(self):
        session, epoch, save = "a" * 32, "b" * 32, "c" * 32
        visit = session, epoch, OBSERVATORY, "Player_FP_C guest"
        room = "/CoopPack/Maps/Dock.RedDock:PersistentLevel"
        frame = {"map": OBSERVATORY, "epoch": epoch, "actors": [room, room + ".Plank_C_1"]}
        broken = {**frame, "actors": [room]}
        projection = {"native_destructible_view": {"map": OBSERVATORY, "epoch": epoch}}
        ready = asyncio.Event()

        async def command(*args, skip_if_busy=False, **options):
            if not ready.is_set():
                if skip_if_busy:
                    raise LocalCommandDeferred("busy test lane")
                await ready.wait()
            if args[-1].endswith(".Plank_C_1"):
                raise RuntimeError("The old roster could not be applied")
            return projection

        bridge = SimpleNamespace(command=AsyncMock(side_effect=command))
        client = SimpleNamespace(bridge=bridge, last_game={"save_scope": save}, stock_interaction_scope=lambda: visit)
        view = Playback()
        async with asyncio.timeout(.1):
            await view.project_resident(client, frame, visit)
        self.assertIsNone(view.applied)
        ready.set()
        with patch.object(native_destructibles.time, "monotonic", return_value=100.):
            with self.assertRaisesRegex(RuntimeError, "old roster"):
                await view.project_resident(client, frame, visit)
            await view.project_resident(client, frame, visit)
            await view.project_resident(client, broken, visit)
            await view.project_resident(client, broken, visit)
        self.assertEqual(bridge.command.await_count, 3)
        bridge.command.assert_awaited_with(RESIDENT_COMMAND, OBSERVATORY, session, epoch, save, visit[3],
                                           room, timeout=.35, update_status=False, skip_if_busy=True)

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

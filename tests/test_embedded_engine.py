import asyncio
from dataclasses import replace
import os
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import ANY, AsyncMock, Mock, call, patch

from test_title_handoff import ready
from tools.silverfish import embedded_engine as embedded
from tools.silverfish import runtime
from tools.silverfish.native_title_entry import MAP


class GameThreadBridge:
    def __init__(self, directory, process):
        self.directory = directory
        self.process = process
        self.frames = []
        self.commands = []
        self.acknowledgement = 3
        self.blocked = None
        self.local_bridge = None

    async def wait_for(self, condition, timeout=30):
        while self.frames:
            await asyncio.sleep(0)
            frame = self.frames.pop(0)
            if condition(frame):
                return frame
        raise TimeoutError("No qualified advancing frame")

    async def command(self, action, *arguments, timeout):
        self.commands.append((action, arguments, timeout))
        if self.blocked:
            await self.blocked.wait()
        return {"sequence": self.acknowledgement}


class EmbeddedEngineTests(unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        self.work = Path(self.enterContext(TemporaryDirectory())).resolve()
        self.executable = self.work / "stage" / runtime.SHIPPING
        self.executable.parent.mkdir(parents=True)
        self.executable.touch()
        runtime.write_json(self.work / "stage" / "silverfish-coop-stage.json",
                           {"schema": 1, "game_build": "a" * 64})
        self.campaign = self.work / "campaigns" / "Host"
        self.client = self.work / "clients" / "Guest"
        for directory in (self.campaign, self.client):
            self.bridge_path(directory).mkdir(parents=True)
            (directory / "game-user" / "Saved").mkdir(parents=True)
        self.enterContext(patch.object(embedded.EmbeddedEngine, "_used", False))
        self.startup = self.enterContext(patch.object(embedded, "_current_startup"))
        self.startup.return_value = self.process_spec(self.campaign)
        self.bridge_type = self.enterContext(patch.object(runtime, "Bridge", side_effect=self.make_bridge))
        self.frames = [self.frame(1), self.frame(2)]

    def bridge_path(self, directory):
        return directory / "run" / "game-bridge" / ("b" * 32)

    def process_spec(self, directory, *, host=True):
        argv = [str(self.executable), f"-userdir={directory / 'game-user'}"]
        if not host:
            argv.append("-MULTIHOME=127.0.0.1")
        return embedded._Startup(os.getpid(), self.executable, tuple(argv), {
            embedded.BRIDGE_ENV: str(self.bridge_path(directory)),
            embedded.OPT_IN_ENV: "1", "SILVERFISH_COOP_NATIVE_ZONE": "1",
        })

    def frame(self, sequence, directory=None, **receipt):
        directory = directory or self.campaign
        snapshot = ready(sequence)
        snapshot[embedded.STARTUP_KEY] = {
            "map": MAP, "sequence": sequence, "saved_directory": str(directory / "game-user" / "Saved"), **receipt,
        }
        return snapshot

    def make_bridge(self, directory, process):
        bridge = GameThreadBridge(directory, process)
        bridge.frames.extend(self.frames)
        return bridge

    async def host(self, port=28016):
        return await embedded.EmbeddedEngine.acquire(self.work, self.campaign, role="host", internal_port=port,
                                                     required_env={"SILVERFISH_COOP_NATIVE_ZONE": "1"})

    async def test_stock_host_waits_for_the_saved_world_before_resuming(self):
        engine = await self.host()
        engine.bridge.resident_host_native_status = True
        engine.bridge.local_bridge = Mock()
        scope = embedded.native_host_save.SaveScope(engine.profile, "a" * 32)
        engine._save_scope = scope.id
        area = "/CommunityPack/Maps/Shelter"
        slot = embedded.native_host_save.new_slot()
        path = embedded.native_host_save.slot_path(scope, slot)
        path.parent.mkdir(parents=True)
        original = b"GVAS" + bytes(20)
        path.write_bytes(original)
        saved = embedded.native_host_save.record(scope, slot, area)
        resume = call("native-resident-host-resume", scope.id, slot, area, "28016", timeout=18)
        probe = call("native-map-package", area, "register", timeout=3, skip_if_busy=True)

        engine.bridge.command = AsyncMock(return_value={"ack": {"message": "map-package:missing"}})
        with self.assertRaisesRegex(RuntimeError, "campaign map is unavailable"):
            await engine.resume_stock_host(scope, saved)
        self.assertEqual(engine.bridge.command.await_args_list, [probe])
        self.assertIsNone(engine.initial_host_world)

        pawn = f"Player_FP_C {area}.Shelter:PersistentLevel.Player_FP_C_1"
        frame = {"sequence": 6, "mode": "host", "state": "hosting", "map": area, "save_scope": scope.id,
                 "server_connection": False, runtime.NATIVE_RESIDENT_HOST_STATUS: True,
                 "pawns": {"local": {"name": pawn}},
                 "native_host_save": {"state": "restored", "slot": slot, "map": area, "pawn": pawn}}
        engine.bridge.frames = [frame]
        engine.bridge.command = AsyncMock(side_effect=[
            {"ack": {"message": "map-package:unavailable"}},
            {"ack": {"message": "map-package:world"}},
            {"sequence": 5},
        ])
        self.assertEqual(await engine.resume_stock_host(scope, saved), frame)
        self.assertEqual(engine.bridge.command.await_args_list, [probe, probe, resume])
        self.assertEqual(path.read_bytes(), original)

    async def test_native_startup_waits_for_two_samples_and_keeps_command_sequence(self):
        saved = self.campaign / "game-user" / "Saved"
        engine = embedded.EmbeddedEngine(os.getpid(), self.bridge_path(self.campaign), saved, 28016,
                                         session_directory=self.campaign)
        engine._native_title = Mock(read=Mock(side_effect=[(100, ""), None, (101, ""), (102, "")]))
        ordinary = self.frame(7)
        del ordinary[embedded.STARTUP_KEY]
        engine.bridge.snapshot = Mock(return_value=ordinary)
        with patch.object(embedded.native_title_entry, "parse_native_startup", side_effect=lambda seq, _: self.frame(seq)):
            await engine.observe_title()
        self.assertEqual(engine._native_title.read.call_count, 4)
        engine.bridge.acknowledgement = 8
        engine.bridge.frames = [self.frame(9, self.campaign) | {"save_scope": None}]
        self.assertEqual((await engine.release())["sequence"], 9)

    async def test_one_native_process_can_claim_host_then_guest_after_neutral_release(self):
        self.enterContext(patch.dict(os.environ, {
            embedded.SELECTABLE_ROLE_ENV: "1", embedded.INSTALLED_ENV: "1",
            "SILVERFISH_COOP_RESIDENT_TITLE": "1",
        }))
        self.enterContext(patch.object(embedded.LocalStatus, "connect_readonly", return_value=Mock()))
        self.enterContext(patch.object(embedded.NativeTitleStartup, "connect", return_value=Mock()))
        opened = self.enterContext(patch.object(embedded.LocalBridge, "connect_resident"))
        legacy = self.enterContext(patch.object(embedded.LocalBridge, "connect"))
        saved = self.campaign / "game-user" / "Saved"
        scope = embedded.native_host_save.SaveScope(saved.parent, "a" * 32)
        roles = ((embedded.ResidentRole.HOST, "host", runtime.NATIVE_RESIDENT_HOST_STATUS, self.campaign, 28016, 20),
                 (embedded.ResidentRole.GUEST, "guest", runtime.NATIVE_RESIDENT_GUEST_STATUS, self.client, None, 40))
        for role, command, marker, directory, port, first in roles:
            with self.subTest(role=role):
                engine = embedded.EmbeddedEngine(os.getpid(), self.bridge_path(self.campaign), saved, port,
                                                 session_directory=directory, resident_role=role)
                engine.bridge.status_source = "memory"
                neutral = self.frame(first) | {"save_scope": None, runtime.NATIVE_RESIDENT_TITLE_STATUS: True}
                engine.bridge.snapshot = Mock(return_value=neutral)
                engine._native_title.read.side_effect = [(first + 80, ""), (first + 81, "")]
                with patch.object(embedded.native_title_entry, "parse_native_startup",
                                  side_effect=lambda seq, _: self.frame(seq)):
                    await engine.observe_title()
                self.assertEqual(engine.pid, os.getpid())
                self.assertEqual(engine.bridge.resident_host_native_status, role is embedded.ResidentRole.HOST)
                self.assertEqual(engine.bridge.resident_guest_native_status, role is embedded.ResidentRole.GUEST)
                lane = Mock()
                opened.return_value = lane
                engine.attach_local_bridge()
                select_receipt = {"sequence": first + 4, "save_scope": scope.id}
                engine.bridge.command = AsyncMock(side_effect=[select_receipt, {"sequence": first + 6},
                                                               {"sequence": first + 8}])
                engine.bridge.frames = [
                    neutral,
                    self.frame(first + 3) | {"save_scope": None, marker: True},
                    self.frame(first + 5) | {"save_scope": scope.id, marker: True},
                ]
                await engine.select_save_scope(scope)
                engine.bridge.frames = [
                    self.frame(first + 7) | {"save_scope": scope.id, marker: True},
                    self.frame(first + 9) | {"save_scope": None, marker: True},
                    self.frame(first + 8) | {"save_scope": None, runtime.NATIVE_RESIDENT_TITLE_STATUS: True},
                    self.frame(first + 10) | {"save_scope": None, runtime.NATIVE_RESIDENT_TITLE_STATUS: True},
                ]
                self.assertEqual((await engine.release())["sequence"], first + 10)
                self.assertIsNone(engine.bridge.local_bridge)
                lane.close.assert_called_once()
                self.assertEqual(engine.bridge.command.await_args_list, [
                    call(f"native-resident-{command}-select", scope.id),
                    (call("native-resident-guest-return", scope.id, command_id=ANY, timeout=6)
                     if role is embedded.ResidentRole.GUEST else call("native-resident-host-return", scope.id, timeout=12)),
                    call(f"native-resident-{command}-release", scope.id, timeout=12),
                ])
        self.assertEqual(opened.call_args_list, [call(self.executable, embedded.ResidentRole.HOST, 20),
                                                call(self.executable, embedded.ResidentRole.GUEST, 40)])
        legacy.assert_not_called()

    async def test_refused_selectable_role_returns_to_neutral_without_a_legacy_command(self):
        self.enterContext(patch.dict(os.environ, {
            embedded.SELECTABLE_ROLE_ENV: "1", embedded.INSTALLED_ENV: "1",
            "SILVERFISH_COOP_RESIDENT_TITLE": "1",
        }))
        self.enterContext(patch.object(embedded.LocalStatus, "connect_readonly", return_value=Mock()))
        native = Mock(read=Mock(side_effect=[(91, ""), (92, "")]))
        self.enterContext(patch.object(embedded.NativeTitleStartup, "connect", return_value=native))
        self.enterContext(patch.object(embedded.LocalBridge, "connect_resident", return_value=None))
        legacy = self.enterContext(patch.object(embedded.LocalBridge, "connect"))
        saved = self.campaign / "game-user" / "Saved"
        engine = embedded.EmbeddedEngine(os.getpid(), self.bridge_path(self.campaign), saved, 28016,
                                         session_directory=self.campaign, resident_role=embedded.ResidentRole.HOST)
        neutral = {"save_scope": None, runtime.NATIVE_RESIDENT_TITLE_STATUS: True}
        engine.bridge.status_source = "memory"
        engine.bridge.snapshot = Mock(return_value=self.frame(5) | neutral)
        with patch.object(embedded.native_title_entry, "parse_native_startup",
                          side_effect=lambda seq, _: self.frame(seq)):
            await engine.observe_title()
        with self.assertRaisesRegex(RuntimeError, "did not open"):
            engine.attach_local_bridge()
        legacy.assert_not_called()
        engine.bridge.frames = [self.frame(6) | neutral]
        self.assertEqual((await engine.release())["sequence"], 6)
        self.assertEqual(engine.bridge.commands, [])

    async def test_host_acquires_current_process_once_and_releases_through_stock_leave(self):
        engine = await self.host()
        self.assertEqual(engine.pid, os.getpid())
        self.assertIsNone(engine.poll())
        self.assertIs(engine.bridge.process, engine)
        self.assertEqual(engine.bridge.directory, self.bridge_path(self.campaign))
        self.assertEqual(engine.internal_port, 28016)
        self.assertFalse(hasattr(engine, "kill"))
        self.assertFalse(hasattr(engine, "close_job"))
        with self.assertRaisesRegex(RuntimeError, "already used"):
            await self.host()
        engine.bridge.frames.extend([self.frame(3), self.frame(4)])
        with patch.object(runtime, "stop_game", side_effect=AssertionError("Must never stop its own process")):
            self.assertEqual((await engine.release())["sequence"], 4)
        self.assertEqual(engine.bridge.commands, [("leave", (), 12)])
        self.assertEqual(engine.poll(), 0)
        self.assertEqual(engine.returncode, 0)
        with self.assertRaisesRegex(RuntimeError, "not active"):
            await engine.release()
        with self.assertRaisesRegex(RuntimeError, "already used"):
            await self.host()

    async def test_native_creator_waits_for_its_exact_adopted_host_and_save(self):
        engine = await self.host()
        engine.bridge.resident_host_native_status = True
        engine.bridge.local_bridge = Mock()
        scope = embedded.native_host_save.SaveScope(engine.profile, "a" * 32)
        engine._save_scope = scope.id
        token = "4" * 32
        area = "/Game/Classes/Maps/Maps_Dungeons/Tut_Dock_P"
        slot = f"SFCoopLive_{token}"
        save = embedded.native_host_save.directory(scope) / f"{slot}.sav"
        save.parent.mkdir(parents=True)
        save.write_bytes(b"GVAS" + bytes(24))
        editor = {"sequence": 6, "map": embedded._CREATOR_MAP, "save_scope": scope.id,
                  runtime.NATIVE_RESIDENT_HOST_STATUS: True,
                  "native_stock_creator": {"state": "creating", "working_slot": slot}}
        hosted = {**editor, "sequence": 8, "mode": "host", "state": "hosting", "map": area,
                  "server_connection": False, "remote_clients": 0, "pawns": {"local": {
                      "name": f"Player_FP_C {area}.Local",
                      "controller": f"PlayerControler_FP_C {area}.Controller",
                  }}, "native_stock_creator": {"state": "verified", "working_slot": slot, "map": area}}
        engine.bridge.frames = [dict(hosted, save_scope="b" * 32), editor, dict(editor, sequence=7), hosted]
        progress = Mock()
        with patch.object(embedded.uuid, "uuid4", return_value=Mock(hex=token)):
            self.assertEqual(await engine.create_stock_host(scope, on_progress=progress), hosted)
        self.assertEqual(engine.bridge.commands, [("native-resident-host-creator-open", (scope.id, slot, "28016"), 30)])
        progress.assert_called_once_with(editor)
        self.assertEqual(engine.initial_host_world, embedded.InitialHostWorld(area, scope.id, 8))

    async def test_client_requires_its_own_role_and_no_startup_port(self):
        client = self.process_spec(self.client, host=False)
        self.startup.return_value = replace(client, argv=(*client.argv, "-port=28016"))
        with self.assertRaisesRegex(ValueError, "startup network options"):
            await embedded.EmbeddedEngine.acquire(self.work, self.client, role="client")
        self.startup.return_value = client
        self.frames = [self.frame(1, self.client), self.frame(2, self.client)]
        engine = await embedded.EmbeddedEngine.acquire(self.work, self.client, role="client")
        self.assertEqual(engine.bridge.directory, self.bridge_path(self.client))
        self.assertIsNone(engine.internal_port)

    async def test_refuses_wrong_process_executable_or_role_mailbox_before_access(self):
        original = self.startup.return_value
        wrong = self.work / "other.exe"
        wrong.touch()
        cases = (
            replace(original, pid=original.pid + 1),
            replace(original, image=wrong),
            replace(original, argv=(str(wrong), *original.argv[1:])),
            replace(original, environment={**original.environment, embedded.BRIDGE_ENV: str(self.bridge_path(self.client))}),
            replace(original, environment={**original.environment, embedded.OPT_IN_ENV: "0"}),
            replace(original, environment={**original.environment, "SILVERFISH_COOP_NATIVE_ZONE": None}),
        )
        for startup in cases:
            with self.subTest(startup=startup), self.assertRaises(ValueError):
                self.startup.return_value = startup
                await self.host()
        self.bridge_type.assert_not_called()
        self.startup.return_value = original
        with self.assertRaisesRegex(ValueError, "private co-op port"):
            await self.host(0)

    async def test_refuses_ambiguous_or_unbound_network_and_profile_flags(self):
        original = self.startup.return_value
        invalid = (
            (*original.argv, "-UserDir=C:\\Other"),
            (*original.argv, "/port=28016"),
            (*original.argv, '-ini:Something:"Port=28016"'),
            (original.argv[0], f"-userdir={self.client / 'game-user'}", *original.argv[2:]),
            (*original.argv, "-MULTIHOME=0.0.0.0"),
            (*original.argv, "-port=28016"),
            original.argv[:-1],
        )
        for args in invalid:
            with self.subTest(args=args), self.assertRaises(ValueError):
                self.startup.return_value = replace(original, argv=args)
                await self.host()
        self.bridge_type.assert_not_called()

    async def test_resident_title_seat_and_campaign_are_independent(self):
        role = self.campaign
        seat = self.work / "titles" / "Player"
        profile = seat / "game-user"
        (profile / "Saved").mkdir(parents=True)
        source = self.process_spec(role)
        startup = replace(source, argv=(source.argv[0], f"-userdir={profile}"))
        with self.assertRaisesRegex(ValueError, "isolated user directory"):
            embedded._qualify(startup, self.work, role, "host", {})

        flags = {"SILVERFISH_COOP_RESIDENT_TITLE": "1"}
        self.startup.return_value = replace(startup, environment={**startup.environment, **flags})
        self.frames = [self.frame(1, seat), self.frame(2, seat)]
        engine = await embedded.EmbeddedEngine.acquire(
            self.work, role, role="host", internal_port=28016, required_env=flags)
        self.assertEqual(engine.session_directory, role)
        self.assertEqual(engine.profile, profile)
        self.assertEqual(engine.bridge.directory, self.bridge_path(role))

    def test_installed_title_qualifies_the_stock_profile_without_launcher_arguments(self):
        game = Path(self.enterContext(TemporaryDirectory())).resolve()
        image = game / runtime.SHIPPING
        image.parent.mkdir(parents=True)
        image.touch()
        runtime.write_json(game / "silverfish-coop-stage.json", {"schema": 1, "game_build": "b" * 64})
        title = self.work / "titles" / "Player"
        bridge = self.bridge_path(title)
        bridge.mkdir(parents=True)
        profile = self.work / "account" / "SilverFish"
        (profile / "Saved").mkdir(parents=True)
        flags = {embedded.UNIFIED_ENV: "1", embedded.INSTALLED_ENV: "1", "SILVERFISH_COOP_RESIDENT_TITLE": "1"}
        startup = embedded._Startup(os.getpid(), image, (str(image),), {
            **flags, embedded.BRIDGE_ENV: str(bridge), embedded.OPT_IN_ENV: "1",
        })
        with runtime.installed_content(self.work, game), patch.object(embedded, "_stock_profile", return_value=profile):
            self.assertEqual(embedded._qualify(startup, self.work, title, "title", flags), (profile / "Saved", bridge))
            override = replace(startup, argv=(str(image), f"-userdir={self.campaign / 'game-user'}"))
            with self.assertRaisesRegex(ValueError, "stock player directory"):
                embedded._qualify(override, self.work, title, "title", flags)

    async def test_effective_directory_other_than_os_userdir_fails_closed(self):
        self.frames = [self.frame(1, self.client)]
        with self.assertRaisesRegex(ValueError, "effective Unreal save directory"):
            await self.host()
        with self.assertRaisesRegex(RuntimeError, "already used"):
            await self.host()

    @unittest.skipUnless(os.name == "nt", "Uses a Windows directory junction")
    async def test_savegames_junction_is_refused_before_using_the_bridge(self):
        import _winapi

        destination = self.client / "game-user" / "Saved"
        junction = self.campaign / "game-user" / "Saved" / "SaveGames"
        _winapi.CreateJunction(str(destination), str(junction))
        self.addCleanup(junction.rmdir)
        with self.assertRaisesRegex(ValueError, "reparse point"):
            await self.host()
        self.bridge_type.assert_not_called()
        self.assertTrue(destination.is_dir())

    async def test_requires_two_strictly_advancing_stock_frames_with_current_effective_receipt(self):
        stale = self.frame(1)
        stale["sequence"] = 2
        moved = self.frame(2)
        moved["mode"] = "host"
        self.frames = [self.frame(1), moved, stale, self.frame(2), self.frame(2)]
        with self.assertRaises(TimeoutError):
            await self.host()

    async def test_retirement_timeout_is_terminal_without_stopping_process(self):
        engine = await self.host()
        engine.bridge.frames.append(self.frame(3))
        with self.assertRaises(TimeoutError):
            await engine.release(timeout=1)
        self.assertEqual(engine.poll(), 1)
        self.assertEqual(engine.bridge.commands, [("leave", (), 1)])
        with self.assertRaisesRegex(RuntimeError, "not active"):
            await engine.release()

    @unittest.skipUnless(os.name == "nt", "Uses a Windows directory junction")
    async def test_nested_config_junction_added_before_release_refuses_stock_leave(self):
        import _winapi

        engine = await self.host()
        destination = self.client / "game-user" / "Saved"
        config = self.campaign / "game-user" / "Saved" / "Config"
        config.mkdir()
        junction = config / "Windows"
        _winapi.CreateJunction(str(destination), str(junction))
        self.addCleanup(junction.rmdir)
        with self.assertRaisesRegex(ValueError, "reparse point"):
            await engine.release()
        self.assertEqual(engine.returncode, 1)
        self.assertEqual(engine.bridge.commands, [])

    async def test_concurrent_release_cannot_issue_a_second_leave(self):
        engine = await self.host()
        engine.bridge.blocked = asyncio.Event()
        engine.bridge.frames.append(self.frame(4))
        pending = asyncio.create_task(engine.release())
        await asyncio.sleep(0)
        try:
            with self.assertRaisesRegex(RuntimeError, "not active"):
                await engine.release()
            self.assertEqual(len(engine.bridge.commands), 1)
        finally:
            engine.bridge.blocked.set()
            await pending


class WindowsStartupTests(unittest.TestCase):
    @unittest.skipUnless(os.name == "nt", "Windows startup proof")
    def test_reads_the_current_os_process_without_a_subprocess(self):
        startup = embedded._current_startup(("SystemRoot",))
        self.assertEqual(startup.pid, os.getpid())
        self.assertTrue(startup.image.is_absolute() and startup.image.is_file())
        self.assertTrue(startup.argv)
        self.assertEqual(startup.environment["SystemRoot"], os.environ["SystemRoot"])

    def test_preflight_allows_a_fresh_or_regular_private_saved_tree(self):
        workspace = Path(self.enterContext(TemporaryDirectory())).resolve()
        profile = workspace / "roles" / "test" / "game-user"
        embedded.assert_private_saved_tree(profile)
        self.assertFalse(profile.exists())
        profile.mkdir(parents=True)
        embedded.assert_private_saved_tree(profile)
        slot = profile / "Saved" / "SaveGames" / "Config.sav"
        slot.parent.mkdir(parents=True)
        slot.write_bytes(b"local staged settings")
        embedded.assert_private_saved_tree(profile)
        self.assertEqual(slot.read_bytes(), b"local staged settings")

import unittest
from pathlib import Path
import time
from types import SimpleNamespace
from unittest.mock import AsyncMock, patch

from tools.silverfish import native_drum_fire as fire
from tools.silverfish.local_bridge import LocalCommandDeferred
from tools.silverfish.runtime import Bridge


class GroundFireTests(unittest.IsolatedAsyncioTestCase):
    async def test_busy_bridge_can_clear_a_ground_fire_on_the_next_pass(self):
        area, epoch, session, save = "/Game/Classes/Maps/CrossRoads", "a" * 32, "b" * 32, "c" * 32
        visit = session, epoch, area, "Player_FP_C_2"
        receipt = {fire.VIEW: {"map": area, "epoch": epoch}}
        command = AsyncMock(side_effect=[receipt, LocalCommandDeferred("busy"), receipt])
        client = SimpleNamespace(last_game={"save_scope": save}, gameplay_seen=30,
                                 bridge=SimpleNamespace(command=command), stock_interaction_scope=lambda: visit)
        playback = fire.ResidentPlayback()
        lit = {"map": area, "epoch": epoch, "revision": 3, "fields": ["1|0,2|4,10,20,30,0,90,0,1,1,1"]}
        clear = {**lit, "revision": 4, "fields": []}
        with patch.object(fire.time, "monotonic", return_value=31) as now:
            await playback.project(client, lit, visit)
            await playback.project(client, clear, visit)
            now.return_value = 31.05
            await playback.project(client, clear, visit)
            await playback.project(client, clear, visit)
        self.assertEqual(command.await_count, 3)
        self.assertEqual(playback.applied, ((visit, save, 0), 4))
        self.assertEqual(command.await_args.args[-1], "4:-")

    async def test_resident_playback_uses_the_current_lease_and_applies_removal_once(self):
        area, epoch, session, scope = "/Game/Classes/Maps/CrossRoads", "a" * 32, "b" * 32, "c" * 32
        visit = session, epoch, area, "Player_FP_C_2"
        component = "1|0,2|4,10,20,30,0,90,0,1,1,1"
        bridge = Bridge(Path("unused"), None)

        async def command(request, timeout, **options):
            ticket, action, *arguments = request.decode().strip().split("\t")
            assert action == fire.RESIDENT
            self.assertEqual(arguments[:5], [area, session, epoch, scope, visit[3]])
            return f"{fire.REPLY}\t1\t{ticket}\t{area}\t{epoch}\taccepted\n"

        local = AsyncMock(side_effect=command)
        bridge.local_bridge = SimpleNamespace(command=local)
        client = SimpleNamespace(
            last_game={"save_scope": scope}, gameplay_seen=time.monotonic(), bridge=bridge,
            stock_interaction_scope=lambda: visit,
        )
        playback = fire.ResidentPlayback()
        frame = {"map": area, "epoch": epoch, "revision": 3, "fields": [component]}
        await playback.project(client, {**frame, "epoch": "d" * 32}, visit)
        local.assert_not_awaited()
        await playback.project(client, frame, visit)
        await playback.project(client, frame, visit)
        self.assertEqual(local.await_count, 1)
        self.assertTrue(local.await_args.args[0].endswith(f"\t3:{component}\n".encode()))

        await playback.project(client, {**frame, "revision": 4, "fields": []}, visit)
        await playback.project(client, frame, visit)
        self.assertEqual(local.await_count, 2)
        self.assertTrue(local.await_args.args[0].endswith(b"\t4:-\n"))

    async def test_live_snapshot_applies_once_to_the_current_visit_and_projects_empty_state(self):
        area, epoch = "/Game/Classes/Maps/CrossRoads", "a" * 32
        view = "1|0,2|4,10,20,30,0,90,0,1,1,1"
        host = {"state": "hosting", "map": area, fire.KEY: fire.parse_host("3", [view])}
        game = {"state": "connected", "map": area}
        accepted = {**game, fire.VIEW: {"epoch": epoch, "revision": 3, "desired": 1, "rendered": 1}}
        bridge = AsyncMock()
        bridge.command.return_value = accepted

        frame = fire.host_frame(host, epoch)
        self.assertIs(await fire.project(bridge, game, frame, "b" * 32), game)
        self.assertIs(await fire.project(bridge, game, frame, epoch), accepted)
        self.assertIs(await fire.project(bridge, accepted, frame, epoch), accepted)
        bridge.command.assert_awaited_once_with("native-drum-fire-view", area, epoch, "3", view, timeout=1.5)

        host[fire.KEY] = fire.parse_host("4", [])
        await fire.project(bridge, accepted, fire.host_frame(host, epoch), epoch)
        bridge.command.assert_awaited_with("native-drum-fire-view", area, epoch, "4", timeout=1.5)

    async def test_maximum_view_uses_one_bounded_bridge_ticket(self):
        area, epoch = "/Game/Classes/Maps/CrossRoads", "a" * 32
        part = ",-10000000.000,-10000000.000,-10000000.000,-360.000,-360.000,-360.000,10.000,10.000,10.000"
        content = ";".join(f"{i}{part}" for i in range(1, fire.MAX_PARTICLES + 1))
        fields = [f"{i}|-10000000.000,-10000000.000|{content}" for i in range(1, fire.MAX_FIELDS + 1)]
        host = {"state": "hosting", "map": area, fire.KEY: fire.parse_host("1", fields)}
        game = {"state": "connected", "map": area}
        bridge = AsyncMock()
        await fire.project(bridge, game, fire.host_frame(host, epoch), epoch)

        bridge.command.assert_awaited_once()
        arguments = bridge.command.await_args.args
        self.assertEqual("".join(arguments[4:]), "~".join(fields))
        self.assertTrue(all(len(arg) <= 1024 for arg in arguments))
        self.assertLess(len("\t".join(arguments)) + 34, 32768)

    def test_malformed_field_group_is_atomic_and_guest_view_is_typed(self):
        area, epoch = "/Game/Classes/Maps/CrossRoads", "a" * 32
        part = "1,10,20,30,0,90,0,1,1,1"
        view = f"1|0,2|{part}"
        self.assertIsNone(fire.parse_host("1", [view, f"01|0,2|{part}"]))
        self.assertIsNone(fire.parse_host("1", [view, f"2|0,2|{part};{part}"]))
        self.assertIsNone(fire.parse_host("1", [view.replace(",90,", ",nan,")]))
        self.assertIsNone(fire.parse_host("1", [view.replace("|0,2|", "|/Game/Bad|")]))
        bridge = Bridge(Path("unused"), None)
        host = (f"schema\t1\nseq\t20\nsession\thost\thosting\t{area}\t1\t0\n"
                f"native-drum-fire-host\t3\t{view}\n")
        guest = (f"schema\t1\nseq\t21\nsession\tclient\tconnected\t{area}\t1\t1\n"
                 f"native-drum-fire-view\t{epoch}\t3\t1\t0\n")
        self.assertEqual(bridge._parse_status(host)[fire.KEY], {"revision": 3, "fields": [view]})
        self.assertEqual(bridge._parse_status(guest)[fire.VIEW], {"epoch": epoch, "revision": 3, "desired": 1, "rendered": 0})

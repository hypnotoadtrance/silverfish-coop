import asyncio
from functools import partial
from pathlib import Path
from types import SimpleNamespace
import unittest
from unittest.mock import AsyncMock, Mock, call, patch

from tools.silverfish import gameplay_snapshot
from tools.silverfish.local_bridge import LocalCommandDeferred
from tools.silverfish.native_anomaly_effects import (
    ACID_POOLS, ACID_POOL_VIEW, RESIDENT_ACID, AcidPoolPlayback, acid_resident_reply,
    FIXED_EXPLOSIVE_VIEW, RESIDENT_FIXED, FixedExplosiveHostView, FixedExplosivePlayback, fixed_resident_reply,
    MOBILE_CANISTERS, MOBILE_CANISTER_VIEW, RESIDENT_MOBILE_CANISTERS, MobileCanisterPlayback, valid_mobile_canisters,
    STOCK_EXPLOSION_VIEW, RESIDENT_STOCK_EXPLOSION, ResidentStockExplosionPlayback,
    ELECTRODE_ROSTER, ELECTRODE_VIEW, RESIDENT_ELECTRODES, ElectrodePlayback, electrode_resident_reply,
    valid_electrode_roster,
    ANGLER_COLORS, ANGLER_MAP, ANGLER_VIEW, RESIDENT_ANGLER, AnglerPlayback, angler_resident_reply,
    CANISTERS, ELECTRODE_PHASES, FIXED_EXPLOSIVES, OBSERVER_OPACITY, PROP_BREAK_CUES, Playback,
    KEY, MAX_SENSORS, VORTEX_SENSORS,
    angler_frame, observer_frame, project_angler_colors, project_canisters, project_electrodes,
    project_fixed_explosives, project_observer_opacity, project_sensors, valid_acid_pools,
)
from tools.silverfish.native_damage_feedback import Playback as HurtPlayback
from tools.silverfish.native_loot import RollPublication
from tools.silverfish.runtime import Bridge
from tools.silverfish.service import Host
from tools.silverfish.native_weather_view import (
    LIGHTNING, LIGHTNING_PLAYBACK, SIREN_PLAY, SIREN_REPLY, LightningPlayback, SirenPlayback,
    lightning_frame, parse_lightning, parse_lightning_playback,
)


async def complete_explosion_projection(playback, client, frame, visit):
    await playback.project(client, frame, visit)
    if playback.task is not None:
        await playback.task


class AnomalyPlaybackTests(unittest.IsolatedAsyncioTestCase):
    async def test_launcher_cue_leaves_the_guest_update_available_while_playback_waits(self):
        session, epoch, save = "a" * 32, "b" * 32, "c" * 32
        area = "/CommunityMaps/Shelter"
        visit = session, epoch, area, "Player_FP_C_2"
        client = Mock(last_game={"save_scope": save}, gameplay_seen=30, stock_interaction_scope=lambda: visit)
        started, release = asyncio.Event(), asyncio.Event()

        async def play(action, *args, **options):
            if args[-1].startswith(("7|", "9|")):
                started.set()
                await release.wait()
            return {STOCK_EXPLOSION_VIEW: {"map": args[0], "epoch": args[2]}}

        client.bridge.command = AsyncMock(side_effect=play)
        first = {"map": area, "epoch": epoch, "cues": [[7, "projectilefrag", [100, 0, 10], 1, 1]]}
        newer = {**first, "cues": [[8, "bottle", [90, 0, 10], 1, 1]]}
        playback = ResidentStockExplosionPlayback()
        self.addAsyncCleanup(playback.close)
        with patch("tools.silverfish.native_anomaly_effects.time", SimpleNamespace(monotonic=lambda: 31)):
            try:
                await asyncio.wait_for(playback.project(client, first, visit), .2)
                await asyncio.wait_for(started.wait(), 1)
                await asyncio.wait_for(playback.project(client, newer, visit), .2)
                self.assertEqual(tuple(playback.pending), (7, 8))
                client.bridge.command.assert_awaited_once()
            finally:
                release.set()
            await asyncio.wait_for(playback.task, 1)
            await playback.project(client, None, visit)
            await asyncio.wait_for(playback.task, 1)
            self.assertEqual(list(playback.played), [7, 8])
            self.assertFalse(playback.pending)

            release.clear()
            started.clear()
            third = {**first, "cues": [[9, "projectilefrag", [101, 0, 10], 1, 1]]}
            await playback.project(client, third, visit)
            await asyncio.wait_for(started.wait(), 1)
            previous = playback.task
            visit = session, "d" * 32, area, "Player_FP_C_3"
            await playback.project(client, {**newer, "epoch": visit[1]}, visit)
            self.assertTrue(previous.cancelled())
            await asyncio.wait_for(playback.task, 1)
            self.assertEqual(list(playback.played), [8])
            self.assertFalse(playback.pending)

    async def test_busy_bridge_preserves_pending_props_and_cues_without_failure_backoff(self):
        session, epoch, save = "a" * 32, "b" * 32, "c" * 32
        area = "/CommunityMaps/Shelter"
        visit = session, epoch, area, "Guest"
        client = Mock(last_game={"save_scope": save}, gameplay_seen=30, stock_interaction_scope=lambda: visit)
        projections = (
            (FixedExplosivePlayback().project_resident,
             {FIXED_EXPLOSIVE_VIEW: {"map": area, "epoch": epoch}},
             {"props": {area + ".Shelter:PersistentLevel.Prop_Standing_FuelTank_C_3": True}, "burning": {}}),
            (partial(complete_explosion_projection, ResidentStockExplosionPlayback()),
             {STOCK_EXPLOSION_VIEW: {"map": area, "epoch": epoch}},
             {"cues": [[7, "fueldrum", [100, -200, 31.5], 1, 1]]}),
        )
        for project, receipt, payload in projections:
            with self.subTest(section=next(iter(payload))):
                command = AsyncMock(side_effect=[LocalCommandDeferred("busy"), receipt])
                client.bridge.command = command
                frame = {"map": area, "epoch": epoch, **payload}
                with patch("tools.silverfish.native_anomaly_effects.time",
                           SimpleNamespace(monotonic=Mock(return_value=31))) as now:
                    await project(client, frame, visit)
                    now.monotonic.return_value = 31.05
                    current = None if "cues" in payload else frame
                    await project(client, current, visit)
                    await project(client, frame, visit)
                self.assertEqual(command.await_count, 2)
                self.assertEqual(command.await_args_list[0], command.await_args_list[1])

    async def test_authored_grenade_handles_cooked_media_and_rejects_malformed_paths(self):
        area, pawn = "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P", "Player_FP_C_2"
        session, epoch, save = "a" * 32, "b" * 32, "c" * 32
        visit = session, epoch, area, pawn
        client = Mock(last_game={"save_scope": save}, gameplay_seen=30, stock_interaction_scope=lambda: visit)
        client.bridge.command = AsyncMock(return_value={STOCK_EXPLOSION_VIEW: {"map": area, "epoch": epoch}})
        media = ["/ExampleMod/Effects/Pulse.Pulse", "/ExampleMod/Audio/Pop.Pop", "cue", "-"]
        malformed = ["/ExampleMod/Effects/Pulse.Pulse:Subobject", *media[1:]]
        base = f"schema\t1\nseq\t20\nsession\thost\thosting\t{area}\t1\t1\n"
        prefix = "native-anomaly-cue\t{}\tgrenadeauthored\t10\t20\t30\t1\t0.8\t"
        status = Bridge(Path("unused"), None)._parse_status(
            base + prefix.format(1) + "\t".join(media) + "\n" + prefix.format(2) + "\t".join(malformed) + "\n")
        self.assertEqual(status[KEY], [[1, "grenadeauthored", [10, 20, 30], 1, .8, media]])
        frame = {"map": area, "epoch": epoch, "cues": [
            [2, "grenadeauthored", [10, 20, 30], 1, .8, malformed], *status[KEY],
        ]}
        playback = ResidentStockExplosionPlayback()
        with patch("tools.silverfish.native_anomaly_effects.time",
                           SimpleNamespace(monotonic=Mock(return_value=31))):
            await complete_explosion_projection(playback, client, frame, visit)
            await complete_explosion_projection(playback, client, frame, visit)
        client.bridge.command.assert_awaited_once_with(
            RESIDENT_STOCK_EXPLOSION, area, session, epoch, save, pawn,
            "1|grenadeauthored|10.000|20.000|30.000|1.00000|0.80000|" + "|".join(media),
            timeout=.35, update_status=False, skip_if_busy=True)

    async def test_pending_explosion_cues_back_off_independently(self):
        area = "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P"
        session, epoch, save, pawn = "a" * 32, "b" * 32, "c" * 32, "Player_FP_C_2"
        visit = session, epoch, area, pawn
        client = Mock(last_game={"save_scope": save}, gameplay_seen=30, stock_interaction_scope=lambda: visit)
        accepted = {STOCK_EXPLOSION_VIEW: {"map": area, "epoch": epoch}}
        client.bridge.command = AsyncMock(side_effect=[{}, OSError("bus busy"), accepted, accepted, accepted])
        frame = {"map": area, "epoch": epoch, "cues": [
            [7, "fueldrum", [100, -200, 31.5], 1, 1],
            [8, "vortex", [100, -200, 31.5], 1, 1],
            [9, "electrode", [0, 10, 20], 1, 1],
        ]}
        playback = ResidentStockExplosionPlayback()
        for now in (31, 31.05, 31.1, 31.15, 31.25, 31.31, 31.4):
            with patch("tools.silverfish.native_anomaly_effects.time",
                           SimpleNamespace(monotonic=Mock(return_value=now))):
                await complete_explosion_projection(playback, client, frame, visit)
        attempted = [int(row.args[-1].partition("|")[0]) for row in client.bridge.command.await_args_list]
        self.assertEqual(attempted, [7, 8, 9, 7, 8])
        self.assertEqual(list(playback.played), [9, 7, 8])

    async def test_new_explosion_cues_get_a_first_attempt_during_a_retry_backlog(self):
        area = "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P"
        session, epoch, save, pawn = "a" * 32, "b" * 32, "c" * 32, "Player_FP_C_2"
        visit = session, epoch, area, pawn
        client = Mock(last_game={"save_scope": save}, gameplay_seen=30, stock_interaction_scope=lambda: visit)
        accepted = {STOCK_EXPLOSION_VIEW: {"map": area, "epoch": epoch}}
        async def play(name, *args, **kwargs):
            return accepted if args[-1].startswith("8|") else {}
        client.bridge.command = AsyncMock(side_effect=play)
        frame = {"map": area, "epoch": epoch, "cues": [
            [serial, "fueldrum", [serial, 0, 10], 1, 1] for serial in range(1, 9)
        ]}
        playback = ResidentStockExplosionPlayback()
        for tick in range(12):
            with patch("tools.silverfish.native_anomaly_effects.time",
                           SimpleNamespace(monotonic=Mock(return_value=31 + tick / 20))):
                await complete_explosion_projection(playback, client, frame, visit)
        attempted = [int(row.args[-1].partition("|")[0]) for row in client.bridge.command.await_args_list]
        self.assertEqual(attempted[:8], list(range(1, 9)))
        self.assertEqual(attempted[8:], [1, 2, 3, 4])
        self.assertEqual(list(playback.played), [8])

    async def test_received_explosion_cue_can_retry_after_its_snapshot_retires(self):
        area = "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P"
        session, epoch, save, pawn = "a" * 32, "b" * 32, "c" * 32, "Player_FP_C_2"
        visit = session, epoch, area, pawn
        client = Mock(last_game={"save_scope": save}, gameplay_seen=30, stock_interaction_scope=lambda: visit)
        accepted = {STOCK_EXPLOSION_VIEW: {"map": area, "epoch": epoch}}
        client.bridge.command = AsyncMock(side_effect=[{}, accepted])
        frame = {"map": area, "epoch": epoch, "cues": [[7, "fueldrum", [100, -200, 31.5], 1, 1]]}
        playback = ResidentStockExplosionPlayback()

        for now, snapshot in ((31, frame), (31.1, None), (31.25, None)):
            with patch("tools.silverfish.native_anomaly_effects.time",
                           SimpleNamespace(monotonic=Mock(return_value=now))):
                await complete_explosion_projection(playback, client, snapshot, visit)
        self.assertEqual(client.bridge.command.await_count, 2)
        with patch("tools.silverfish.native_anomaly_effects.time",
                           SimpleNamespace(monotonic=Mock(return_value=31.4))):
            await complete_explosion_projection(playback, client, frame, visit)
        self.assertEqual(client.bridge.command.await_count, 2)
        self.assertEqual(client.bridge.command.await_args_list[0], client.bridge.command.await_args_list[1])
        self.assertEqual(list(playback.played), [7])

    async def test_expired_explosion_cues_do_not_restart_until_a_new_visit(self):
        area = "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P"
        session, epoch, save, pawn = "a" * 32, "b" * 32, "c" * 32, "Player_FP_C_2"
        visit = session, epoch, area, pawn
        client = Mock(last_game={"save_scope": save}, gameplay_seen=30, stock_interaction_scope=lambda: visit)
        client.bridge.command = AsyncMock(return_value={})
        cue = [7, "fueldrum", [100, -200, 31.5], 1, 1]
        frame = {"map": area, "epoch": epoch, "cues": [cue]}
        playback = ResidentStockExplosionPlayback()
        for now in (31, 32.25, 32.4):
            with patch("tools.silverfish.native_anomaly_effects.time",
                           SimpleNamespace(monotonic=Mock(return_value=now))):
                await complete_explosion_projection(playback, client, frame, visit)
        self.assertEqual(client.bridge.command.await_count, 1)
        self.assertFalse(playback.played)

        next_visit = session, "d" * 32, area, pawn
        client.stock_interaction_scope = lambda: next_visit
        client.gameplay_seen = 33
        with patch("tools.silverfish.native_anomaly_effects.time",
                           SimpleNamespace(monotonic=Mock(return_value=33.1))):
            await complete_explosion_projection(playback, client, None, next_visit)
            self.assertEqual(client.bridge.command.await_count, 1)
            await complete_explosion_projection(playback, client, {**frame, "epoch": next_visit[1]}, next_visit)
        self.assertEqual(client.bridge.command.await_count, 2)
        self.assertEqual(client.bridge.command.await_args.args[3], next_visit[1])

    async def test_resident_stock_explosions_accept_one_receipt_per_source_for_the_current_visit(self):
        area, pawn = "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P", "Player_FP_C_2"
        session, epoch, save = "a" * 32, "b" * 32, "c" * 32
        visit = session, epoch, area, pawn
        client = Mock(last_game={"save_scope": save}, gameplay_seen=30, stock_interaction_scope=lambda: visit)
        client.bridge.command = AsyncMock(return_value={STOCK_EXPLOSION_VIEW: {"map": area, "epoch": epoch}})
        blast = [7, "fueldrum", [100, -200, 31.5], 1.2, .8]
        vortex = [8, "vortex", [100, -200, 31.5], 1, 1]
        electrode = [12, "electrode", [0, 10, 20], 1, 1]
        malformed = [9, "fueldrum", [1e8, 0, 0], 1, 1]
        grenade = [10, "flashbang", [80, 10, 10], 1, 1]
        fixed = [11, "powerbox", [30, 10, 10], 1, 1]
        bottle = [13, "bottle", [20, 30, 40], 1, 1]
        invalid_bottle = [14, "bottle", [20, 30, 40], 1, .5]
        rocket = [15, "projectilefragrocket", [40, 60, 80], 1.4, 1.3]
        unknown = [16, "projectileunknown", [40, 60, 80], 1.4, 1.3]
        frame = {"map": area, "epoch": epoch, "cues": [
            vortex, malformed, blast, grenade, fixed, electrode, invalid_bottle, bottle, bottle, rocket, unknown,
        ]}
        playback = ResidentStockExplosionPlayback()
        with patch("tools.silverfish.native_anomaly_effects.time",
                           SimpleNamespace(monotonic=Mock(return_value=31))):
            await complete_explosion_projection(playback, client, {**frame, "epoch": "d" * 32}, visit)
            for _ in range(8):
                await complete_explosion_projection(playback, client, frame, visit)
        self.assertEqual(client.bridge.command.await_args_list, [
            call(RESIDENT_STOCK_EXPLOSION, area, session, epoch, save, pawn, payload,
                 timeout=.35, update_status=False, skip_if_busy=True)
            for payload in (
                "8|vortex|100.000|-200.000|31.500|1.00000|1.00000",
                "7|fueldrum|100.000|-200.000|31.500|1.20000|0.80000",
                "10|flashbang|80.000|10.000|10.000|1.00000|1.00000",
                "11|powerbox|30.000|10.000|10.000|1.00000|1.00000",
                "12|electrode|0.000|10.000|20.000|1.00000|1.00000",
                "13|bottle|20.000|30.000|40.000|1.00000|1.00000",
                "15|projectilefragrocket|40.000|60.000|80.000|1.40000|1.30000",
            )
        ])

    async def test_resident_starburst_and_teleport_play_only_exact_stock_cues(self):
        session, epoch, save = "a" * 32, "b" * 32, "c" * 32
        area, pawn = "/Game/Classes/Maps/Maps_Dungeons/Perdition_01_P", "Player_FP_C_2"
        visit = session, epoch, area, pawn
        client = Mock(last_game={"save_scope": save}, gameplay_seen=30, stock_interaction_scope=lambda: visit)
        client.bridge.command = AsyncMock(return_value={STOCK_EXPLOSION_VIEW: {"map": area, "epoch": epoch}})
        start, end = [10, 20, 30], [500, 600, 700]
        frame = {"map": area, "epoch": epoch, "cues": [
            [1, "charge", start, 1, .9],
            [2, "wandering", start, 1, 1],
            [3, "charge", start, 1, 1],
            [4, "blast", start, 1, 1],
            [5, "wandering", start, 1, .6],
            [6, "wandering", end, 1, .6],
        ]}
        playback = ResidentStockExplosionPlayback()
        with patch("tools.silverfish.native_anomaly_effects.time",
                           SimpleNamespace(monotonic=Mock(return_value=31))):
            for _ in range(5):
                await complete_explosion_projection(playback, client, frame, visit)
        self.assertEqual(client.bridge.command.await_args_list, [
            call(RESIDENT_STOCK_EXPLOSION, area, session, epoch, save, pawn, payload,
                 timeout=.35, update_status=False, skip_if_busy=True)
            for payload in (
                "3|charge|10.000|20.000|30.000|1.00000|1.00000",
                "4|blast|10.000|20.000|30.000|1.00000|1.00000",
                "5|wandering|10.000|20.000|30.000|1.00000|0.60000",
                "6|wandering|500.000|600.000|700.000|1.00000|0.60000",
            )
        ])

    async def test_resident_glass_crack_relays_the_stock_shape_once(self):
        session, epoch, save = "a" * 32, "b" * 32, "c" * 32
        area, pawn = "/Game/Classes/Maps/Maps_Dungeons/Funnel_01_P", "Player_FP_C_2"
        visit = session, epoch, area, pawn
        client = Mock(last_game={"save_scope": save}, gameplay_seen=30, stock_interaction_scope=lambda: visit)
        client.bridge.command = AsyncMock(return_value={STOCK_EXPLOSION_VIEW: {"map": area, "epoch": epoch}})
        point, shape = [100, 25, 4], [30, -60, 0, 430, 108, 25, 4]
        frame = {"map": area, "epoch": epoch, "cues": [
            [1, "glassthread", point, 1, 1],
            [2, "glassthread", point, 1, 1, [*shape[:3], 5000, *shape[4:]]],
            [3, "glassthread", point, 1, 1, [*shape[:4], 999, 25, 4]],
            [4, "glassthread", point, 1, .5, shape],
            [5, "fueldrum", point, 1, 1, shape],
            [6, "glassthread", point, 1, 1, shape],
        ]}
        playback = ResidentStockExplosionPlayback()
        with patch("tools.silverfish.native_anomaly_effects.time",
                           SimpleNamespace(monotonic=Mock(return_value=31))):
            await complete_explosion_projection(playback, client, {**frame, "epoch": "d" * 32}, visit)
            await complete_explosion_projection(playback, client, frame, visit)
            await complete_explosion_projection(playback, client, frame, visit)
        client.bridge.command.assert_awaited_once_with(
            RESIDENT_STOCK_EXPLOSION, area, session, epoch, save, pawn,
            "6|glassthread|100.000|25.000|4.000|1.00000|1.00000|30.000|-60.000|0.000|430.000|108.000|25.000|4.000",
            timeout=.35, update_status=False, skip_if_busy=True,
        )

    async def test_resident_angler_relays_two_stock_light_colors_in_the_admitted_visit(self):
        session, epoch, save = "a" * 32, "b" * 32, "c" * 32
        area = "/ShelterPack/Maps/ServiceRoom"
        visit = session, epoch, area, "Player_FP_C_2"
        client = Mock(last_game={"save_scope": save}, gameplay_seen=30, stock_interaction_scope=lambda: visit)
        reply = {ANGLER_VIEW: {"map": area, "epoch": epoch}}
        client.bridge.command = AsyncMock(return_value=reply)
        colors = [1., .5, .0, .2, .3, .9]
        status = (f"schema\t1\nseq\t42\nsession\thost\thosting\t{area}\t1\t1\n"
                  f"pawn\tguest\t{visit[3]}\t100\t0\t0\t0\tController\t250\n"
                  "native-angler-colors\t308\t-2\t9\t1\t.5\t0\t.2\t.3\t.9\n")
        game = Bridge(Path("unused"), None)._parse_status(status)
        self.assertEqual(game[ANGLER_COLORS], [[[308., -2., 9.], colors]])
        frame = angler_frame(game, epoch, visit[3])
        self.assertEqual(frame, {"map": area, "epoch": epoch, "lights": game[ANGLER_COLORS]})
        playback = AnglerPlayback()
        with patch("tools.silverfish.native_anomaly_effects.time.monotonic", return_value=31):
            await playback.project(client, {**frame, "epoch": "d" * 32}, visit)
            await playback.project(client, {**frame, "map": ANGLER_MAP}, visit)
            await playback.project(client, {**frame, "lights": [[[1e7, 0, 0], colors]]}, visit)
            await playback.project(client, {**frame, "lights": [[[0, 0, 0], [1.1, *colors[1:]]]]}, visit)
            client.bridge.command.assert_not_awaited()
            await playback.project(client, frame, visit)
            await playback.project(client, frame, visit)
        client.bridge.command.assert_awaited_once_with(
            RESIDENT_ANGLER, area, session, epoch, save, visit[3],
            "308.00000,-2.00000,9.00000,1.00000,0.50000,0.00000,0.20000,0.30000,0.90000",
            timeout=.35, update_status=False, skip_if_busy=True,
        )
        fields = ["ticket", RESIDENT_ANGLER, area, session, epoch]
        raw = "\t".join(["native-resident-angler-reply", "1", "ticket", area, epoch, "accepted"]) + "\n"
        self.assertEqual(angler_resident_reply(raw, fields), reply)
        with self.assertRaises(RuntimeError):
            angler_resident_reply(raw.replace(epoch, "d" * 32), fields)

    async def test_native_electrode_phases_accept_exact_scoped_state_and_placed_retirement(self):
        session, epoch, save = "a" * 32, "b" * 32, "c" * 32
        visit = session, epoch, ANGLER_MAP, "Player_FP_C_2"
        playback = ElectrodePlayback()
        reply = {ELECTRODE_VIEW: {"map": ANGLER_MAP, "epoch": epoch}}
        client = Mock(last_game={"save_scope": save}, gameplay_seen=30, stock_interaction_scope=lambda: visit)
        client.bridge.command = AsyncMock(return_value=reply)
        placed = f"p{ANGLER_MAP}.CrossRoads_P:PersistentLevel.Electrode_BP_C_1"
        mounted = [f"p/Coop-Pack/Maps/{room}.{room}:PersistentLevel." + "Electrode-Placement_" + "a" * 252
                   for room in ("Depot-A", "Depot-B")]
        runtime = "r100.000,-200.000,31.500"
        armed = [f"{path}:1" for path in (*mounted, placed)] + [f"{runtime}:0"]
        retired = [f"{mounted[0]}:2", f"{mounted[1]}:1", f"{placed}:2", f"{runtime}:1"]
        header = (f"schema\t1\nseq\t42\nsession\thost\thosting\t{ANGLER_MAP}\t1\t1\n"
                  "native-resident-host-status\t1\n")
        bridge = Bridge(Path("unused"), None)
        published = bridge._parse_status(header + "native-resident-electrodes-roster\t" + "|".join(armed) + "\n")
        self.assertEqual(published[ELECTRODE_ROSTER], armed)
        frame = {"map": ANGLER_MAP, "epoch": epoch, "actors": published[ELECTRODE_ROSTER]}
        self.assertTrue(valid_electrode_roster(armed))
        self.assertTrue(valid_electrode_roster(retired))
        for malformed in ([f"{runtime}:2"], [f"{placed}:1", f"{placed}:2"], retired[::-1],
                          ["r10000001.000,2.000,3.000:1"], ["r100.000,-200.000,31.500,:1"], ["p/OtherMap:2"],
                          [mounted[0].replace("Coop-Pack", "Coop//Pack") + ":1"],
                          [mounted[0] + "a" * 100 + ":1"]):
            self.assertFalse(valid_electrode_roster(malformed))

        with patch("tools.silverfish.native_anomaly_effects.time.monotonic", return_value=31):
            await playback.project(client, {**frame, "epoch": "d" * 32}, visit)
            await playback.project(client, {**frame, "actors": [f"{runtime}:2"]}, visit)
            client.bridge.command.assert_not_awaited()
            await playback.project(client, frame, visit)
            await playback.project(client, frame, visit)
            await playback.project(client, {**frame, "actors": retired}, visit)
        self.assertEqual(client.bridge.command.await_args_list, [
            call(RESIDENT_ELECTRODES, ANGLER_MAP, session, epoch, save, visit[3], "|".join(actors),
                 timeout=.35, update_status=False, skip_if_busy=True)
            for actors in (armed, retired)
        ])
        fields = ["ticket", RESIDENT_ELECTRODES, ANGLER_MAP, session, epoch]
        raw = "\t".join(["native-resident-electrodes-reply", "1", "ticket", ANGLER_MAP, epoch, "accepted"]) + "\n"
        self.assertEqual(electrode_resident_reply(raw, fields), reply)
        with self.assertRaises(RuntimeError):
            electrode_resident_reply(raw.replace(epoch, "d" * 32), fields)

    async def test_native_mobile_canister_phase_is_scoped_and_idempotent(self):
        session, epoch, save = "a" * 32, "b" * 32, "c" * 32
        area, pawn = "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P", "Player_FP_C_2"
        visit = session, epoch, area, pawn
        client = Mock(last_game={"save_scope": save}, gameplay_seen=30,
                      stock_interaction_scope=lambda: visit)
        client.bridge.command = AsyncMock(return_value={MOBILE_CANISTER_VIEW: {"map": area, "epoch": epoch}})
        name = "Prop-FuelDrum_C_2"
        rooms = [f"/CoopPack/Maps/{room}.{room}:PersistentLevel.{name}" for room in ("Depot-A", "Depot-B")]
        states = [f"{rooms[0]}:1", f"{rooms[1]}:2", f"{name}:0", "Prop_PropaneTank_Small_C_1:2"]
        self.assertTrue(valid_mobile_canisters(states))
        self.assertFalse(valid_mobile_canisters(states[::-1]))
        self.assertFalse(valid_mobile_canisters([f"{rooms[0]}:0", *states]))
        self.assertFalse(valid_mobile_canisters(states + ["Prop_PropaneTank_Small_C_1:0"]))
        self.assertFalse(valid_mobile_canisters([states[0].replace("PersistentLevel", "UnboundLevel")]))
        self.assertFalse(valid_mobile_canisters(["-:2"]))
        playback = MobileCanisterPlayback()
        frame = {"map": area, "epoch": epoch, "actors": states}
        with patch("tools.silverfish.native_anomaly_effects.time.monotonic", return_value=31):
            await playback.project_resident(client, {**frame, "epoch": "d" * 32}, visit)
            await playback.project_resident(client, frame, visit)
            await playback.project_resident(client, frame, visit)
        client.bridge.command.assert_awaited_once_with(
            RESIDENT_MOBILE_CANISTERS, area, session, epoch, save, pawn, "|".join(states),
            timeout=.35, update_status=False, skip_if_busy=True,
        )

    def test_world_cues_reach_a_dream_guest_without_a_bound_save(self):
        area, epoch = "/Game/Classes/Maps/Dreams/TheRook_P", "a" * 32
        cues = [[1, "wandering", [0, 0, 0], 1, .6], [2, "wandering", [200, 0, 0], 1, .6]]
        host = Mock(public_gameplay=dict, native_guest=True, prop_carry_bridge=None, relay=None,
                    crate_publication=RollPublication(),
                    roles=lambda: {"guest": "surveyor"}, party={}, _public_roster=lambda: (None, {}),
                    transitioning=False, last_seen=49, zone_epoch=epoch,
                    last_game={"map": area, "state": "hosting", KEY: cues},
                    loading_zone=None, zone_fade_from=None, _resident_travel_source=None,
                    departure_reports=None)
        with patch("tools.silverfish.service.time.monotonic", return_value=50):
            view = Host.snapshot_for_guest(host, "peer", "guest")["gameplay"]
            self.assertEqual(view[KEY], {"map": area, "epoch": epoch, "cues": cues})
            host.native_guest = False
            self.assertEqual(Host.snapshot_for_guest(host, "peer", "guest")["gameplay"][KEY], view[KEY])
            self.assertNotIn(KEY, Host.snapshot_for_guest(host, "peer", "guest2")["gameplay"])
            host.transitioning = True
            self.assertNotIn(KEY, Host.snapshot_for_guest(host, "peer", "guest")["gameplay"])
            host.transitioning, host.last_seen = False, 47
            self.assertNotIn(KEY, Host.snapshot_for_guest(host, "peer", "guest")["gameplay"])

    def test_dynamic_acid_pool_requires_a_bounded_stock_transform(self):
        pose = "50.000,-100.000,30.000:0.000,20.000,0.000:1.250,1.000,1.000"
        self.assertTrue(valid_acid_pools(["AcidPool_BP_C_1:e", "spawned_AcidPool_BP_C_3:a:" + pose]))
        self.assertTrue(valid_acid_pools(["AcidPool_BP_C_1:e", "spawned_AcidPool_BP_C_3:a:" + pose + ":0.600"]))
        for size in ("0.000", "4.001", "-0.600", "1e20", "0.600:0.600"):
            self.assertFalse(valid_acid_pools(["spawned_AcidPool_BP_C_3:a:" + pose + ":" + size]))
        self.assertFalse(valid_acid_pools(["spawned_AcidPool_BP_C_3:a"]))
        self.assertFalse(valid_acid_pools(["AcidPool_BP_C_1:e:" + pose]))
        self.assertFalse(valid_acid_pools(["spawned_AcidPool_BP_C_3:a:" + pose.replace("1.250", "-1.250")]))
        self.assertFalse(valid_acid_pools(["spawned_AcidPool_BP_C_3:a:" + pose.replace("50.000", "10000001.000")]))

    async def test_authored_acid_pool_roster_projects_once_per_state_and_visit(self):
        playback = AcidPoolPlayback()
        epoch = "9" * 32
        area = "/Game/Classes/Maps/Maps_Dungeons/Lab_EastWing_P"
        game = {"state": "connected", "map": area, ACID_POOL_VIEW: {"map": area, "epoch": "-"}}
        acknowledged = {**game, ACID_POOL_VIEW: {"map": area, "epoch": epoch}}
        bridge = Mock(command=AsyncMock(return_value=acknowledged))
        frame = {"map": area, "epoch": epoch, "actors": ["Acid-Pool_BP_C_1:f", "AcidPool_BP_C_9:a"]}
        for actors in (["acid:e", "acid:f"], ["z:a", "a:f"], ["acid:x"], [".acid:a"], ["-:a"], ["acid:a"] * 65):
            self.assertFalse(valid_acid_pools(actors))
            self.assertIs(await playback.project(bridge, game, {**frame, "actors": actors}, epoch), game)
        self.assertIs(await playback.project(bridge, game, frame, "8" * 32), game)
        self.assertIs(await playback.project(bridge, game, {**frame, "map": ANGLER_MAP}, epoch), game)
        bridge.command.assert_not_awaited()

        self.assertIs(await playback.project(bridge, game, frame, epoch), acknowledged)
        self.assertIs(await playback.project(bridge, acknowledged, frame, epoch), acknowledged)
        bridge.command.assert_awaited_once_with(
            "native-acid-pools-apply", area, epoch, *frame["actors"], timeout=1.5)
        frame["actors"] = []
        await playback.project(bridge, acknowledged, frame, epoch)
        bridge.command.assert_awaited_with("native-acid-pools-apply", area, epoch, "-", timeout=1.5)

        # Same map and epoch, but a fresh local world has no applied receipt.
        await playback.project(bridge, game, frame, epoch)
        self.assertEqual(bridge.command.await_count, 3)

        frame["actors"] = ["AcidPool_BP_C_9:e"]
        bridge.command.side_effect = RuntimeError("The stock acid pool transition refused")
        self.assertIs(await playback.project(bridge, acknowledged, frame, epoch), acknowledged)
        await playback.project(bridge, acknowledged, frame, epoch)
        self.assertEqual(bridge.command.await_count, 4)
        playback.retry = (playback.retry[0], 0)
        bridge.command.side_effect = None
        await playback.project(bridge, acknowledged, frame, epoch)
        self.assertEqual(bridge.command.await_count, 5)

    async def test_resident_acid_projection_retries_and_ignores_previous_visit(self):
        playback = AcidPoolPlayback()
        session, epoch, save = "a" * 32, "b" * 32, "c" * 32
        visit = session, epoch, ANGLER_MAP, "Guest"
        client = Mock(last_game={"save_scope": save}, gameplay_seen=49,
                      stock_interaction_scope=Mock(return_value=visit), bridge=Mock(command=AsyncMock()))
        name = "Acid-Pool_BP_C_1"
        one, two = (f"/Workshop-Pack/Depot-{room}.Depot@PersistentLevel.{name}" for room in ("A", "B"))
        rows = [f"{one}:f", f"{two}:r", f"{name}:a"]
        self.assertTrue(valid_acid_pools(rows))
        self.assertEqual(gameplay_snapshot._roster_members(rows, ACID_POOLS),
                         dict(zip((one, two, name), rows)))
        bridge = Bridge(Path("."), Mock())
        status = bridge._parse_status(
            f"schema\t1\nseq\t1\nsession\thost\thosting\t{ANGLER_MAP}\t0\t0\n"
            f"native-acid-pool-roster\t{ANGLER_MAP}\t{'|'.join(rows)}\n", cache=False)
        self.assertEqual(status[ACID_POOLS], rows)
        self.assertFalse(valid_acid_pools([f"{one}:f", f"{one}:r"]))
        self.assertFalse(valid_acid_pools([f"{name}:r"]))
        self.assertFalse(valid_acid_pools([f"{one}:f:0.000,0.000,0.000"]))
        self.assertFalse(valid_acid_pools([f"{ANGLER_MAP}.CrossRoads_P@PersistentLevel.{name}:a"], ANGLER_MAP))
        frame = {"map": ANGLER_MAP, "epoch": epoch, "actors": rows}
        command = (RESIDENT_ACID, ANGLER_MAP, session, epoch, save, "Guest", "|".join(rows))
        reply = {ACID_POOL_VIEW: {"map": ANGLER_MAP, "epoch": epoch}}
        with patch("tools.silverfish.native_anomaly_effects.time.monotonic", return_value=50):
            await playback.project_resident(client, {**frame, "epoch": "different"}, visit)
            client.bridge.command.assert_not_awaited()
            client.bridge.command.side_effect = TimeoutError()
            await playback.project_resident(client, frame, visit)
            await playback.project_resident(client, frame, visit)
            client.bridge.command.assert_awaited_once_with(*command, timeout=.35, update_status=False, skip_if_busy=True)

        async def previous_visit(*_args, **_kwargs):
            client.stock_interaction_scope.return_value = None
            return reply

        with patch("tools.silverfish.native_anomaly_effects.time.monotonic", return_value=51):
            client.bridge.command.side_effect = previous_visit
            await playback.project_resident(client, frame, visit)
            self.assertIsNone(playback.applied)
            client.stock_interaction_scope.return_value = visit
            client.bridge.command.side_effect = None
            client.bridge.command.return_value = reply
            await playback.project_resident(client, frame, visit)
            await playback.project_resident(client, frame, visit)
            self.assertEqual(client.bridge.command.await_count, 3)

    def test_resident_acid_receipt_matches_ticket_map_and_epoch(self):
        fields = ["ticket", RESIDENT_ACID, ANGLER_MAP, "session", "epoch"]
        raw = "\t".join(["native-resident-acid-pools-reply", "1", "ticket", ANGLER_MAP, "epoch", "accepted"]) + "\n"
        self.assertEqual(acid_resident_reply(raw, fields), {ACID_POOL_VIEW: {"map": ANGLER_MAP, "epoch": "epoch"}})
        for bad in (raw.replace("epoch", "expired"), raw.replace("accepted", "error"), raw + "\n"):
            with self.assertRaises(RuntimeError):
                acid_resident_reply(bad, fields)

    async def test_resident_fixed_explosives_scope_and_replay_on_a_mounted_map(self):
        playback = FixedExplosivePlayback()
        session, epoch, save = "a" * 32, "b" * 32, "c" * 32
        area = "/CommunityMaps/Shelter"
        visit = session, epoch, area, "Guest"
        path = area + ".Shelter:PersistentLevel.Prop_Standing_FuelTank_C_3"
        streamed = "/CommunityMaps/Pump-Room_Instance17.Pump-Room:PersistentLevel.Prop_Standing_FuelTank_C_3"
        view = {FIXED_EXPLOSIVE_VIEW: {"map": area, "epoch": epoch}}
        client = Mock(last_game={"save_scope": save}, gameplay_seen=49,
                      stock_interaction_scope=Mock(return_value=visit), bridge=Mock(command=AsyncMock(return_value=view)))
        frame = {"map": area, "epoch": epoch, "props": {path: False}, "burning": {path: True}}
        with patch("tools.silverfish.native_anomaly_effects.time.monotonic", return_value=50):
            await playback.project_resident(client, {**frame, "epoch": "expired"}, visit)
            await playback.project_resident(client, {**frame, "props": {path: True}}, visit)
            await playback.project_resident(client, {**frame, "props": {path + ":invalid": False}}, visit)
            client.bridge.command.assert_not_awaited()
            await playback.project_resident(client, frame, visit)
            await playback.project_resident(client, frame, visit)
            client.bridge.command.assert_awaited_once_with(RESIDENT_FIXED, area, session, epoch, save, "Guest",
                "Prop_Standing_FuelTank_C_3:0:1", timeout=.35, update_status=False, skip_if_busy=True)
            await playback.project_resident(client, {**frame, "props": {path: True}, "burning": {path: False}}, visit)
            self.assertEqual(client.bridge.command.await_count, 2)
            self.assertEqual(client.bridge.command.await_args.args[-1], "Prop_Standing_FuelTank_C_3:1:0")
            await playback.project_resident(client, {**frame, "props": {path: False, streamed: True}}, visit)
            self.assertEqual(client.bridge.command.await_args.args[-1],
                             streamed + ":1:-|Prop_Standing_FuelTank_C_3:0:1")

        fields = ["ticket", RESIDENT_FIXED, area, session, epoch, save]
        raw = f"native-resident-fixed-explosives-reply\t1\tticket\t{area}\t{epoch}\taccepted\n"
        self.assertEqual(fixed_resident_reply(raw, fields), view)
        with self.assertRaises(RuntimeError):
            fixed_resident_reply(raw.replace(epoch, "expired"), fields)

    def test_fixed_prop_host_retains_streamed_state_until_exact_room_is_observed_again(self):
        area, epoch = "/CommunityMaps/Shelter", "b" * 32
        persistent = area + ".Shelter:PersistentLevel.Prop_Explosive_PowerBox_C_2"
        streamed = "/CommunityMaps/Pump-Room_Instance17.Pump-Room:PersistentLevel.Prop_Explosive_PowerBox_C_2"
        twin = streamed.replace("Instance17", "Instance18")
        intact = {"destroyed": False, "damaged_mesh": False}
        wreck = {"destroyed": True, "damaged_mesh": True}
        game = {"map": area, "state": "hosting", FIXED_EXPLOSIVES: {persistent: intact, streamed: wreck}}
        roster = FixedExplosiveHostView()
        self.assertEqual(roster.observe(game, epoch), game[FIXED_EXPLOSIVES])
        game[FIXED_EXPLOSIVES] = {persistent: intact, twin: intact}
        self.assertEqual(roster.observe(game, epoch), {persistent: intact, twin: intact, streamed: wreck})
        game[FIXED_EXPLOSIVES] = {streamed: {"destroyed": False, "damaged_mesh": True}, twin: intact}
        self.assertEqual(roster.observe(game, epoch), {twin: intact, streamed: wreck})
        game[FIXED_EXPLOSIVES] = {streamed: intact}
        self.assertEqual(roster.observe(game, epoch), {streamed: intact, twin: intact})
        self.assertEqual(roster.observe(game, "c" * 32), {streamed: intact})

    def test_fixed_prop_keeps_confirmed_wreck_through_missing_and_partial_reads(self):
        area, epoch = "/CommunityMaps/Shelter", "b" * 32
        source = area + ".Shelter:PersistentLevel.Prop_Explosive_PowerBox_C_2"
        wreck = {"destroyed": True, "damaged_mesh": True}
        game = {"map": area, "state": "hosting", "save_scope": "c" * 32}
        roster = FixedExplosiveHostView()
        self.assertEqual(roster.observe({**game, FIXED_EXPLOSIVES: {source: wreck}}, epoch), {source: wreck})
        self.assertEqual(roster.observe(game, epoch), {source: wreck})
        partial = {source: {"destroyed": False, "damaged_mesh": True}}
        self.assertEqual(roster.observe({**game, FIXED_EXPLOSIVES: partial}, epoch), {source: wreck})

        replacement = {source: {"destroyed": False, "damaged_mesh": False}}
        self.assertEqual(roster.observe({**game, FIXED_EXPLOSIVES: replacement}, epoch), replacement)
        self.assertEqual(roster.observe({**game, "save_scope": "d" * 32}, epoch), {})

    async def test_full_fixed_prop_census_keeps_streamed_wreck_fire_and_corrections(self):
        area, session, epoch, save = "/CommunityMaps/Shelter", "a" * 32, "b" * 32, "c" * 32
        room = "/CommunityMaps/Pump-Room_Instance17.Pump-Room:PersistentLevel."
        box = room + "Prop_Explosive_PowerBox_C_2"
        tank = room + "Prop_Standing_FuelTank_C_3"
        intact = {"destroyed": False, "damaged_mesh": False}
        wreck = {"destroyed": True, "damaged_mesh": True}
        fire, cold = {**intact, "burning": True}, {**intact, "burning": False}
        host = {"map": area, "state": "hosting", "save_scope": save}
        roster = FixedExplosiveHostView()
        prefix = area + ".Shelter:PersistentLevel.Prop_Explosive_PowerBox_C_"
        census = {prefix + str(index): intact for index in range(MAX_SENSORS)}

        roster.observe({**host, FIXED_EXPLOSIVES: {box: wreck, tank: fire}}, epoch)
        late = roster.snapshot({**host, FIXED_EXPLOSIVES: census}, epoch)
        self.assertEqual(len(late["props"]), MAX_SENSORS)
        self.assertTrue(late["props"][box])
        self.assertEqual(late["burning"], {tank: True})

        roster.observe({**host, FIXED_EXPLOSIVES: {box: intact, tank: cold}}, epoch)
        again = roster.snapshot({**host, FIXED_EXPLOSIVES: census}, epoch)
        self.assertFalse(again["props"][box])
        self.assertEqual(again["burning"], {tank: False})

        visit = session, epoch, area, "Guest"
        view = {FIXED_EXPLOSIVE_VIEW: {"map": area, "epoch": epoch}}
        client = Mock(last_game={"save_scope": save}, gameplay_seen=49,
                      stock_interaction_scope=Mock(return_value=visit), bridge=Mock(command=AsyncMock(return_value=view)))
        playback = FixedExplosivePlayback()
        with patch("tools.silverfish.native_anomaly_effects.time.monotonic", return_value=50):
            await playback.project_resident(client, late, visit)
            await playback.project_resident(client, again, visit)
        destroyed, restored = (request.args[-1].split("|") for request in client.bridge.command.await_args_list)
        self.assertIn(f"{box}:1:-", destroyed)
        self.assertIn(f"{tank}:0:1", destroyed)
        self.assertIn(f"{box}:0:-", restored)
        self.assertIn(f"{tank}:0:0", restored)

    async def test_partial_fixed_prop_census_keeps_confirmed_persistent_changes(self):
        area, session, epoch, save = "/CommunityMaps/Shelter", "a" * 32, "b" * 32, "c" * 32
        persistent = area + ".Shelter:PersistentLevel."
        box = persistent + "Prop-Explosive_PowerBox_C_2"
        tank = persistent + "Prop_Standing_FuelTank_C_3"
        other = persistent + "Prop_Explosive_PowerBox_C_4"
        wreck = {"destroyed": True, "damaged_mesh": True}
        intact = {"destroyed": False, "damaged_mesh": False}
        fire = {**intact, "burning": True}
        cold = {**intact, "burning": False}
        host = {"map": area, "state": "hosting", "save_scope": save}
        roster = FixedExplosiveHostView()
        roster.observe({**host, FIXED_EXPLOSIVES: {box: wreck, tank: fire}}, epoch)

        # A native census reported the unrelated box while two readings were unavailable.
        late = roster.snapshot({**host, FIXED_EXPLOSIVES: {other: intact}}, epoch)
        self.assertEqual(late["props"], {box: True, tank: False, other: False})
        self.assertEqual(late["burning"], {tank: True})

        visit = session, epoch, area, "Guest"
        view = {FIXED_EXPLOSIVE_VIEW: {"map": area, "epoch": epoch}}
        client = Mock(last_game={"save_scope": save}, gameplay_seen=49,
                      stock_interaction_scope=Mock(return_value=visit), bridge=Mock(command=AsyncMock(return_value=view)))
        playback = FixedExplosivePlayback()
        with patch("tools.silverfish.native_anomaly_effects.time.monotonic", return_value=50):
            await playback.project_resident(client, late, visit)
        client.bridge.command.assert_awaited_once_with(RESIDENT_FIXED, area, session, epoch, save, "Guest",
            "Prop-Explosive_PowerBox_C_2:1:-|Prop_Explosive_PowerBox_C_4:0:-|Prop_Standing_FuelTank_C_3:0:1",
            timeout=.35, update_status=False, skip_if_busy=True)

        roster.observe({**host, FIXED_EXPLOSIVES: {box: intact, tank: cold}}, epoch)
        updated = roster.snapshot({**host, FIXED_EXPLOSIVES: {other: intact}}, epoch)
        self.assertEqual(updated["props"], {box: False, tank: False, other: False})
        self.assertEqual(updated["burning"], {tank: False})
        with patch("tools.silverfish.native_anomaly_effects.time.monotonic", return_value=50):
            await playback.project_resident(client, updated, visit)
        self.assertEqual(client.bridge.command.await_args.args[-1],
            "Prop-Explosive_PowerBox_C_2:0:-|Prop_Explosive_PowerBox_C_4:0:-|Prop_Standing_FuelTank_C_3:0:0")
        self.assertIsNone(roster.snapshot({**host, "save_scope": "d" * 32}, epoch))

    async def test_observer_opacity_waits_for_a_unique_replica_and_updates_its_fade(self):
        epoch = "d" * 32
        host = {"state": "hosting", "map": ANGLER_MAP,
                "pawns": {"guest": {"name": "Guest", "location": [0, 0, 0]}},
                OBSERVER_OPACITY: [[[100, 0, 0], .8, 0], [[350, 0, 0], float("nan"), 1], [[20000, 0, 0], 1, 1]]}
        frame = observer_frame(host, epoch, "Guest")
        self.assertEqual(frame["actors"], [host[OBSERVER_OPACITY][0]])
        game = {"state": "connected", "map": ANGLER_MAP,
                "native_anomaly_positions": [{"kind": "observer", "location": [100, 0, 0]},
                                               {"kind": "observer", "location": [120, 0, 0]}]}
        bridge = Mock(command=AsyncMock(return_value=game))
        await project_observer_opacity(bridge, game, frame, epoch)
        bridge.command.assert_not_awaited()
        game["native_anomaly_positions"].pop()
        game[OBSERVER_OPACITY] = [[[100, 0, 0], .85, 1]]
        await project_observer_opacity(bridge, game, frame, epoch)
        bridge.command.assert_awaited_once_with(
            "native-observer-apply-opacity", ANGLER_MAP, epoch, "100.00000|0.00000|0.00000|0.80000|0.00000", timeout=1.5)

    async def test_angler_colors_require_nearby_unambiguous_replica_and_current_visit(self):
        epoch = "c" * 32
        old, changed = [0, 0, 0, 0, 0, 0], [1, .1, .2, .3, .4, .5]
        host = {"state": "hosting", "map": ANGLER_MAP, "pawns": {"guest": {"name": "Guest", "location": [0, 0, 0]}},
                ANGLER_COLORS: [[[200, 50, 20], changed], [[4000, 10, 20], changed], [[18000, 0, 0], changed]]}
        frame = angler_frame(host, epoch, "Guest")
        self.assertEqual(len(frame["lights"]), 2)
        guest = {"state": "connected", "map": ANGLER_MAP,
                 ANGLER_COLORS: [[[220, 50, 20], old], [[3980, 10, 20], old], [[4020, 10, 20], old]]}
        bridge = Mock(command=AsyncMock(return_value=guest))
        await project_angler_colors(bridge, guest, frame, "b" * 32)
        bridge.command.assert_not_awaited()
        await project_angler_colors(bridge, guest, frame, epoch)
        bridge.command.assert_awaited_once_with(
            "native-angler-apply-colors", ANGLER_MAP, epoch,
            "200.00000|50.00000|20.00000|1.00000|0.10000|0.20000|0.30000|0.40000|0.50000", timeout=1.5)

    async def test_psychic_and_physical_feedback_from_one_hit_both_play_once(self):
        playback = HurtPlayback()
        epoch = "a" * 32
        game = {"state": "connected", "map": "Crossroads", "pawns": {"local": {"name": "GuestPawn"}}}
        frame = {"map": game["map"], "epoch": epoch, "cues": [
            [10, 6, 0, 0, 0, 16], [11, 7, 0, 0, 0, 16],
            [12, 8, 1, 0, 0, 16], [13, 38, 72.5, -24, 8, 4],
            [14, 38, float("inf"), 0, 0, 4],
        ]}
        result = {**game, "ack": {"message": "guest hurt feedback played"}}
        bridge = Mock(command=AsyncMock(return_value=result))
        control = Mock()
        for _ in range(2):
            await playback.sync(bridge, control, game, frame, epoch)
        self.assertEqual([call.kwargs["serial"] for call in control.event.call_args_list], [11, 13])
        self.assertEqual([call.kwargs["sound_mask"] for call in control.event.call_args_list], [16, 4])
        self.assertEqual(bridge.command.await_count, 2)
        bridge.command.assert_awaited_with("native-guest-hurt-play", "Crossroads", epoch, "GuestPawn",
                                           "13", "38", "72.5", "-24", "8", "4", "0", timeout=1.5)

    async def test_guest_hurt_preserves_earlier_hit_sounds_and_retries_unacknowledged_feedback(self):
        playback = HurtPlayback()
        epoch = "a" * 32
        game = {"state": "connected", "map": "Crossroads", "pawns": {"local": {"name": "GuestPawn"}}}
        frame = {"map": game["map"], "epoch": epoch, "cues": [
            [3, 7, 0, 0, 0, 16], [2, 48, 44, -5, 1, 4], [4, 12, 39, -30, 8, 2],
        ]}
        played = {**game, "ack": {"message": "guest hurt feedback played"}}
        duplicate = {**game, "ack": {"message": "guest hurt feedback already played"}}
        bridge = Mock(command=AsyncMock(side_effect=[RuntimeError("overlay unavailable"), played, duplicate]))
        control = Mock()

        for _ in range(3):
            await playback.sync(bridge, control, game, frame, epoch)

        psychic = call("native-guest-hurt-play", "Crossroads", epoch, "GuestPawn",
                       "3", "7", "0", "0", "0", "16", "0", timeout=1.5)
        physical = call("native-guest-hurt-play", "Crossroads", epoch, "GuestPawn",
                        "4", "12", "39", "-30", "8", "6", "1", timeout=1.5)
        self.assertEqual(bridge.command.await_args_list, [psychic, physical, psychic])
        self.assertEqual(control.event.call_args_list, [
            call("native_guest_hurt_unavailable", reason="overlay unavailable"),
            call("native_guest_hurt_played", serial=4, damage=12, sound_mask=6, hit_direction=[39, -30, 8], coalesced=[[2, 48]]),
        ])

    async def test_glass_thread_snap_requires_stock_geometry_and_plays_once(self):
        playback = Playback()
        epoch = "a" * 32
        area = "/Game/Classes/Maps/Maps_Dungeons/Funnel_01_P"
        game = {"state": "connected", "map": area, "pawns": {"local": {"location": [0, 0, 0]}}}
        shape = [30, -60, 0, 430, 108, 25, 4]
        frame = {"map": area, "epoch": epoch, "cues": [
            [1, "glassthread", [100, 25, 4], 1, 1],
            [2, "glassthread", [100, 25, 4], 1, 1, [*shape[:3], 5000, *shape[4:]]],
            [3, "bottle", [100, 25, 4], 1, 1, shape],
            [4, "glassthread", [100, 25, 4], 1, 1, shape],
        ]}
        bridge = Mock(command=AsyncMock(return_value={**game, "ack": {"message": "4:1:0"}}))
        control = Mock()
        for _ in range(2):
            await playback.sync(bridge, control, game, frame, epoch, "host")
        bridge.command.assert_awaited_once_with("native-anomaly-play-cues", area, epoch,
                                                "4|glassthread|100|25|4|1|1|30|-60|0|430|108|25|4", timeout=1.5)
        self.assertEqual(control.event.call_args.args[0], "native_glass_thread_snap_played")
        self.assertEqual(control.event.call_args.kwargs["length"], 430)
        self.assertEqual(control.event.call_args.kwargs["break_point"], [108, 25, 4])

    async def test_spatial_cues_play_once_per_authenticated_visit(self):
        playback = Playback()
        epoch = "a" * 32
        game = {"state": "connected", "map": "Crossroads", "pawns": {"local": {"location": [0, 0, 0]}}}
        frame = {"map": game["map"], "epoch": epoch, "cues": [
            [1, "charge", [100, 0, 0], 1],
            [1, "charge", [100, 0, 0], 1],
            [2, "charge", [4100, 0, 0], 1],
            [3, "blast", [4100, 0, 0], 1],
            [4, "blast", [0, 0, 0], float("inf")],
            [5, "unknown", [0, 0, 0], 1],
            [6, "vortex", [100, 0, 0], 1],
            [8, "electrode", [200, 0, 0], 1.5, .65],
            [9, "electrode", [200, 0, 0], 1, float("inf")],
        ]}
        snapshot = {**game, "ack": {"message": "1:1:0,3:1:0,3:1:0,8:1:0,6:1:1,7:0:0"}}
        bridge = Mock(command=AsyncMock(return_value=snapshot))
        control = Mock()
        self.assertIs(await playback.sync(bridge, control, game, frame, epoch, "host"), snapshot)
        bridge.command.assert_awaited_once_with(
            "native-anomaly-play-cues", game["map"], epoch, "1|charge|100|0|0|1|1", "3|blast|4100|0|0|1|1",
            "6|vortex|100|0|0|1|1", "8|electrode|200|0|0|1.5|0.65", timeout=1.5,
        )
        self.assertEqual([call.kwargs["serial"] for call in control.event.call_args_list], [1, 3, 8, 6])
        self.assertTrue(all(call.kwargs["particles"] for call in control.event.call_args_list))
        self.assertTrue(control.event.call_args.kwargs["animated"])
        await playback.sync(bridge, control, game, frame, epoch, "host")
        await playback.sync(bridge, control, game, frame, "b" * 32, "host")
        self.assertEqual(bridge.command.await_count, 1)

    async def test_prop_break_plays_only_the_nearby_stock_cue_without_a_live_actor(self):
        epoch = "a" * 32
        area = "/Game/Classes/Maps/Maps_Dungeons/Tut_Dock_P"
        game = {"state": "connected", "map": area, "pawns": {"local": {"location": [0, 0, 0]}}}
        for kind in PROP_BREAK_CUES:
            with self.subTest(kind=kind):
                bridge = Mock(command=AsyncMock(return_value={**game, "ack": {"message": "7:1:0"}}))
                control = Mock()
                playback = Playback()
                frame = {"map": area, "epoch": epoch, "cues": [
                    [7, kind, [100, 50, 2], 1, 1],
                    [7, kind, [100, 50, 2], 1, 1],
                    [8, kind, [8001, 0, 0], 1, 1],
                    [9, kind, [100, 50, 2], 2, 1],
                    [10, kind, [100, 50, 2], 1, .5],
                ]}
                await playback.sync(bridge, control, game, frame, "b" * 32, "host")
                await playback.sync(bridge, control, {**game, "state": "hosting"}, frame, epoch, "host")
                bridge.command.assert_not_awaited()

                for _ in range(2):
                    await playback.sync(bridge, control, game, frame, epoch, "host")
                bridge.command.assert_awaited_once_with(
                    "native-anomaly-play-cues", area, epoch, f"7|{kind}|100|50|2|1|1", timeout=1.5,
                )
                event = "native_bottle_break_played" if kind == "bottle" else "native_prop_break_played"
                control.event.assert_called_once_with(
                    event, cue=kind, serial=7, location=[100, 50, 2], map=area,
                    particles=True, animated=False, scale=1, volume=1,
                )

    async def test_partial_anomaly_acknowledgment_retries_only_the_missing_cue(self):
        playback = Playback()
        epoch = "a" * 32
        game = {"state": "connected", "map": "Crossroads", "pawns": {"local": {"location": [0, 0, 0]}}}
        frame = {"map": game["map"], "epoch": epoch, "cues": [
            [1, "charge", [100, 0, 0], 1], [2, "blast", [100, 0, 0], 1],
        ]}
        bridge = Mock(command=AsyncMock(side_effect=[
            {**game, "ack": {"message": "1:1:0"}},
            {**game, "ack": {"message": "2:already"}},
        ]))
        control = Mock()
        for _ in range(3):
            await playback.sync(bridge, control, game, frame, epoch, "host")
        self.assertEqual(bridge.command.await_count, 2)
        bridge.command.assert_awaited_with(
            "native-anomaly-play-cues", game["map"], epoch, "2|blast|100|0|0|1|1", timeout=1.5)
        self.assertEqual([call.kwargs["serial"] for call in control.event.call_args_list], [1])

    async def test_lightning_retries_in_the_current_visit_without_replaying_a_received_strike(self):
        playback = LightningPlayback()
        epoch = "a" * 32
        other_epoch = "b" * 32
        game = {"state": "connected", "map": "Crossroads",
                "native_world_view": {"mode": "applied", "map": "Crossroads", "epoch": epoch}}
        fields = "native-weather-lightning\t7\t1.5\t-600.5\t200\t50\t-67\t15\t0".split("\t")
        strike = parse_lightning(fields)
        proof = parse_lightning_playback(
            ["native-weather-lightning-played", other_epoch, fields[1], *fields[3:], "1", "0", "0", "0"])
        self.assertTrue(proof["flash_registered"])
        self.assertFalse(proof["audio_component"])
        with self.assertRaises(ValueError):
            parse_lightning([*fields[:-1], "nan"])
        host = {"state": "hosting", "map": game["map"], LIGHTNING: [strike]}
        incoming = lightning_frame(host, game["map"], .5)
        self.assertEqual(incoming[0]["ttl"], 1.0)
        self.assertEqual(lightning_frame(host, game["map"], 1.8), [])
        self.assertEqual(lightning_frame(host, "Observatory", 0), [])

        bridge = Mock(command=AsyncMock(side_effect=[
            TimeoutError("missing receipt"), {**game, "ack": {"message": "duplicate"}},
            {**game, "ack": {"message": "played"}, LIGHTNING_PLAYBACK: proof},
        ]))
        control = Mock()
        await playback.sync(bridge, control, game, incoming, other_epoch)
        await playback.sync(bridge, control, game, incoming, epoch, snapshot_age=2)
        bridge.command.assert_not_awaited()

        for _ in range(3):
            await playback.sync(bridge, control, game, incoming, epoch)
        self.assertEqual(bridge.command.await_count, 2)
        bridge.command.assert_awaited_with(
            "native-weather-lightning-play", epoch, "7", "-600.5", "200.0", "50.0", "-67.0", "15.0", "0.0",
            timeout=1.5,
        )
        view = {**game["native_world_view"], "epoch": other_epoch}
        await playback.sync(bridge, control, {**game, "native_world_view": view}, incoming, other_epoch)
        self.assertEqual(bridge.command.await_count, 3)
        control.event.assert_any_call("native_weather_lightning_played", serial=7,
                                      position=[-600.5, 200.0, 50.0], rotation=[-67.0, 15.0, 0.0],
                                      flash_registered=True, bolt_component=False, blast_component=False, audio_component=False)

    async def test_active_weather_warnings_retry_by_source_without_replaying_an_older_cue(self):
        playback = SirenPlayback()
        epoch = "a" * 32
        game = {"state": "connected", "map": "Crossroads",
                "native_world_view": {"mode": "applied", "map": "Crossroads", "epoch": epoch}}
        first = "/Game/Maps/CrossRoads_P.CrossRoads_P:PersistentLevel.AlarmSiren_BP_C_1"
        second = "/WeatherMod/Maps/RidgeWeather.Weather:PersistentLevel.AlarmSiren_BP_C_2"
        warnings = [[1, first, 1, 20], [2, second, 3, 20], [3, first, 2, 20]]
        bridge = Mock(command=AsyncMock(side_effect=[
            TimeoutError("no receipt"),
            {**game, "ack": {"message": "stock weather siren played"}},
            {**game, "ack": {"message": "weather siren already played"}},
        ]))
        control = Mock()
        with patch("tools.silverfish.native_weather_view.time") as clock:
            clock.monotonic.return_value = 100
            await playback.sync(bridge, control, game, warnings, epoch)
            clock.monotonic.return_value = 100.1
            await playback.sync(bridge, control, game, warnings, epoch)
            self.assertEqual(bridge.command.await_count, 2)
            clock.monotonic.return_value = 100.5
            await playback.sync(bridge, control, game, warnings, epoch)
        self.assertEqual([call.args[2:5] for call in bridge.command.await_args_list],
                         [("3", first, "2"), ("2", second, "3"), ("3", first, "2")])
        self.assertEqual([call.kwargs["serial"] for call in control.event.call_args_list
                          if call.args == ("native_weather_siren_played",)], [2])
        await playback.sync(bridge, control, game, [[4, first, 4, 3]], epoch, snapshot_age=4)
        self.assertEqual(bridge.command.await_count, 3)

    async def test_compact_siren_reply_checks_visit_and_keeps_the_current_snapshot(self):
        epoch, nonce = "a" * 32, "b" * 32
        area, pawn = "Crossroads", "local guest pawn"
        source = "/WeatherMod/Maps/Ridge.Ridge:PersistentLevel.AlarmSiren_BP_C_1"
        request = (nonce, SIREN_PLAY, epoch, "3", source, "2", "10")
        raw = f"{SIREN_REPLY}\t1\t{nonce}\t{area}\t{pawn}\t{epoch}\t3\taccepted\tstock weather siren played\n"
        result = Bridge._local_siren_reply(raw, request)
        game = {"state": "connected", "map": area, "pawns": {"local": {"name": pawn}},
                "native_world_view": {"mode": "applied", "map": area, "epoch": epoch}}
        bridge, control = Mock(command=AsyncMock(return_value=result)), Mock()
        playback = SirenPlayback()
        warnings = [[3, source, 2, 10.0]]
        self.assertIs(await playback.sync(bridge, control, game, warnings, epoch), game)
        self.assertIs(await playback.sync(bridge, control, game, warnings, epoch), game)
        bridge.command.assert_awaited_once()
        control.event.assert_called_once_with("native_weather_siren_played", cue=2, source=source, serial=3,
                                              local_reply_bytes=len(raw))
        other = {**game, "pawns": {"local": {"name": "replacement pawn"}}}
        self.assertIs(await SirenPlayback().sync(bridge, control, other, warnings, epoch), other)
        self.assertEqual(control.event.call_args.args, ("native_weather_siren_unavailable",))
        with self.assertRaises(RuntimeError):
            Bridge._local_siren_reply(raw.replace(epoch, "c" * 32), request)

    async def test_sensor_projection_only_updates_changed_placed_actors_in_the_current_visit(self):
        epoch = "b" * 32
        area = "/Game/Classes/Maps/Maps_Dungeons/Funnel_01_P"
        path = f"{area}.Funnel_01_P:PersistentLevel.VortexTrap_BP_C_"
        header = f"schema\t1\nseq\t1\nsession\tclient\tconnected\t{area}\t0\t1\n"
        status = (f"{header}native-vortex-placement\t{path}1\t0\t0\t110\n"
                  f"native-vortex-placement\t{path}2\t0\t0\t150\n"
                  "native-vortex-placement\t-\t0\t0\t100\n"
                  "native-vortex-sensor\t-\t1\t2\t3\t0\t0\t195\t1\t2\t198\t4\t5\t6\n")
        game = Bridge(None, None)._parse_status(status)
        self.assertEqual(game[VORTEX_SENSORS], [
            {"path": path + "1", "relative": [0, 0, 110]}, {"path": path + "2", "relative": [0, 0, 150]},
            {"path": None, "relative": [0, 0, 195], "root": [1, 2, 3], "center": [1, 2, 198], "visual": [4, 5, 6]},
        ])
        frame = {"map": area, "epoch": epoch, "sensors": [
            [path + "1", [0, 0, 185]], [path + "2", [0, 0, 150]], [path + "3", [0, 0, 102]], [None, [0, 0, 185]],
        ]}
        bridge = Mock(command=AsyncMock(return_value=game))
        await project_sensors(bridge, game, frame, "a" * 32)
        bridge.command.assert_not_awaited()
        await project_sensors(bridge, game, frame, epoch)
        bridge.command.assert_awaited_once_with("native-vortex-apply-sensors", area, epoch, f"{path}1|0|0|185", timeout=1.5)

    async def test_electrode_phases_address_placed_and_unique_generated_actors(self):
        epoch = "b" * 32
        game = {"state": "connected", "map": "Lab", ELECTRODE_PHASES: [
            {"path": "Destroyed", "location": [10, 0, 0], "phase": 1},
            {"path": None, "location": [20, 0, 0], "phase": 0},
            {"path": None, "location": [30, 0, 0], "phase": 0},
            {"path": None, "location": [31, 0, 0], "phase": 0},
        ]}
        frame = {"map": "Lab", "epoch": epoch, "electrodes": [
            ["Destroyed", [10, 0, 0], 2], [None, [20, 0, 0], 1],
            [None, [30, 0, 0], 1], [None, [20, 0, 0], 2], ["Missing", [40, 0, 0], 1],
        ]}
        bridge = Mock(command=AsyncMock(return_value=game))
        await project_electrodes(bridge, game, frame, "a" * 32)
        bridge.command.assert_not_awaited()
        await project_electrodes(bridge, game, frame, epoch)
        bridge.command.assert_awaited_once_with(
            "native-electrode-apply-phase", "Lab", epoch, "Destroyed|10|0|0|2", "-|20|0|0|1", timeout=1.5)

    async def test_canister_projection_only_sends_changed_actors_in_the_current_guest_visit(self):
        epoch = "b" * 32
        game = {"state": "connected", "map": "Crossroads", CANISTERS: {
            "Removed": {"phase": 1}, "Igniting": {"phase": 0}, "StillCold": {"phase": 0}, "Invalid": {"phase": 0},
        }}
        frame = {"map": "Crossroads", "epoch": epoch, "props": {
            "Removed": 2, "Igniting": 1, "StillCold": 0, "Missing": 1, "Invalid": True,
        }}
        bridge = Mock(command=AsyncMock(return_value=game))
        await project_canisters(bridge, game, frame, "a" * 32)
        bridge.command.assert_not_awaited()
        await project_canisters(bridge, game, frame, epoch)
        bridge.command.assert_awaited_once_with(
            "native-canister-apply", "Crossroads", epoch, "Removed|2", "Igniting|1", timeout=1.5)

    async def test_fuel_drum_cooling_and_blast_playback_are_independent(self):
        epoch = "a" * 32
        area = ANGLER_MAP
        drum = f"{area}.CrossRoads_P:PersistentLevel.Prop_FeulDrum_C_33"
        game = {"state": "connected", "map": area, "pawns": {"local": {"location": [0, 0, 0]}},
                CANISTERS: {drum: {"phase": 1}}}
        cooled = {**game, CANISTERS: {drum: {"phase": 0}}}
        bridge = Mock(command=AsyncMock(return_value=cooled))
        control = Mock()
        frame = {"map": area, "epoch": epoch, "props": {drum: 0}}
        self.assertIs(await project_canisters(bridge, game, frame, epoch), cooled)
        self.assertIs(await project_canisters(bridge, cooled, frame, epoch), cooled)
        bridge.command.assert_awaited_once_with("native-canister-apply", area, epoch, f"{drum}|0", timeout=1.5)
        control.event.assert_not_called()

        cue = {"map": area, "epoch": epoch, "cues": [[1, "fueldrum", [20, 0, 0], 1, 1]]}
        bridge.command.return_value = {**cooled, "ack": {"message": "1:1:0"}}
        playback = Playback()
        for _ in range(2):
            await playback.sync(bridge, control, cooled, cue, epoch, "host")
        bridge.command.assert_awaited_with("native-anomaly-play-cues", area, epoch, "1|fueldrum|20|0|0|1|1", timeout=1.5)
        control.event.assert_called_once_with(
            "native_fuel_drum_effect_played", cue="fueldrum", serial=1, location=[20, 0, 0],
            map=area, particles=True, animated=False, scale=1, volume=1)

    async def test_fixed_prop_projection_repairs_both_stock_flag_and_mesh(self):
        epoch = "c" * 32
        game = {"state": "connected", "map": "Dry Dock", FIXED_EXPLOSIVES: {
            "Broken": {"destroyed": False, "damaged_mesh": False},
            "Reset": {"destroyed": True, "damaged_mesh": True},
            "WrongMesh": {"destroyed": True, "damaged_mesh": False},
            "Matching": {"destroyed": True, "damaged_mesh": True},
        }}
        frame = {"map": "Dry Dock", "epoch": epoch, "props": {
            "Broken": True, "Reset": False, "WrongMesh": True, "Matching": True, "Unknown": True,
        }}
        bridge = Mock(command=AsyncMock(return_value=game))
        await project_fixed_explosives(bridge, game, frame, "b" * 32)
        bridge.command.assert_not_awaited()
        await project_fixed_explosives(bridge, game, frame, epoch)
        bridge.command.assert_awaited_once_with(
            "native-fixed-explosives-apply", "Dry Dock", epoch, "Broken|1", "Reset|0", "WrongMesh|1", timeout=1.5)

    def test_fixed_prop_status_expands_a_placed_id_in_its_current_map(self):
        area = "/Game/Classes/Maps/Maps_Dungeons/DryDock_P"
        actor = "Prop_Explosive_PowerBox_C_5"
        path = f"{area}.DryDock_P:PersistentLevel.{actor}"
        header = f"schema\t1\nsession\tclient\tconnected\t{area}\t1\t0\n"
        bridge = Bridge(None, None)
        def status(identity):
            return bridge._parse_status(header + f"native-fixed-explosive\t{identity}\t1\t1\t/Game/Wreck.Wreck\t0\t-\n")
        self.assertEqual(status("@" + actor)[FIXED_EXPLOSIVES], status(path)[FIXED_EXPLOSIVES])
        self.assertEqual(status("@" + actor)[FIXED_EXPLOSIVES][path]["destroyed"], True)
        self.assertEqual(status("@../" + actor)[FIXED_EXPLOSIVES], {})

    def test_resident_stock_fixed_prop_accepts_qualified_child_name_from_mounted_map(self):
        area = "/CommunityMaps/Shelter"
        actor = "Mod_Fixed_Explosive_C_19"
        row = f"native-resident-fixed-explosive\t@{actor}\t1\t1\t/CommunityMaps/Meshes/Wreck.Wreck\t0\t-\n"
        header = f"schema\t1\nsession\thost\thosting\t{area}\t1\t0\n"
        bridge = Bridge(None, None)
        self.assertNotIn(FIXED_EXPLOSIVES, bridge._parse_status(header + row))
        observed = bridge._parse_status(header + "native-resident-host-status\t1\n" + row)
        self.assertEqual(observed[FIXED_EXPLOSIVES][f"{area}.Shelter:PersistentLevel.{actor}"]["destroyed"], True)
        streamed = f"/CommunityMaps/Pump-Room_Instance17.Pump-Room:PersistentLevel.{actor}"
        observed = bridge._parse_status(header + "native-resident-host-status\t1\n" + row + row.replace("@" + actor, streamed))
        self.assertTrue(observed[FIXED_EXPLOSIVES][streamed]["destroyed"])

    async def test_fixed_tank_projects_flames_and_wreck_without_changing_other_props(self):
        epoch = "a" * 32
        game = {"state": "connected", "map": "Forest", FIXED_EXPLOSIVES: {
            "Tank": {"destroyed": False, "damaged_mesh": False, "burning": False},
            "Wreck": {"destroyed": False, "damaged_mesh": False, "burning": True},
            "Box": {"destroyed": False, "damaged_mesh": False},
        }}
        frame = {"map": "Forest", "epoch": epoch, "props": {"Tank": False, "Wreck": True, "Box": False},
                 "burning": {"Tank": True, "Wreck": False, "Box": True}}
        bridge = Mock(command=AsyncMock(return_value=game))
        await project_fixed_explosives(bridge, game, frame, epoch)
        bridge.command.assert_awaited_once_with(
            "native-fixed-explosives-apply", "Forest", epoch, "Tank|0|1", "Wreck|1", timeout=1.5)

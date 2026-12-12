import asyncio
import ctypes
import json
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from types import SimpleNamespace
from unittest.mock import AsyncMock, MagicMock, Mock, patch

from tools.silverfish.local_bridge import LocalBridge, LocalCommandDeferred, WEAPON_CUES_LIMIT
from tools.silverfish.native_footsteps import PLAYER_ROWS
from tools.silverfish.native_weapon_fire_view import Playback, RESIDENT_PLAY, _captured, relay, relay_resident_host
from tools.silverfish.runtime import Bridge


class ItemUseCueTests(unittest.IsolatedAsyncioTestCase):
    item = "/Game/Classes/Items/Item_Bandage.Item_Bandage_C"
    epoch = "1" * 32
    area = "/Game/Classes/Maps/Maps_OverWorld/Observitory_P"

    async def test_native_shots_use_current_pawn_and_never_wait_for_the_local_lane(self):
        pawn, save, session = "Player_FP_C CurrentPawn", "2" * 32, "3" * 32
        game = {"state": "connected", "map": self.area, "pawns": {"local": {"name": pawn}}, "save_scope": save}
        sound = [1, "dry", 1.0, 2.0, 3.0]
        invalid = [2, "cycle", 4, "/Game/Classes/Weapons/Gun.Gun_C", "/Game/Classes/Weapons/Wep_Assets/Wep_Anim/A.B"]
        packet = lambda epoch, cue: json.dumps([self.area, epoch, cue]).encode("ascii")
        control = Mock()
        bridge = SimpleNamespace(command=AsyncMock(return_value={
            "state": "connected", "map": self.area, "pawn": pawn, "ack": {"message": "1:dry"}}))
        playback = Playback()
        await playback.sync(bridge, control, game,
                            [packet("4" * 32, sound), packet(self.epoch, invalid), packet(self.epoch, sound)],
                            self.epoch, resident_session=session)
        bridge.command.assert_awaited_once_with(
            RESIDENT_PLAY, self.area, self.epoch, f"{session}@{save}@{pawn}", "1|dry|1.00|2.00|3.00",
            timeout=.15, update_status=False, skip_if_busy=True)
        control.event.assert_called_once_with("native_weapon_dry_fire_played", serial=1)

    def test_native_capture_accepts_cooked_mounted_weapon_identity(self):
        mounted = "/Frontier-Pack/Guns/Carbine.Carbine_C"
        record = f"{self.area}\n1|{mounted}|1|2|3|0|0|0|1|1|0\n"
        self.assertEqual(_captured(record), (self.area, []))
        self.assertEqual(_captured(record, resident=True)[1][0][1], mounted)

    async def test_resident_throw_sound_carries_its_source_and_only_accepts_the_current_visit(self):
        sound = "/Frontier-Pack/Sounds/Throw.Throw"
        record = f"{self.area}\n1|throw-sound|{sound}|1.5|2|3|42\n2|throw-sound|{sound}|1|2|3|-1\n"
        self.assertEqual(_captured(record), (self.area, []))
        area, cues = _captured(record, resident=True)
        self.assertEqual(cues, [[1, "throw-sound", sound, 1.5, 2., 3., 42]])
        pawn, save = "Player_FP_C CurrentPawn", "2" * 32
        game = {"state": "connected", "map": area, "pawns": {"local": {"name": pawn}}, "save_scope": save}
        control = Mock()
        bridge = SimpleNamespace(command=AsyncMock(return_value={
            "state": "connected", "map": area, "pawn": pawn, "ack": {"message": "1:throw_sound"}}))
        packet = lambda visit: json.dumps([area, visit, cues[0]]).encode("ascii")
        playback = Playback()
        await playback.sync(bridge, control, game, [packet("3" * 32), packet(self.epoch)], self.epoch,
                            resident_session=self.epoch)
        await playback.sync(bridge, control, game, [packet(self.epoch)], self.epoch, resident_session=self.epoch)
        bridge.command.assert_awaited_once_with(
            RESIDENT_PLAY, area, self.epoch, f"{self.epoch}@{save}@{pawn}", f"1|throw-sound|{sound}|1.5|2.0|3.0|42",
            timeout=.15, update_status=False, skip_if_busy=True)
        control.event.assert_called_once_with("native_avatar_throw_sound_played", serial=1, sound=sound, player_id=42)

    async def test_native_shot_has_one_cue_with_the_exact_recoil_source(self):
        weapon = "/Game/Classes/Weapons/Wep_RustyPistol.Wep_RustyPistol_C"
        shot = f"4|{weapon}|1|2|3|0|0|0|1|1|0|14|-2|1|0|5|0|0|0.32"
        over_limit = shot.replace("|14|-2|", "|14|-31|").replace("4|", "5|", 1)
        area, rows = _captured(f"{self.area}\n{shot}\n{over_limit}\n", resident=True)
        self.assertEqual(len(rows), 1)
        self.assertEqual(rows[0][11:19], [14, -2., 1., 0., 5., 0., 0., .32])
        pawn, save = "Player_FP_C CurrentPawn", "2" * 32
        game = {"state": "connected", "map": area, "pawns": {"local": {"name": pawn}}, "save_scope": save}
        control = Mock()
        bridge = SimpleNamespace(command=AsyncMock(return_value={
            "state": "connected", "map": area, "pawn": pawn, "ack": {"message": "4:1:1:1:1"}}))
        packet = json.dumps([area, self.epoch, rows[0]]).encode("ascii")
        await Playback().sync(bridge, control, game, [packet], self.epoch, resident_session=self.epoch)
        bridge.command.assert_awaited_once_with(RESIDENT_PLAY, area, self.epoch, f"{self.epoch}@{save}@{pawn}",
            f"4|{weapon}|1.00|2.00|3.00|0.00|0.00|0.00|1.00|1.00|0.00|14|-2.00|1.00|0.00|5.00|0.00|0.00|0.32",
            timeout=.15, update_status=False, skip_if_busy=True)
        control.event.assert_called_once_with("native_weapon_shot_played", serial=4, weapon=weapon,
                                              muzzle_flash=True, audio_component=True, stock_sound=True, recoil=True)

    async def test_resident_melee_preserves_the_stock_clip_and_uses_the_current_visit(self):
        record = (f"{self.area}\n"
                  "5|melee|13|overhead|0.65|0.2\n"
                  "6|melee|13|invalid|0.65|0.0\n"
                  "7|melee|13|slash|0.65|0.8\n")
        area, cues = _captured(record, resident=True)
        self.assertEqual(cues, [[5, "melee", 13, "overhead", .65, .2]])
        pawn, save = "Player_FP_C CurrentPawn", "2" * 32
        game = {"state": "connected", "map": area, "pawns": {"local": {"name": pawn}}, "save_scope": save}
        control = Mock()
        bridge = SimpleNamespace(command=AsyncMock(return_value={
            "state": "connected", "map": area, "pawn": pawn, "ack": {"message": "5:melee"}}))
        packet = lambda visit: json.dumps([area, visit, cues[0]]).encode("ascii")
        playback = Playback()
        await playback.sync(bridge, control, game, [packet("3" * 32), packet(self.epoch)], self.epoch,
                            resident_session=self.epoch)
        await playback.sync(bridge, control, game, [packet(self.epoch)], self.epoch,
                            resident_session=self.epoch)
        bridge.command.assert_awaited_once_with(
            RESIDENT_PLAY, area, self.epoch, f"{self.epoch}@{save}@{pawn}", "5|melee|13|overhead|0.65|0.2",
            timeout=.15, update_status=False, skip_if_busy=True)
        control.event.assert_called_once_with("native_avatar_melee_played", serial=5, player_id=13,
                                              clip="Standing_Melee_Attack_Downward")

    async def test_resident_host_relays_a_stock_swing_for_the_admitted_guest(self):
        pawn = "Player_FP_C AdmittedPawn"
        game = {"state": "hosting", "map": self.area, PLAYER_ROWS: {pawn: 13}}
        host = SimpleNamespace(stopping=False, transitioning=False, zone_epoch=self.epoch, last_game=game,
                               control=Mock(), authenticated_guest=lambda sender: ("guest", "character"),
                               native_recipients=lambda: {"character": {"pawn": pawn, "connected": True}})
        transport = Mock()
        bridge = SimpleNamespace(local_bridge=None)

        async def arrivals(*, wake):
            receive = transport.set_weapon_shot_handler.call_args.args[0]
            for cue in ([1, "melee", 27, "slash", .7, 0], [2, "melee", 13, "slash", .7, 0],
                        [3, "npc-impact", sound, 1, 2, 3], [4, turret, 1, 2, 3, 0, 0, 0, 1, 1, 0],
                        [5, "melee-impact", sound, 1, 2, 3], [6, "throw-sound", sound, 1, 2, 3, 13]):
                receive("peer", json.dumps([self.area, self.epoch, cue]).encode())
            yield None

        sound = "/Game/Assets/Sounds/Contact.Contact"
        turret = "/Game/Classes/NPCs/Turret_Cannon_01_BP.Turret_Cannon_01_BP_C"
        with patch("tools.silverfish.native_weapon_fire_view.network_ticks", arrivals), patch.object(
                Playback, "sync", new_callable=AsyncMock) as local:
            await relay_resident_host(host, bridge, transport)
        transport.send_weapon_shots.assert_called_once()
        frames, allowed = transport.send_weapon_shots.call_args.args
        self.assertEqual([json.loads(frame) for frame in frames],
                         [[self.area, self.epoch, [1, "melee", 13, "slash", .7, 0]],
                          [self.area, self.epoch, [2, "melee-impact", sound, 1, 2, 3]]])
        self.assertFalse(allowed("peer"))
        local.assert_awaited_once_with(bridge, host.control, game, frames, self.epoch, resident_session=self.epoch)

    async def test_resident_cycle_qualifies_the_exact_guest_and_replays_once_on_the_observer(self):
        pawn, save = "Player_FP_C AdmittedPawn", "2" * 32
        weapon = "/Frontier-Pack/Guns/Carbine.Carbine_C"
        clip = "/Frontier-Pack/Clips/ReloadClip.ReloadClip"
        game = {"state": "hosting", "map": self.area, PLAYER_ROWS: {pawn: 13},
                "pawns": {"local": {"name": "Player_FP_C Host"}}, "save_scope": save}
        host = SimpleNamespace(stopping=False, transitioning=False, zone_epoch=self.epoch, last_game=game,
                               control=Mock(), authenticated_guest=lambda sender: ("guest", "character"),
                               native_recipients=lambda: {"character": {"pawn": pawn, "connected": True}})
        packet = lambda serial, player, visit: json.dumps(
            [self.area, visit, [serial, "cycle", player, weapon, clip]]).encode()
        transport = Mock()
        bridge = SimpleNamespace(local_bridge=None, command=AsyncMock(return_value={
            "state": "hosting", "map": self.area, "pawn": "Player_FP_C Host", "ack": {"message": "1:cycle"}}))

        async def arrivals(*, wake):
            receive = transport.set_weapon_shot_handler.call_args.args[0]
            for row in (packet(1, 27, self.epoch), packet(2, 13, save),
                        packet(2, 13, self.epoch), packet(2, 13, self.epoch)):
                receive("peer", row)
            yield None

        record = f"{self.area}\n1|cycle|13|{weapon}|{clip}\n"
        self.assertEqual(_captured(record), (self.area, []))
        self.assertEqual(_captured(record, resident=True), (self.area, [[1, "cycle", 13, weapon, clip]]))
        with patch("tools.silverfish.native_weapon_fire_view.network_ticks", arrivals):
            await relay_resident_host(host, bridge, transport)
        frames, allowed = transport.send_weapon_shots.call_args.args
        self.assertEqual(frames, [json.dumps([self.area, self.epoch, [1, "cycle", 13, weapon, clip]],
                                             separators=(",", ":")).encode("ascii")])
        self.assertFalse(allowed("peer"))
        bridge.command.assert_awaited_once_with(
            RESIDENT_PLAY, self.area, self.epoch, f"{self.epoch}@{save}@Player_FP_C Host", f"1|cycle|13|{weapon}|{clip}",
            timeout=.15, update_status=False, skip_if_busy=True)
        host.control.event.assert_called_once_with("native_avatar_cycle_played", serial=1, player_id=13,
                                                  weapon=weapon, clip=clip)

    async def test_resident_use_reports_the_consumable_for_only_the_admitted_player(self):
        pawn, save = "Player_FP_C AdmittedPawn", "2" * 32
        listener = "Player_FP_C Host"
        game = {"state": "hosting", "map": self.area, PLAYER_ROWS: {pawn: 13},
                "pawns": {"local": {"name": listener}}, "save_scope": save}
        host = SimpleNamespace(stopping=False, transitioning=False, zone_epoch=self.epoch, last_game=game,
                               control=Mock(), authenticated_guest=lambda sender: ("guest", "character"),
                               native_recipients=lambda: {"character": {"pawn": pawn, "connected": True}})
        transport = Mock()
        bridge = SimpleNamespace(local_bridge=None, command=AsyncMock(return_value={
            "state": "hosting", "map": self.area, "pawn": listener,
            "ack": {"message": "1:consume,1:consume_visual"}}))

        async def arrivals(*, wake):
            receive = transport.set_weapon_shot_handler.call_args.args[0]
            for visit, cue in ((self.epoch, [1, "consume", self.item, 1, 2, 3]),
                               (self.epoch, [2, "consume", self.item, 1, 2, 3, 27]),
                               (save, [3, "consume", self.item, 1, 2, 3, 13]),
                               (self.epoch, [3, "consume", self.item, 1, 2, 3, 13]),
                               (self.epoch, [3, "consume", self.item, 1, 2, 3, 13])):
                receive("peer", json.dumps([self.area, visit, cue]).encode())
            self.assertTrue(wake.is_set())
            yield None

        with patch("tools.silverfish.native_weapon_fire_view.network_ticks", arrivals):
            await relay_resident_host(host, bridge, transport)
        frames, allowed = transport.send_weapon_shots.call_args.args
        self.assertEqual([json.loads(frame) for frame in frames],
                         [[self.area, self.epoch, [1, "consume", self.item, 1, 2, 3, 13]]])
        self.assertFalse(allowed("peer"))
        bridge.command.assert_awaited_once_with(
            RESIDENT_PLAY, self.area, self.epoch, f"{self.epoch}@{save}@{listener}",
            f"1|consume|{self.item}|1|2|3|13",
            timeout=.15, update_status=False, skip_if_busy=True)
        self.assertEqual(host.control.event.call_count, 2)

    async def test_resident_npc_swing_is_published_only_from_the_host_capture(self):
        clip = "/Frontier-Pack/Npcs/Swing.Swing"
        placed = f"{self.area}.{self.area.rsplit('/', 1)[-1]}:PersistentLevel.FriendlyGuard_7"
        captured = (f"{self.area}\n9|npc-melee|17|{clip}|1.3|0.2|0.3\n"
                    f"10|npc-melee|{placed}|{clip}|1|0.2|0.3\n"
                    f"11|npc-melee|{placed}.Mesh|{clip}|1|0.2|0.3\n").encode()
        self.assertEqual(_captured(captured.decode()), (self.area, []))
        self.assertEqual(_captured(captured.decode(), resident=True),
                         (self.area, [[9, "npc-melee", 17, clip, 1.3, .2, .3],
                                      [10, "npc-melee", placed, clip, 1., .2, .3]]))
        transport = Mock()
        game = {"state": "hosting", "map": self.area}
        host = SimpleNamespace(stopping=False, transitioning=False, zone_epoch=self.epoch, last_game=game,
                               control=Mock(), authenticated_guest=lambda sender: ("guest", "character"))
        mailbox = SimpleNamespace(local_weapon_cues_available=True, take_local_weapon_cues=lambda: captured)
        bridge = SimpleNamespace(local_bridge=mailbox)

        async def arrivals(*, wake):
            receive = transport.set_weapon_shot_handler.call_args.args[0]
            for serial, source in enumerate((42, placed), start=1):
                forged = [serial, "npc-melee", source, clip, 1., .1, .2]
                receive("peer", json.dumps([self.area, self.epoch, forged]).encode())
            yield None

        with patch("tools.silverfish.native_weapon_fire_view.network_ticks", arrivals), patch.object(
                Playback, "sync", new_callable=AsyncMock) as local:
            await relay_resident_host(host, bridge, transport)
        transport.send_weapon_shots.assert_called_once()
        frames, allowed = transport.send_weapon_shots.call_args.args
        self.assertEqual([json.loads(frame) for frame in frames],
                         [[self.area, self.epoch, [1, "npc-melee", 17, clip, 1.3, .2, .3]],
                          [self.area, self.epoch, [2, "npc-melee", placed, clip, 1., .2, .3]]])
        self.assertTrue(allowed("peer"))
        local.assert_not_awaited()

        pawn, save = "Player_FP_C CurrentPawn", "2" * 32
        game = {"state": "connected", "map": self.area, "pawns": {"local": {"name": pawn}}, "save_scope": save}
        accepted = {"state": "connected", "map": self.area, "pawn": pawn, "ack": {"message": "2:npc_melee"}}
        client = SimpleNamespace(command=AsyncMock(return_value=accepted))
        control = Mock()
        await Playback().sync(client, control, game, frames[1:], "3" * 32, resident_session=self.epoch)
        client.command.assert_not_awaited()
        await Playback().sync(client, control, game, frames[1:], self.epoch, resident_session=self.epoch)
        client.command.assert_awaited_once_with(
            RESIDENT_PLAY, self.area, self.epoch, f"{self.epoch}@{save}@{pawn}",
            f"2|npc-melee|{placed}|{clip}|1.0|0.2|0.3", timeout=.15, update_status=False, skip_if_busy=True)
        control.event.assert_called_once_with("native_npc_melee_received", serial=2, actor_id=placed, clip=clip)

    async def test_dream_use_reaches_observers_without_reusing_the_visit_serial(self):
        stardust = "/Game/Classes/Items/Artifacts/Art_DreamDust.Art_DreamDust_C"
        transport = Mock()
        host = SimpleNamespace(stopping=False, transitioning=False, resident_dream_presenting=False,
                               zone_epoch=self.epoch, last_game={"state": "hosting", "map": self.area},
                               authenticated_guest=lambda sender: ("guest", "character"))
        mailbox = SimpleNamespace(local_weapon_cues_available=True, take_local_weapon_cues=Mock(side_effect=[
            f"{self.area}\n7|dry|1|2|3\n".encode(),
            f"{self.area}\n8|dry|1|2|3\n".encode(),
            f"{self.area}\n9|consume|{stardust}|1|2|3|17\n10|dry|1|2|3\n".encode(),
            f"{self.area}\n11|consume|{stardust}|1|2|3|17\n".encode(),
        ]))

        async def phases(*, wake):
            yield None
            host.transitioning = True
            yield None
            host.resident_dream_presenting = True
            receive = transport.set_weapon_shot_handler.call_args.args[0]
            receive("peer", json.dumps([self.area, self.epoch, [1, "consume", self.item, 1, 2, 3, 13]]).encode())
            self.assertFalse(wake.is_set())
            yield None
            host.resident_dream_presenting = False
            yield None

        with patch("tools.silverfish.native_weapon_fire_view.network_ticks", phases):
            await relay_resident_host(host, SimpleNamespace(local_bridge=mailbox), transport)
        self.assertEqual([json.loads(frame) for call in transport.send_weapon_shots.call_args_list
                          for frame in call.args[0]],
                         [[self.area, self.epoch, [1, "dry", 1, 2, 3]],
                          [self.area, self.epoch, [2, "consume", stardust, 1, 2, 3, 17]]])

    async def test_native_cue_can_retry_before_entering_the_busy_bridge(self):
        pawn = "Player_FP_C CurrentPawn"
        game = {"state": "hosting", "map": self.area, "pawns": {"local": {"name": pawn}}, "save_scope": "2" * 32}
        receipt = {"state": "hosting", "map": self.area, "pawn": pawn, "ack": {"message": "1:dry"}}
        packet = json.dumps([self.area, self.epoch, [1, "dry", 1, 2, 3]]).encode("ascii")
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[LocalCommandDeferred(), receipt]))
        control = Mock()
        await Playback().sync(bridge, control, game, [packet], self.epoch, resident_session=self.epoch)
        self.assertEqual(bridge.command.await_count, 2)
        control.event.assert_called_once_with("native_weapon_dry_fire_played", serial=1)

    def test_accepts_stock_item_use_and_discards_malformed_cues(self):
        mailbox = (f"{self.area}\n1|consume|{self.item}|121|-59|2.05|257\n"
                   f"2|consume|{self.item}|nan|0|0\n"
                   "3|consume|/Script/Engine.PlayerController|0|0|0\n"
                   f"4|consume|{self.item}|0|0|0|-1\n")
        self.assertEqual(_captured(mailbox), (self.area, [[1, "consume", self.item, 121.0, -59.0, 2.05, 257]]))

    def test_mounted_item_use_preserves_exact_class_identity(self):
        path = "/Frontier-Pack/Food/Salve.Salve_C"
        mailbox = (f"{self.area}\n1|consume|{path}|121|-59|2.05|257\n"
                   "2|consume|/Frontier-Pack/Food/Salve.Other_C|0|0|0|257\n"
                   "3|consume|/Frontier-Pack//Food/Salve.Salve_C|0|0|0|257\n")
        self.assertEqual(_captured(mailbox), (self.area, [[1, "consume", path, 121.0, -59.0, 2.05, 257]]))
        mesh = "StaticMesh /Frontier-Pack/Meshes/SalveMesh.SalveMesh"
        pawn = "Player_FP_C TestPawn"
        packet = f"schema\t1\nsession\thost\thosting\t{self.area}\t1\t0\n"
        packet += f"native-avatar-use\t{pawn}\t1\t{path}\t{mesh}\t42\t0\n"
        avatar_use = Bridge(Path("unused"), None)._parse_status(packet)["native_avatar_use"][pawn]
        self.assertEqual((avatar_use["item"], avatar_use["mesh"]), (path, mesh))

    def test_shot_can_identify_the_shooter_without_a_recoil_clip(self):
        weapon = "/Game/Classes/Weapons/Wep_Obrez_01.Wep_Obrez_01_C"
        shot = f"{weapon}|1|2|3|0|13|0|1|1|2"
        _, cues = _captured(f"{self.area}\n1|{shot}|257\n2|{shot}|-1\n3|{shot}\n")
        self.assertEqual([cue[0] for cue in cues], [1, 3])
        self.assertEqual(cues[0][-1], 257)
        self.assertEqual(len(cues[1]), 11)

    def test_stock_shot_camera_recoil_is_retained_and_bounded(self):
        weapon = "/Game/Classes/Weapons/Wep_RustyPistol.Wep_RustyPistol_C"
        shot = f"{weapon}|1|2|3|0|13|0|1|1|2|257|-12|0|0|1|0|-2|.2"
        _, cues = _captured(f"{self.area}\n1|{shot}|1.18|0.71|0.12\n2|{shot}|1|0|99\n3|{shot}\n")
        self.assertEqual([cue[0] for cue in cues], [1, 3])
        self.assertEqual(cues[0][-3:], [1.18, .71, .12])
        self.assertEqual(len(cues[1]), 19)

    async def test_relayed_use_is_played_once_in_its_visit(self):
        game = {"map": self.area}
        bridge = SimpleNamespace(command=AsyncMock(return_value={"ack": {"message": "1:consume,1:consume_visual"}}))
        control = SimpleNamespace(event=Mock())
        projection = Playback()
        message = json.dumps([self.area, self.epoch, [1, "consume", self.item, 121, -59, 2.05, 257]])
        await projection.sync(bridge, control, game, [message], "2" * 32)
        bridge.command.assert_not_called()
        await projection.sync(bridge, control, game, [message], self.epoch)
        await projection.sync(bridge, control, game, [message], self.epoch)
        bridge.command.assert_awaited_once_with("native-weapon-play-shots", self.area, self.epoch,
                                               f"1|consume|{self.item}|121|-59|2.05|257", timeout=1.5, update_status=False)
        self.assertEqual(control.event.call_count, 2)
        control.event.assert_any_call("native_avatar_use_sound_played", serial=1, item_class=self.item)
        control.event.assert_any_call("native_avatar_use_visual_played", serial=1, item_class=self.item, player_id=257)

    async def test_door_movement_uses_the_placed_door_and_host_visit(self):
        actor = f"Door_Wood_04_BP_C {self.area}.Observitory_P:PersistentLevel.Door_Wood_04_BP_C_7"
        valid = f"1|door-motion|{actor}|1|0.65|3|1|5|6|0|0|-90|0"
        other = valid.replace("1|door-motion", "2|door-motion", 1).replace(self.area, self.area + "_other")
        invalid = valid.replace("1|door-motion", "3|door-motion", 1).replace("0.65", "inf")
        area, cues = _captured(f"{self.area}\n{valid}\n{other}\n{invalid}\n")
        self.assertEqual(cues, [[1, "door-motion", actor, 1, .65, 3, 1, 5.0, 6.0, 0.0, 0.0, -90.0, 0.0]])
        result = {"ack": {"message": "1:door_motion"}}
        bridge = SimpleNamespace(command=AsyncMock(return_value=result))
        control = SimpleNamespace(event=Mock())
        payload = [json.dumps([area, self.epoch, cues[0]])]
        observer = Playback()
        await observer.sync(bridge, control, {"map": area}, payload, "2" * 32)
        bridge.command.assert_not_called()
        game = {"map": area, "sequence": 17}
        self.assertIs(await observer.sync(bridge, control, game, payload, self.epoch), game)
        control.event.assert_called_once_with("native_stock_door_motion_played", serial=1, actor=actor,
                                              opens=True, duration=.65)

    async def test_dry_fire_has_only_a_deduplicated_sound_receipt(self):
        mailbox = f"{self.area}\n3|dry|121|-59|2.05\n4|dry|inf|0|0\n"
        area, cues = _captured(mailbox)
        self.assertEqual(cues, [[3, "dry", 121.0, -59.0, 2.05]])
        bridge = SimpleNamespace(command=AsyncMock(return_value={"ack": {"message": "3:dry,3:1:1:1:1"}}))
        control = SimpleNamespace(event=Mock())
        observer = Playback()
        payload = [json.dumps([area, self.epoch, cues[0]])]
        await observer.sync(bridge, control, {"map": area}, payload, self.epoch)
        await observer.sync(bridge, control, {"map": area}, payload, self.epoch)
        bridge.command.assert_awaited_once_with("native-weapon-play-shots", area, self.epoch,
                                               "3|dry|121.00|-59.00|2.05", timeout=1.5, update_status=False)
        control.event.assert_called_once_with("native_weapon_dry_fire_played", serial=3)

    async def test_npc_swing_keeps_its_exact_owner_reference_and_clip_in_the_current_visit(self):
        clip = "/Game/Classes/NPCs/NPC_Assets/Animations/Standing_Melee_Attack_Downward.Standing_Melee_Attack_Downward"
        area, cues = _captured(f"{self.area}\n"
                               f"2|npc-melee|17|{clip}|1.3|0.2|0.3\n"
                               f"3|npc-melee|0|{clip}|1|0|0\n"
                               f"4|npc-melee|17|{clip}|nan|0|0\n")
        self.assertEqual(cues, [[2, "npc-melee", 17, clip, 1.3, .2, .3]])
        bridge = SimpleNamespace(command=AsyncMock(return_value={"ack": {"message": "2:npc_melee"}}))
        control = SimpleNamespace(event=Mock())
        observer = Playback()
        packet = json.dumps([area, self.epoch, cues[0]])
        await observer.sync(bridge, control, {"map": area}, [packet], "2" * 32)
        bridge.command.assert_not_called()
        await observer.sync(bridge, control, {"map": area}, [packet, packet], self.epoch)
        await observer.sync(bridge, control, {"map": area}, [packet], self.epoch)
        bridge.command.assert_awaited_once_with("native-weapon-play-shots", area, self.epoch,
                                               f"2|npc-melee|17|{clip}|1.3|0.2|0.3", timeout=1.5, update_status=False)
        control.event.assert_called_once_with("native_npc_melee_received", serial=2, actor_id=17, clip=clip)

    async def test_npc_contact_sound_replays_once_at_the_authoritative_hit_position(self):
        sound = "/Game/Assets/Sounds/CUEs/PhysImpact_Cues/Melee_Blunt_Cue.Melee_Blunt_Cue"
        area, cues = _captured(f"{self.area}\n"
                               f"2|npc-impact|{sound}|80|-15|105\n"
                               f"3|npc-impact|{sound}|nan|0|0\n"
                               "4|npc-impact|/Game/Classes/Player/Player_FP.Player_FP|0|0|0\n"
                               f"5|npc-impact|{sound}|0|0|0|17\n")
        self.assertEqual(cues, [[2, "npc-impact", sound, 80, -15, 105]])
        bridge = SimpleNamespace(command=AsyncMock(return_value={"ack": {"message": "2:npc_impact"}}))
        control = SimpleNamespace(event=Mock())
        observer = Playback()
        packet = json.dumps([area, self.epoch, cues[0]])
        await observer.sync(bridge, control, {"map": area}, [packet], "2" * 32)
        bridge.command.assert_not_called()
        await observer.sync(bridge, control, {"map": area}, [packet, packet], self.epoch)
        await observer.sync(bridge, control, {"map": area}, [packet], self.epoch)
        bridge.command.assert_awaited_once_with("native-weapon-play-shots", area, self.epoch,
                                               f"2|npc-impact|{sound}|80.0|-15.0|105.0", timeout=1.5, update_status=False)
        control.event.assert_called_once_with("native_npc_impact_played", serial=2, sound=sound, position=[80, -15, 105])

    async def test_stock_pellet_marks_keep_their_individual_wall_transforms(self):
        material = "/Game/Assets/Materials/Decals/D_BHole_Metal01.D_BHole_Metal01"
        surface = f"{self.area}.Observitory_P:PersistentLevel.StaticMeshActor_16.StaticMeshComponent0"
        rows = [f"{serial}|bullet-decal|{material}|{surface}|200|{serial / 3}|105|0|180|17|-3|2|2"
                for serial in range(1, 10)]
        malformed = rows[0].replace("|105|", "|nan|") + "\n" + rows[1].replace(":PersistentLevel.", ":Transient.")
        area, cues = _captured(f"{self.area}\n" + "\n".join([*rows, malformed]) + "\n")
        self.assertEqual(len(cues), 9)
        bridge = SimpleNamespace(command=AsyncMock(return_value={"ack": {"message": "9:bullet_decal"}}))
        control = SimpleNamespace(event=Mock())
        observer = Playback()
        packets = [json.dumps([area, self.epoch, cue]) for cue in reversed(cues)]
        await observer.sync(bridge, control, {"map": area}, packets, self.epoch)
        await observer.sync(bridge, control, {"map": area}, packets, self.epoch)
        self.assertEqual(bridge.command.await_count, 1)
        sent = bridge.command.call_args.args[3:]
        self.assertEqual(len(sent), 9)
        self.assertEqual(sent[-1], f"9|bullet-decal|{material}|{surface}|200.0|3.0|105.0|0.0|180.0|17.0|-3.0|2.0|2.0")
        control.event.assert_called_once_with("native_bullet_decal_played", serial=9, material=material, surface=surface,
                                              position=[200, 3, 105])

    async def test_native_pellet_marks_bind_to_current_visit_and_authored_surface(self):
        material = "/Game/Assets/Materials/Decals/D_BHole_Metal01.D_BHole_Metal01"
        area = "/FrontierPack/Maps/Yard"
        surface = "/FrontierPack/Maps/East-Annex.Yard:PersistentLevel.Wall-16.StaticMeshComponent0"
        record = f"1|bullet-decal|{material}|{surface}|200|3|105|0|180|17|-3|2|2"
        rejected = (f"{area}.Elsewhere:PersistentLevel.Wall-16.StaticMeshComponent0",
                    surface.replace("/Maps/", "//Maps/"), surface.replace("Wall-16.", "Wall-16.."))
        invalid = [record.replace("1|bullet-decal", f"{serial}|bullet-decal").replace(surface, name)
                   for serial, name in enumerate(rejected, 2)]
        _, cues = _captured("\n".join((area, record, *invalid)) + "\n", resident=True)
        self.assertEqual(len(cues), 1)
        pawn, save = "Player_FP_C CurrentPawn", "2" * 32
        game = {"state": "connected", "map": area, "pawns": {"local": {"name": pawn}}, "save_scope": save}
        bridge = SimpleNamespace(command=AsyncMock(return_value={
            "state": "connected", "map": area, "pawn": pawn, "ack": {"message": "1:bullet_decal"}}))
        control, observer = Mock(), Playback()
        packet = lambda visit: json.dumps([area, visit, cues[0]]).encode()
        packets = [packet("3" * 32), packet(self.epoch), packet(self.epoch)]
        for _ in range(2):
            await observer.sync(bridge, control, game, packets, self.epoch, resident_session=self.epoch)
        bridge.command.assert_awaited_once_with(
            RESIDENT_PLAY, area, self.epoch, f"{self.epoch}@{save}@{pawn}",
            f"1|bullet-decal|{material}|{surface}|200.0|3.0|105.0|0.0|180.0|17.0|-3.0|2.0|2.0",
            timeout=.15, update_status=False, skip_if_busy=True)
        control.event.assert_called_once_with("native_bullet_decal_played", serial=1, material=material, surface=surface,
                                              position=[200, 3, 105])

    async def test_resident_relay_reads_only_its_memory_queue_and_refuses_the_wrong_map(self):
        host = self.host()
        path = MagicMock(spec=Path)
        mailbox = Mock(local_weapon_cues_available=True)
        burst = self.frame(3) + self.frame(4).split(b"\n", 1)[1]
        reads = iter((self.frame(1, self.area + "_Old"), self.frame(2), self.frame(2), burst, None))

        def take():
            data = next(reads)
            if data is None:
                host.stopping = True
            return data

        mailbox.take_local_weapon_cues.side_effect = take
        transport = Mock()
        await asyncio.wait_for(relay(host, SimpleNamespace(directory=path, local_bridge=mailbox), transport), 1)
        path.__truediv__.return_value.stat.assert_not_called()
        forwarded = [[json.loads(packet) for packet in call.args[0]]
                     for call in transport.send_weapon_shots.call_args_list]
        self.assertEqual(forwarded, [
            [[self.area, self.epoch, [serial, "consume", self.item, 121, -59, 2.05, 257]] for serial in serials]
            for serials in ((2,), (3, 4))
        ])
        allowed = transport.send_weapon_shots.call_args.args[1]
        self.assertTrue(allowed("connected"))
        self.assertFalse(allowed("offline"))

    async def test_missing_memory_capability_uses_the_standalone_capture(self):
        host = self.host()
        directory = Path(self.enterContext(TemporaryDirectory()))
        (directory / "native-weapon-shots").write_bytes(self.frame(1))
        mailbox = Mock(local_weapon_cues_available=False)
        transport = Mock()

        def forward(*_):
            host.stopping = True

        transport.send_weapon_shots.side_effect = forward
        await asyncio.wait_for(relay(host, SimpleNamespace(directory=directory, local_bridge=mailbox), transport), 1)
        mailbox.take_local_weapon_cues.assert_not_called()
        packet, = transport.send_weapon_shots.call_args.args[0]
        self.assertEqual(json.loads(packet),
                         [self.area, self.epoch, [1, "consume", self.item, 121, -59, 2.05, 257]])

    def test_memory_queue_requires_both_native_entry_points(self):
        library = Mock()
        del library.SilverfishBridgeEnableLocalWeaponCuesV1
        bridge = LocalBridge(library)
        bridge.enable_local_weapon_cues()
        self.assertFalse(bridge.local_weapon_cues_available)
        self.assertIsNone(bridge.take_local_weapon_cues())

        library = Mock()
        library.SilverfishBridgeEnableLocalWeaponCuesV1.return_value = 1
        bridge = LocalBridge(library)
        self.assertFalse(bridge.local_weapon_cues_available)
        bridge.enable_local_weapon_cues()
        self.assertTrue(bridge.local_weapon_cues_available)
        frame = self.frame(1)

        def copy(buffer, capacity):
            self.assertEqual(capacity, WEAPON_CUES_LIMIT)
            ctypes.memmove(buffer, frame, len(frame))
            return len(frame)

        library.SilverfishBridgeTakeLocalWeaponCuesV1.side_effect = copy
        self.assertEqual(bridge.take_local_weapon_cues(), frame)
        library.SilverfishBridgeTakeLocalWeaponCuesV1.side_effect = None
        library.SilverfishBridgeTakeLocalWeaponCuesV1.return_value = WEAPON_CUES_LIMIT + 1
        self.assertIsNone(bridge.take_local_weapon_cues())
        bridge.close()
        self.assertFalse(bridge.local_weapon_cues_available)

    def frame(self, serial, area=None):
        return f"{area or self.area}\n{serial}|consume|{self.item}|121|-59|2.05|257\n".encode("ascii")

    def host(self):
        return SimpleNamespace(stopping=False, transitioning=False, zone_epoch=self.epoch,
                               last_game={"state": "hosting", "map": self.area},
                               native_recipients=lambda: {"seat": {"connected": True}},
                               authenticated_guest=lambda guest: ("guest", "seat") if guest == "connected" else None)

import struct
import time
import unittest
from types import SimpleNamespace
from unittest.mock import Mock, patch

from tools.silverfish import native_footsteps, resident_avatar_motion as motion


AREA = "/Game/Classes/Maps/Maps_OverWorld/Observitory_P"
PAWN = "Player_FP_C /Game/Classes/Maps/Maps_OverWorld/Observitory_P.Observitory_P:PersistentLevel.Player_FP_C_0"
EPOCH = "a" * 32
SAVE = "b" * 32


def upload(visit, serial, flags, pitch, yaw, lean=0):
    return struct.pack("!B16sIBhhh", 1, bytes.fromhex(visit), serial, flags, pitch, yaw, lean)


class ResidentAvatarMotionTests(unittest.IsolatedAsyncioTestCase):
    def test_local_quantizes_and_qualifies_the_actual_owner(self):
        scope = bytes.fromhex(EPOCH), AREA, SAVE, PAWN
        raw = f"stock-avatar-motion\t{SAVE}\t{PAWN}\t36\t111\t-61\t326".encode("ascii")
        self.assertEqual(motion._local(raw, scope), (36, 100, -50, 325))
        self.assertIsNone(motion._local(raw, (*scope[:2], "c" * 32, PAWN)))
        self.assertIsNone(motion._local(raw.replace(b"\t36\t", b"\t48\t"), scope))
        self.assertIsNone(motion._local(b"Player_FP_C Remote\t99", scope))

    def test_download_requires_current_format_unique_ids_and_bounded_angles(self):
        header = struct.pack("!B16sI", 1, bytes.fromhex(EPOCH), 4)
        row = struct.pack("!IBhhh", 23, 36, 200, -175, 500)
        self.assertEqual(motion._download(header + row), ((bytes.fromhex(EPOCH), 4), {23: (36, 200, -175, 500)}))
        self.assertEqual(motion._download(header), ((bytes.fromhex(EPOCH), 4), {}))
        self.assertIsNone(motion._download(header + row + row))
        self.assertIsNone(motion._download(header + struct.pack("!IBhhh", 17, 4, -32768, 1, 0)))
        self.assertIsNone(motion._download(header + struct.pack("!IBhhh", 17, 4, 0, 1, 4001)))
        self.assertIsNone(motion._download(b"\0" + header[1:] + row))

    def test_compact_packets_keep_the_exact_quantized_motion_in_each_datagram(self):
        epoch = bytes.fromhex(EPOCH)
        samples = {
            257: (36, -18000, 18000, -4000),
            258: (37, 18000, -18000, 4000),
            259: (64, -32768, -32768, 25),
            65535: (16, 0, 0, 0),
        }
        packet = motion._encode_view(epoch, 9, samples)
        self.assertEqual(len(packet), 49)
        self.assertEqual(motion._download(packet), ((epoch, 9), samples))
        for sample in samples.values():
            upload = motion._encode_upload(epoch, 10, sample)
            self.assertEqual(len(upload), 26)
            self.assertEqual(motion._upload(upload), ((epoch, 10), sample))

        for player, sample in ((65536, samples[257]), (257, (36, 1, -1, 37))):
            with self.subTest(player=player, sample=sample):
                packet = motion._encode_view(epoch, 11, {player: sample})
                self.assertEqual(packet[0], 1)
                self.assertEqual(motion._download(packet), ((epoch, 11), {player: sample}))
                self.assertEqual(motion._upload(motion._encode_upload(epoch, 12, sample)), ((epoch, 12), sample))

    def test_traversal_round_trips_both_directions_without_growing_motion_packets(self):
        epoch = bytes.fromhex(EPOCH)
        for flags in (128, 129, 131, 144, 145, 160, 161):
            sample = flags, 250, -100, 0
            up = motion._encode_upload(epoch, 19, sample)
            down = motion._encode_view(epoch, 19, {258: sample})
            self.assertEqual((len(up), len(down)), (26, 28))
            self.assertEqual(motion._upload(up), ((epoch, 19), sample))
            self.assertEqual(motion._download(down), ((epoch, 19), {258: sample}))
        for flags in (176, 48):
            self.assertIsNone(motion._upload(upload(EPOCH, 1, flags, 0, 0)))

    def test_compact_decoder_rejects_reserved_angles_and_duplicate_players(self):
        header = struct.pack("!B16sI", 2, bytes.fromhex(EPOCH), 9)
        valid = motion._pack_angles(150, -175, 0)
        for malformed in (valid | (1 << 31), (valid & ~511) | 321, valid | (2047 << 20)):
            self.assertIsNone(motion._download(header + struct.pack("!HBI", 27, 36, malformed)))
            self.assertIsNone(motion._upload(header + struct.pack("!BI", 36, malformed)))
        row = struct.pack("!HBI", 27, 36, valid)
        self.assertIsNone(motion._download(header + row + row))
        self.assertIsNone(motion._download(header + row[:-1]))
        self.assertIsNone(motion._upload(header + row))

    async def test_relay_replaces_motion_only_for_live_admitted_pawns(self):
        guest_pawn = PAWN[:-1] + "1"
        observer_pawn = PAWN[:-1] + "2"
        member = {"connected": True, "pawn": guest_pawn}
        observer = {"connected": True, "pawn": observer_pawn}
        game = {"state": "hosting", "map": AREA, "save_scope": SAVE, "pawns": {"local": {"name": PAWN}},
                native_footsteps.PLAYER_ROWS: {PAWN: 10, guest_pawn: 27, observer_pawn: 28}}
        authenticated = {"client": ("guest", "character"), "observer": ("guest_2", "observer")}
        host = SimpleNamespace(last_game=game, zone_epoch=EPOCH, transitioning=False, stopping=False,
                               last_seen=time.monotonic(),
                               native_recipients=lambda: {"character": member, "observer": observer},
                               guest_lease_ids=lambda: {"character": "lease", "observer": "other-lease"},
                               authenticated_guest=authenticated.get,
                               guest_leave_pending=lambda _: False, report_guest_motion_sprint=Mock())
        mailbox = Mock()
        mailbox.take_avatar_pose.return_value = None
        transport = Mock()
        handler = None
        packets = []

        def register(callback):
            nonlocal handler
            handler = callback

        transport.set_avatar_pose_handler.side_effect = register

        def send_views(frame_for):
            sent = set()
            for guest in authenticated:
                if (packet := frame_for(guest)) is not None:
                    packets.append((guest, motion._download(packet)[1]))
                    sent.add(guest)
            return sent

        transport.send_avatar_views.side_effect = send_views

        async def ticks():
            yield None
            handler("unknown", upload(EPOCH, 44, 32, 500, 0))
            handler("client", upload("c" * 32, 35, 32, 300, 0))
            handler("client", motion._encode_upload(bytes.fromhex(EPOCH), 3, (38, 150, -250, 500)))
            handler("client", upload(EPOCH, 2, 32, 100, 0))
            yield None
            member["connected"] = False
            yield None
            host.stopping = True
            yield None

        with patch.object(motion, "network_ticks", ticks):
            await motion.relay(host, SimpleNamespace(local_bridge=mailbox), transport)
        self.assertEqual(packets, [("observer", {27: (38, 150, -250, 500)}), ("observer", {})])
        self.assertIn(b"27|38|150|-250|500\n", mailbox.publish_avatar_poses.call_args_list[0].args[0])
        sprint, = host.report_guest_motion_sprint.call_args_list
        self.assertEqual(sprint.args[:-1], (mailbox, "character", "lease", guest_pawn, True))
        self.assertIsNone(handler)

    async def test_personalized_views_refresh_observers_and_retry_a_rejected_clear(self):
        guest_pawn = PAWN[:-1] + "1"
        game = {"state": "hosting", "map": AREA, "save_scope": SAVE, "pawns": {"local": {"name": PAWN}},
                native_footsteps.PLAYER_ROWS: {PAWN: 10, guest_pawn: 27}}
        host = SimpleNamespace(last_game=game, zone_epoch=EPOCH, transitioning=False, stopping=False, last_seen=10.,
                               native_recipients=lambda: {"character": {"connected": True, "pawn": guest_pawn}},
                               guest_lease_ids=lambda: {"character": "lease"},
                               authenticated_guest=lambda _: ("guest", "character"),
                               guest_leave_pending=lambda _: False, report_guest_motion_sprint=Mock())
        mailbox = Mock()
        mailbox.take_avatar_pose.return_value = f"stock-avatar-motion\t{SAVE}\t{PAWN}\t36\t0\t0\t0".encode("ascii")
        transport = Mock()
        sent = []
        now = 10.

        def send_views(frame_for):
            if (packet := frame_for("client")) is None:
                return set()
            rows = motion._download(packet)[1]
            sent.append((now, rows))
            return set() if now == 10.8 else {"client"}

        async def ticks():
            nonlocal now
            yield None
            receive = transport.set_avatar_pose_handler.call_args.args[0]
            now = 10.05
            receive("client", upload(EPOCH, 1, 36, 50, 0))
            yield None
            now = 10.10
            receive("client", upload(EPOCH, 2, 38, 150, 0))
            yield None
            now = 10.25
            yield None
            mailbox.take_avatar_pose.return_value = None
            now = 10.8
            yield None
            now = 10.85
            yield None
            now = 10.9
            yield None
            host.stopping = True
            yield None

        transport.send_avatar_views.side_effect = send_views
        with (patch.object(motion, "network_ticks", ticks),
              patch.object(motion, "time", SimpleNamespace(monotonic=lambda: now))):
            await motion.relay(host, SimpleNamespace(local_bridge=mailbox), transport)
        self.assertEqual(sent, [(10., {10: (36, 0, 0, 0)}), (10.25, {10: (36, 0, 0, 0)}),
                                (10.8, {}), (10.85, {})])

    async def test_guest_keeps_current_visit_and_does_not_apply_its_own_motion(self):
        new_epoch = "c" * 32
        scope = [(SAVE, EPOCH, AREA, PAWN)]
        game = {"state": "connected", "map": AREA, "save_scope": SAVE, "pawns": {"local": {"name": PAWN}},
                native_footsteps.PLAYER_ROWS: {PAWN: 10}}
        mailbox = Mock()
        mailbox.take_avatar_pose.return_value = (
            f"stock-avatar-motion\t{SAVE}\t{PAWN}\t36\t20\t-21\t0".encode("ascii"))
        transport = Mock()
        host_row = struct.pack("!IBhhh", 12, 36, 225, -150, 45)
        own_row = struct.pack("!IBhhh", 10, 32, 0, 0, 0)
        packet = struct.pack("!B16sI", 1, bytes.fromhex(EPOCH), 1) + own_row + host_row
        transport.take_avatar_pose.side_effect = [packet, packet, None]
        client = SimpleNamespace(last_game=game, bridge=SimpleNamespace(local_bridge=mailbox), transport=transport,
                                 stopping=False, stock_interaction_scope=lambda: scope[0],
                                 avatar_motion_coverage=motion.SnapshotCoverage())

        async def ticks():
            yield None
            scope[0] = (SAVE, new_epoch, AREA, PAWN)
            yield None
            client.stopping = True
            yield None

        with patch.object(motion, "network_ticks", ticks):
            await motion.follow(client)
        mailbox.publish_avatar_poses.assert_called_once_with(
            f"stock-avatar-motion-v1\n{EPOCH}\n{SAVE}\n1\n12|36|225|-150|45\n".encode("ascii"))
        packet_sent = transport.send_avatar_pose.call_args_list[0].args[0]
        self.assertEqual(len(packet_sent), 26)
        self.assertEqual(motion._upload(packet_sent), ((bytes.fromhex(EPOCH), 1), (36, 25, -25, 0)))

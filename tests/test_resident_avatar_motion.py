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

    async def test_relay_replaces_motion_only_for_live_admitted_pawns(self):
        guest_pawn = PAWN[:-1] + "1"
        member = {"connected": True, "pawn": guest_pawn}
        game = {"state": "hosting", "map": AREA, "save_scope": SAVE, "pawns": {"local": {"name": PAWN}},
                native_footsteps.PLAYER_ROWS: {PAWN: 10, guest_pawn: 27}}
        host = SimpleNamespace(last_game=game, zone_epoch=EPOCH, transitioning=False, stopping=False,
                               last_seen=time.monotonic(), native_recipients=lambda: {"character": member},
                               guest_lease_ids=lambda: {"character": "lease"},
                               authenticated_guest=lambda name: ("guest", "character") if name == "client" else None,
                               guest_leave_pending=lambda _: False, report_guest_motion_sprint=Mock())
        mailbox = Mock()
        mailbox.take_avatar_pose.return_value = None
        transport = Mock()
        handler = None

        def register(callback):
            nonlocal handler
            handler = callback

        transport.set_avatar_pose_handler.side_effect = register

        async def ticks():
            yield None
            handler("unknown", upload(EPOCH, 44, 32, 500, 0))
            handler("client", upload("c" * 32, 35, 32, 300, 0))
            handler("client", upload(EPOCH, 3, 38, 150, -250, 500))
            handler("client", upload(EPOCH, 2, 32, 100, 0))
            yield None
            member["connected"] = False
            yield None
            host.stopping = True
            yield None

        with patch.object(motion, "network_ticks", ticks):
            await motion.relay(host, SimpleNamespace(local_bridge=mailbox), transport)
        packets = [motion._download(call.args[0])[1] for call in transport.send_avatar_pose.call_args_list]
        self.assertEqual(packets, [{27: (38, 150, -250, 500)}, {}])
        self.assertIn(b"27|38|150|-250|500\n", mailbox.publish_avatar_poses.call_args_list[0].args[0])
        sprint, = host.report_guest_motion_sprint.call_args_list
        self.assertEqual(sprint.args[:-1], (mailbox, "character", "lease", guest_pawn, True))
        self.assertIsNone(handler)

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
                                 stopping=False, stock_interaction_scope=lambda: scope[0])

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
        self.assertEqual(transport.send_avatar_pose.call_args_list[0].args[0], upload(EPOCH, 1, 36, 25, -25))

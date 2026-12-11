from pathlib import Path
from types import SimpleNamespace
import unittest
from unittest.mock import AsyncMock, Mock, patch

from tools.silverfish import gameplay_snapshot, native_voice, runtime, service
from tools.silverfish.local_bridge import SPATIAL_CUE_RECEIPT_BYTES
from tools.silverfish.native_voice import COMMAND, RESIDENT_PLAY, Playback, VoiceQueue
from tools.silverfish.travel import OBSERVATORY


class NativeVoiceTests(unittest.IsolatedAsyncioTestCase):
    async def test_compact_voice_receipt_keeps_live_state_and_requires_the_same_listener(self):
        epoch, nonce = "a" * 32, "b" * 32
        game = {"state": "hosting", "map": OBSERVATORY,
                "pawns": {"local": {"name": "host-pawn", "location": [0, 0, 0]}}}
        frame = {"map": OBSERVATORY, "epoch": epoch,
                 "cues": [[nonce, "hurt", "Masc_01", 1, [3, 2, 1]]]}
        receipt = {"state": "hosting", "map": OBSERVATORY, "pawn": "retired-pawn",
                   SPATIAL_CUE_RECEIPT_BYTES: 180, "ack": {"message": nonce}}
        bridge = Mock(command=AsyncMock(side_effect=[receipt, dict(receipt, pawn="host-pawn")]))
        control = Mock()
        listener = Playback()
        self.assertIs(await listener.sync(bridge, control, game, frame, epoch), game)
        control.event.assert_not_called()
        self.assertIs(await listener.sync(bridge, control, game, frame, epoch), game)
        control.event.assert_called_once_with("native_voice_played", cue="hurt", personality="Masc_01", receipt_bytes=180)
        self.assertIs(await listener.sync(bridge, control, game, frame, epoch), game)
        self.assertEqual(bridge.command.await_count, 2)

    async def test_relay_uses_the_registered_speaker_and_playback_range(self):
        epoch = "a" * 32
        game = {
            "state": "hosting", "map": OBSERVATORY,
            "pawns": {"local": {"name": "host", "location": [0, 0, 0]},
                      "guest": {"name": "scout", "location": [120, 200, 42]}},
            "native_voice_speakers": {
                "host": ["Masc_01", 1.1], "scout": ["Fem_02", 0.9, [3000, 200, 72]],
            },
            "native_voice_events": [[1, "hurt", "host"]],
        }
        queue = VoiceQueue()
        queue.observed(game, epoch)
        queue.received(game, epoch, "scout", [[7, "cough"], [7, "cough"], [8, "/Game/Anything"]])
        host_view = queue.frame(game, epoch, "host", host=True)
        nonce, kind, voice, pitch, point = host_view["cues"][0]
        self.assertEqual((kind, voice, pitch, point), ("cough", "Fem_02", 0.9, [3000, 200, 72]))
        self.assertEqual(len(host_view["cues"]), 1)
        self.assertEqual([cue[1] for cue in queue.frame(game, epoch, "scout")["cues"]], ["hurt"])

        bridge = Mock()
        bridge.command = AsyncMock(return_value={**game, "ack": {"message": nonce}})
        control = Mock()
        listener = Playback()
        bridge.command.side_effect = [
            {**game, "ack": {"message": ""}},
            {**game, "ack": {"message": nonce}},
        ]
        await listener.sync(bridge, control, game, host_view, epoch)
        await listener.sync(bridge, control, game, host_view, epoch)
        await listener.sync(bridge, control, game, host_view, epoch)
        self.assertEqual(bridge.command.await_count, 2)
        bridge.command.assert_awaited_with(COMMAND, OBSERVATORY, epoch,
                                          f"{nonce}|cough|Fem_02|0.9|3000|200|72", timeout=1.5)
        control.event.assert_called_once_with("native_voice_played", cue="cough", personality="Fem_02")
        bridge.command.reset_mock()
        game["pawns"]["local"]["location"] = [-3000, 0, 0]
        await Playback().sync(bridge, control, game, host_view, epoch)
        bridge.command.assert_not_awaited()

    def test_resident_host_replays_only_intercepted_hurt_and_deduplicates_guest_echo(self):
        epoch = "a" * 32
        game = {
            "state": "hosting", "map": OBSERVATORY, "pawns": {"local": {"name": "host"}},
            "native_voice_speakers": {
                "host": ["Masc_01", 1.1, [1, 2, 3]], "guest": ["Fem_02", 0.9, [7, 8, 9]],
            },
            "native_voice_events": [[1, "hurt", "host"], [2, "hurt", "guest"], [3, "cough", "guest"]],
        }
        queue = VoiceQueue()
        with patch.object(native_voice.time, "monotonic", return_value=100):
            queue.observed(game, epoch, resident=True)
            intercepted = queue.frame(game, epoch, "host", host=True)
            self.assertEqual([cue[1:] for cue in intercepted["cues"]], [["hurt", "Fem_02", 0.9, [7, 8, 9]]])
            queue.observed(game, epoch, resident=True)
            self.assertEqual(queue.received(game, epoch, "guest", [[29, "hurt"]]), 29)
            self.assertEqual(queue.frame(game, epoch, "host", host=True), intercepted)
            self.assertEqual([cue[1:3] for cue in queue.frame(game, epoch, "observer")["cues"]],
                             [["hurt", "Masc_01"], ["hurt", "Fem_02"], ["cough", "Fem_02"]])
            self.assertEqual([cue[1:3] for cue in queue.frame(game, epoch, "guest")["cues"]],
                             [["hurt", "Masc_01"]])

    def test_voice_report_retries_until_the_host_knows_the_speaker_and_replays_once(self):
        epoch = "a" * 32
        report = [[11, "gasp"]]
        game = {"state": "hosting", "map": OBSERVATORY}
        queue = VoiceQueue()
        self.assertIsNone(queue.received(game, epoch, "guest", report))
        game["native_voice_speakers"] = {"guest": ["Fem_02", .9, [7, 8, 9]]}
        self.assertEqual(queue.received(game, epoch, "guest", report), 11)
        self.assertEqual(queue.received(game, epoch, "guest", report), 11)
        self.assertEqual(len(queue.frame(game, epoch, "host", host=True)["cues"]), 1)
        self.assertIsNone(queue.frame(game, epoch, "guest"))
        self.assertIsNone(queue.received(game, epoch, "guest", [[11, "gasp"], [12, "invalid"]]))

    async def test_resident_voice_command_binds_visit_save_and_pawn_before_accepting_receipt(self):
        epoch, session, save, nonce = ("a" * 32, "b" * 32, "c" * 32, "d" * 32)
        pawn, retired = "Player_FP_C active", "Player_FP_C retired"
        game = {"state": "connected", "map": OBSERVATORY, "save_scope": save,
                "pawns": {"local": {"name": pawn, "location": [0, 0, 0]}}}
        frame = {"map": OBSERVATORY, "epoch": epoch, "cues": [[nonce, "gasp", "Fem_01", 1, [3, 2, 1]]]}
        bridge = runtime.Bridge(Path("unused"), None)
        bridge._local_status = game
        replies = iter([("1" * 32, pawn), (epoch, retired), (epoch, pawn)])

        async def reply(payload, timeout, *, skip_if_busy, timing):
            request, *command = payload.decode("utf-8").rstrip("\n").split("\t")
            self.assertEqual(command, [RESIDENT_PLAY, OBSERVATORY, epoch, f"{session}@{save}@{pawn}",
                                       f"{nonce}|gasp|Fem_01|1|3|2|1"])
            self.assertEqual(timeout, .18)
            self.assertTrue(skip_if_busy)
            self.assertIsNone(timing)
            reply_epoch, reply_pawn = next(replies)
            return (f"native-spatial-cue-reply\t1\t{request}\t{RESIDENT_PLAY}\tconnected\t{OBSERVATORY}"
                    f"\t{reply_pawn}\t{reply_epoch}\taccepted\t{nonce}\n")

        bridge.local_bridge = Mock(command=AsyncMock(side_effect=reply))
        control, listener = Mock(), Playback()
        malformed_listener = {"local": {"name": pawn + "@other", "location": [0, 0, 0]}}
        invalid_scopes = (({**game, "save_scope": None}, session), ({**game, "pawns": malformed_listener}, session), (game, "-"))
        for snapshot, session_id in invalid_scopes:
            self.assertIs(await listener.sync(bridge, control, snapshot, frame, epoch, resident_session=session_id), snapshot)
        bridge.local_bridge.command.assert_not_awaited()
        for _ in range(2):
            self.assertIs(await listener.sync(bridge, control, game, frame, epoch, resident_session=session), game)
            control.event.assert_not_called()
        for _ in range(2):
            self.assertIs(await listener.sync(bridge, control, game, frame, epoch, resident_session=session), game)
        self.assertEqual(bridge.local_bridge.command.await_count, 3)
        control.event.assert_called_once()
        self.assertEqual(control.event.call_args.args, ("native_voice_played",))
        self.assertEqual(control.event.call_args.kwargs["cue"], "gasp")
        self.assertIs(bridge._local_status, game)

    async def test_only_resident_local_voice_rows_trigger_the_guest_snapshot_edge(self):
        epoch = "a" * 32
        pawn = "Player_FP_C local"
        bridge = runtime.Bridge(Path("unused"), None)
        status = (f"schema\t1\nseq\t42\nsession\tclient\tconnected\t{OBSERVATORY}\t1\t0\n"
                  f"native-resident-guest-status\t1\npawn\tlocal\t{pawn}\t100\t0\t0\t0\tController\t250\n"
                  "native-voice-event\t10\tcough\tPlayer_FP_C remote\n")
        rows = f"native-voice-event\t11\tdrown\t{pawn}\nnative-voice-event\t12\tunknown\t{pawn}\n"
        request = AsyncMock(return_value={"ok": True, "zone_epoch": epoch, "zone": OBSERVATORY, "voice_events_ack": 11})
        connection = SimpleNamespace(address=("127.0.0.1", 7777), request=request, session_end=None)
        client = service.Client(Mock(), connection, {"character_id": "guest"}, Mock())
        self.addAsyncCleanup(client.cancel_gameplay_snapshot)
        client.zone_epoch, client.expected_zone = epoch, OBSERVATORY
        self.enterContext(patch.object(client, "stock_interaction_scope", return_value=("s" * 32, epoch, OBSERVATORY, pawn)))

        client.last_game = bridge._parse_status(status)
        client._schedule_gameplay_snapshot(edges_only=True)
        self.assertIsNone(client.snapshot_request)

        client.last_game = bridge._parse_status(status + rows)
        client._schedule_gameplay_snapshot(edges_only=True)
        self.assertIsNotNone(client.snapshot_request)
        await client.snapshot_request
        request.assert_awaited_once_with({
            "action": "snapshot", "zone_epoch": epoch, "voice_events": [[11, "drown"]],
            gameplay_snapshot.BASE: "", gameplay_snapshot.FIELD_UPDATES: gameplay_snapshot.DEVICE_STATE_LEVEL,
        }, timeout=2)
        await client.cancel_gameplay_snapshot()

        client._schedule_gameplay_snapshot(edges_only=True)
        self.assertIsNone(client.snapshot_request)
        request.assert_awaited_once()

    async def test_unanswered_voice_report_retries_with_the_next_snapshot(self):
        epoch, save = "a" * 32, "b" * 32
        pawn = "Player_FP_C local"
        request = AsyncMock(side_effect=[
            TimeoutError("snapshot reply did not arrive"),
            {"ok": True, "zone_epoch": epoch, "zone": "/Game/Other", "voice_events_ack": 11},
            {"ok": True, "zone_epoch": epoch, "zone": OBSERVATORY, "voice_events_ack": 11},
            {"ok": True, "zone_epoch": epoch},
        ])
        connection = SimpleNamespace(address=("127.0.0.1", 7777), request=request, session_end=None)
        client = service.Client(Mock(), connection, {"character_id": "guest"}, Mock())
        self.addAsyncCleanup(client.cancel_gameplay_snapshot)
        client.zone_epoch, client.expected_zone = epoch, OBSERVATORY
        client.last_game = {"state": "connected", "map": OBSERVATORY, "save_scope": save,
                            service.NATIVE_RESIDENT_GUEST_STATUS: True,
                            "pawns": {"local": {"name": pawn}}, "native_voice_events": [[11, "gasp", pawn]]}
        self.enterContext(patch.object(client, "stock_interaction_scope", return_value=("s" * 32, epoch, OBSERVATORY, pawn)))

        client._schedule_gameplay_snapshot(edges_only=True)
        with self.assertRaises(TimeoutError):
            await client.snapshot_request
        await client.cancel_gameplay_snapshot()
        client._schedule_gameplay_snapshot(edges_only=True)
        self.assertIsNone(client.snapshot_request)
        for _ in range(3):
            client.next_snapshot = 0
            client._schedule_gameplay_snapshot()
            await client.snapshot_request
            await client.cancel_gameplay_snapshot()
        reports = [item.args[0].get("voice_events") for item in request.await_args_list]
        self.assertEqual(reports, [[[11, "gasp"]]] * 3 + [None])

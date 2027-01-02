import asyncio
from collections import deque
from types import SimpleNamespace
import unittest
from unittest.mock import AsyncMock, Mock, patch

from tools.silverfish import gameplay_snapshot, link, native_stock_door as doors, native_stock_switch as switches, runtime, service
from tools.silverfish.local_bridge import LocalCommandDeferred, LocalCommandNotSubmitted, LocalCommandReplyUnavailable
from tools.silverfish.native_subway_valve import SUBWAY, VALVE
from tools.silverfish.travel import OBSERVATORY


class StockSwitchResponseTests(unittest.IsolatedAsyncioTestCase):
    async def test_powered_media_projects_a_changed_filename_without_toggling_power(self):
        area = OBSERVATORY
        actor = f"Prop_Radio01_C {area}.Observitory_P:PersistentLevel.Prop_Radio01_C_1"
        pawn = f"Player_FP_C {area}.Observitory_P:PersistentLevel.Player_FP_C_1"
        session, epoch, save, nonce = ("1" * 32, "2" * 32, "3" * 32, "4" * 32)
        filename = "Sourire d’Avril.wav"

        def line(clip, version, power=1):
            return f"{switches.TAG}\t{area}\t{actor}\t{power}\t0\t0\t0\t-\t-\tmedia={clip}\tv={version}"

        old = switches.parse(line("Old Song.wav", 4).split("\t"), "hosting", area)
        new = switches.parse(line(filename, 5).split("\t"), "hosting", area)
        for invalid in ("../Radio.wav", "file://Radio.wav", "Radio|Track.wav", "clip.exe", "\ud800.wav"):
            with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                switches.parse(line(invalid, 5).split("\t"), "hosting", area)
        with self.assertRaises(ValueError):
            switches.parse(line(filename, 5, power=0).split("\t"), "hosting", area)

        fields = (nonce, switches.RESIDENT_PROJECT, area, "@".join((session, epoch, save, pawn)), "-",
                  f"{actor}|1|media={filename}|5")
        raw = (f"native-resident-stock-switch-reply\t1\t{nonce}\tconnected\t{area}\t7\t{pawn}\taccepted\t-\n"
               + line(filename, 5) + "\n")
        reply = switches.parse_resident_reply(raw, fields)
        with self.assertRaisesRegex(RuntimeError, "verify the requested state"):
            switches.parse_resident_reply(raw.replace(filename, "Different.wav"), fields)
        game = {"state": "connected", "map": area, "save_scope": save, "sequence": 6,
                "pawns": {"local": {"name": pawn}}, runtime.NATIVE_RESIDENT_GUEST_STATUS: True,
                switches.KEY: {actor: old}}
        bridge = SimpleNamespace(command=AsyncMock(return_value=reply))
        client = SimpleNamespace(last_game=game, stock_interaction_scope=lambda: (session, epoch, area, pawn), bridge=bridge)
        frame = {"map": area, "epoch": epoch, "switches": {actor: new}}
        view = switches.GuestView()
        client.last_game = await view.project_resident(client, frame)
        self.assertEqual(client.last_game[switches.KEY], {actor: new})
        self.assertIs(await view.project_resident(client, frame), client.last_game)
        bridge.command.assert_awaited_once_with(*fields[1:], timeout=.35, update_status=False, skip_if_busy=True)

    async def test_media_timing_uses_host_clock_and_guest_elapsed_time_for_one_projection(self):
        area = OBSERVATORY
        session, epoch, save, nonce = ("1" * 32, "2" * 32, "3" * 32, "4" * 32)
        actor = f"Prop_TV_01_C {area}.Observitory_P:PersistentLevel.Prop_TV_01_C_1"
        pawn = f"Player_FP_C {area}.Observitory_P:PersistentLevel.Player_FP_C_1"
        origin = 1_795_000_000_000
        media = [switches.TAG, area, actor, "1", "0", "0", "0", "-", "-",
                 "media=TV.mov", f"t={origin}", "v=5"]
        row = switches.parse(media, "hosting", area)
        for condition, timestamp in (("intact", str(origin)), ("media=TV.mov", "0"), ("media=TV.mov", str(2**53))):
            with self.subTest(condition=condition, timestamp=timestamp):
                with self.assertRaises(ValueError):
                    switches.parse([*media[:9], condition, f"t={timestamp}", "v=5"], "hosting", area)

        host = service.Host(Mock(status=Mock(return_value={"world": {}})), Mock(generation=session),
                            "build", None, "127.0.0.1", 0, False, None, native_backend="cpp",
                            native_events=False, native_guest=True, native_zones=True)
        host.zone_epoch = epoch
        host.observe_host_frame({"state": "hosting", "map": area, "save_scope": save, "sequence": 6,
                                 runtime.NATIVE_RESIDENT_HOST_STATUS: True, switches.KEY: {actor: row}})
        with patch.object(service.time, "time_ns", return_value=(origin + 4100) * 1_000_000):
            snapshot = host.snapshot_for_guest("guest", "guest")
        self.assertEqual(snapshot[switches.MEDIA_CLOCK], origin + 4100)
        frame = snapshot["gameplay"][switches.KEY]

        args = (switches.RESIDENT_PROJECT, area, "@".join((session, epoch, save, pawn)), "-",
                f"{actor}|1|media=TV.mov|5|{origin}:4350")
        receipt = (f"native-resident-stock-switch-reply\t1\t{nonce}\tconnected\t{area}\t8\t{pawn}\taccepted\t-\n"
                   + "\t".join(media) + "\n")
        reply = switches.parse_resident_reply(receipt, (nonce, *args))
        with self.assertRaisesRegex(RuntimeError, "verify the requested state"):
            switches.parse_resident_reply(receipt.replace(f"t={origin}", f"t={origin + 1}"), (nonce, *args))

        game = {"state": "connected", "map": area, "save_scope": save, "sequence": 6,
                "pawns": {"local": {"name": pawn}}, runtime.NATIVE_RESIDENT_GUEST_STATUS: True}
        bridge = SimpleNamespace(command=AsyncMock(return_value=reply))
        client = SimpleNamespace(last_game=game, stock_interaction_scope=lambda: (session, epoch, area, pawn), bridge=bridge)
        view = switches.GuestView()
        view.note_media_clock(snapshot, received_at=10.0)
        with patch.object(switches.time, "monotonic", return_value=10.25):
            client.last_game = await view.project_resident(client, frame)
            self.assertIs(await view.project_resident(client, frame), client.last_game)
        bridge.command.assert_awaited_once_with(*args, timeout=.35, update_status=False, skip_if_busy=True)
        self.assertEqual(view.media_position(origin, 13.0), "-")
        view.note_media_clock({**snapshot, "zone_epoch": "f" * 32}, received_at=10.0)
        self.assertEqual(view.media_position(origin, 10.25), "-")

    async def test_media_receipt_without_clock_recovers_playhead_once(self):
        area = OBSERVATORY
        session, epoch, save, nonce = ("1" * 32, "2" * 32, "3" * 32, "4" * 32)
        pawn = f"Player_FP_C {area}.Observitory_P:PersistentLevel.Player_FP_C_1"
        origin = 1_795_000_000_000
        for kind, filename in (("Prop_TV_01_C", "TV.mov"), ("Prop_Radio01_C", "Song.wav")):
            with self.subTest(kind=kind):
                actor = f"{kind} {area}.Observitory_P:PersistentLevel.{kind}_1"
                media = [switches.TAG, area, actor, "1", "0", "0", "0", "-", "-",
                         f"media={filename}", f"t={origin}", "v=5"]
                state = switches.parse(media, "hosting", area)
                frame = {"map": area, "epoch": epoch, "switches": {actor: state}}
                game = {"state": "connected", "map": area, "save_scope": save, "sequence": 6,
                        "pawns": {"local": {"name": pawn}}, runtime.NATIVE_RESIDENT_GUEST_STATUS: True}
                header = f"native-resident-stock-switch-reply\t1\t{nonce}\tconnected\t{area}\t8\t{pawn}\taccepted\t-\n"
                media_row = "\t".join(media) + "\n"
                unavailable_row = f"{switches.UNAVAILABLE_TAG}\t{area}\t{actor}\n"
                rows = iter((media_row, unavailable_row, media_row))

                def apply(*args, **kwargs):
                    return switches.parse_resident_reply(header + next(rows), (nonce, *args))

                bridge = SimpleNamespace(command=AsyncMock(side_effect=apply))
                client = SimpleNamespace(last_game=game, stock_interaction_scope=lambda: (session, epoch, area, pawn), bridge=bridge)
                view = switches.GuestView()
                snapshot = {"zone": area, "zone_epoch": epoch, switches.MEDIA_CLOCK: origin + 4100}
                with patch.object(switches.time, "monotonic", return_value=10.25) as clock:
                    client.last_game = await view.project_resident(client, frame, sequence="14", exact_actor=actor)
                    self.assertEqual(client.last_game[switches.KEY], {actor: state})
                    self.assertIs(await view.project_resident(client, frame), client.last_game)
                    view.note_media_clock({**snapshot, "zone_epoch": "f" * 32}, received_at=10.0)
                    self.assertIs(await view.project_resident(client, frame), client.last_game)
                    view.note_media_clock(snapshot, received_at=10.0)
                    client.last_game = await view.project_resident(client, frame)
                    self.assertIs(await view.project_resident(client, frame), client.last_game)
                    clock.return_value = 10.5
                    client.last_game = await view.project_resident(client, frame)
                    view.note_media_clock({**snapshot, switches.MEDIA_CLOCK: origin + 4300}, received_at=10.4)
                    self.assertIs(await view.project_resident(client, frame), client.last_game)
                self.assertEqual([call.args[3:] for call in bridge.command.await_args_list], [
                    ("14", f"{actor}|1|media={filename}|5|{origin}:-"),
                    ("-", f"{actor}|1|media={filename}|5|{origin}:4350"),
                    ("-", f"{actor}|1|media={filename}|5|{origin}:4600"),
                ])

    async def test_delayed_tv_on_ack_after_break_keeps_only_the_other_screens_playhead(self):
        area, session, epoch, save = OBSERVATORY, "1" * 32, "2" * 32, "3" * 32
        pawn = f"Player_FP_C {area}.Observitory_P:PersistentLevel.Player_FP_C_1"
        first, second = (f"Prop_TV_01_C {area}.Observitory_P:PersistentLevel.Prop_TV_01_C_{n}" for n in (1, 2))
        origin = 1_795_000_000_000
        playing = {actor: switches.parse([switches.TAG, area, actor, "1", "0", "0", "0", "-", "-",
                                          "media=TV.mov", f"t={origin}", f"v={version}"], "hosting", area)
                   for actor, version in ((first, 6), (second, 5))}
        broken = switches.parse([switches.TAG, area, first, "0", "0", "0", "0", "-", "-", "broken", "v=7"],
                                "hosting", area)
        view = switches.GuestView()
        game = {"state": "connected", "map": area, "save_scope": save, "sequence": 8,
                "pawns": {"local": {"name": pawn}}, runtime.NATIVE_RESIDENT_GUEST_STATUS: True}
        receipt = {**game, doors.LOCAL_SCOPE: pawn}
        command = AsyncMock(side_effect=[{**receipt, switches.KEY: playing},
                                         {**receipt, switches.KEY: {first: broken}}])
        frame = {"map": area, "epoch": epoch, "switches": {**playing, first: broken}}
        client = SimpleNamespace(last_game=game, zone_epoch=epoch, needs_travel=False, server_transitioning=False,
                                 stock_interaction_scope=lambda: (session, epoch, area, pawn),
                                 stock_switch_view=view, gameplay={switches.KEY: frame}, bridge=SimpleNamespace(command=command))
        view.note_media_clock({"zone": area, "zone_epoch": epoch, switches.MEDIA_CLOCK: origin + 4100}, received_at=10.)
        with patch.object(switches.time, "monotonic", return_value=10.25):
            client.last_game = await view.project_resident(client, {**frame, "switches": playing})
            self.assertEqual(set(view.media_with_playhead), {first, second})
            # The break snapshot arrived before the reply to the guest's earlier power press.
            await switches.apply_interaction(client, {**frame, "switches": {first: playing[first]}}, first,
                                             sequence="14", media_clock=origin + 4200)
            self.assertIs(await view.project_resident(client, frame), client.last_game)
        self.assertEqual(command.await_count, 2)
        self.assertEqual(command.await_args.args[3:], ("14", f"{first}|0|broken|7"))
        self.assertEqual(client.last_game[switches.KEY], frame["switches"])
        self.assertEqual(view.media_with_playhead, {second: ("TV.mov", origin)})

    async def test_media_report_retry_projects_current_playhead_before_snapshot(self):
        area = OBSERVATORY
        actor = f"Prop_Radio01_C {area}.Observitory_P:PersistentLevel.Prop_Radio01_C_1"
        pawn = f"Player_FP_C {area}.Observitory_P:PersistentLevel.Player_FP_C_1"
        session, epoch, save, operation = ("1" * 32, "2" * 32, "3" * 32, "4" * 32)
        origin = 1_795_000_000_000
        row = switches.parse([switches.TAG, area, actor, "1", "0", "0", "0", "-", "-",
                              "media=Song.wav", f"t={origin}", "v=5"], "hosting", area)
        game = {"map": area, "state": "hosting"}
        host = SimpleNamespace(zone_epoch=epoch, last_game=game, native_recipients=lambda: {
            "guest": {"connected": True, "pawn": pawn}}, transitioning=False, stopping=False,
            native_checkpoint_unsafe=False, resident_native_host=True,
            party={"players": {"guest": {"downed": False}}, "wipe": None, "pending_spawns": {}, "receipts": {}})
        stock = SimpleNamespace(command=AsyncMock(return_value={
            **game, switches.KEY: {actor: row}, "ack": {"message": "stock switch report applied"},
        }))
        target = f"{epoch}@{actor}@1"
        with patch.object(switches.time, "time_ns", side_effect=((origin + 100) * 1_000_000, (origin + 4200) * 1_000_000)):
            lost = await switches.interact(host, stock, "guest", target, operation, switches.REPORT)
            result = await switches.interact(host, stock, "guest", target, operation, switches.REPORT)
        self.assertEqual(lost[switches.MEDIA_CLOCK], origin + 100)
        self.assertEqual(result, {**lost, switches.MEDIA_CLOCK: origin + 4200})
        self.assertNotIn(switches.MEDIA_CLOCK, host.party["receipts"]["guest"][0]["result"])
        stock.command.assert_awaited_once()

        client = service.Client.__new__(service.Client)
        client.zone_epoch = epoch
        client.needs_travel = client.server_transitioning = False
        client.gameplay = {}
        client.stock_switch_view = switches.GuestView()
        client.stock_interaction_scope = lambda: (session, epoch, area, pawn)
        client.last_game = {"state": "connected", "map": area, "save_scope": save,
                            runtime.NATIVE_RESIDENT_GUEST_STATUS: True, "pawns": {"local": {"name": pawn}}}
        client.bridge = SimpleNamespace(command=AsyncMock(return_value={
            **client.last_game, doors.LOCAL_SCOPE: pawn, "sequence": 8, switches.KEY: {actor: row},
        }))
        client.request_resident_stock_outcome = AsyncMock(return_value=result)
        with patch.object(switches.time, "monotonic", return_value=10.):
            await client.apply_stock_power_report(client.stock_interaction_scope(), operation, save,
                                                  (actor, "1", "14"), (), resident=True)
        client.bridge.command.assert_awaited_once_with(
            switches.RESIDENT_PROJECT, area, f"{session}@{epoch}@{save}@{pawn}",
            "14", f"{actor}|1|media=Song.wav|5|{origin}:4200", timeout=2, update_status=False)

    async def test_late_guest_gets_broken_streamed_light_after_host_leaves_the_room(self):
        host = service.Host(Mock(status=Mock(return_value={"world": {}})), Mock(generation="a" * 32),
                            "build", None, "127.0.0.1", 0, False, None,
                            native_backend="cpp", native_events=False, native_guest=True, native_zones=True)
        host.roles = lambda: {"host": "host", "guest": "late-scout"}
        area, save, epoch = OBSERVATORY, "b" * 32, host.zone_epoch
        room = "/CommunityMaps/LoadedHarbor.Harbor:PersistentLevel."
        lamp = f"Red-Lamp_C {room}Red-Lamp_C_1"
        alarm = f"AlarmLight_BP_C {room}AlarmLight_BP_C_2"
        pawn = f"Player_FP_C {area}.Observitory_P:PersistentLevel.Player_FP_C_3"
        base = {"state": "hosting", "map": area, "save_scope": save, runtime.NATIVE_RESIDENT_HOST_STATUS: True}

        def observed(actor, version, *, condition="intact", powered=False):
            return switches.parse([switches.TAG, area, actor, str(int(powered)), "0", "0", "0", "-", "-",
                                   condition, f"v={version}"], "hosting", area)

        broken = observed(lamp, 5, condition="broken")
        sounding = observed(alarm, 6, powered=True)
        host.observe_host_frame(dict(base, sequence=6, **{switches.KEY: {lamp: broken, alarm: sounding}}))
        host.observe_host_frame(dict(base, sequence=7, **{switches.CENSUS: 7}))
        frame = host.snapshot_for_guest("late-guest", "guest")["gameplay"][switches.KEY]
        self.assertEqual(frame, {"map": area, "epoch": epoch, "sequence": 7, "switches": {lamp: broken}})

        visit = host.control.generation, epoch, area, pawn
        game = {"state": "connected", "map": area, "save_scope": save, "sequence": 10,
                "pawns": {"local": {"name": pawn}}, runtime.NATIVE_RESIDENT_GUEST_STATUS: True}
        receipt = {"state": "connected", "map": area, "sequence": 10, doors.LOCAL_SCOPE: pawn}
        command = AsyncMock(side_effect=[{**receipt, switches.KEY: {}}, {**receipt, switches.KEY: {lamp: broken}}])
        client = SimpleNamespace(last_game=game, stock_interaction_scope=lambda: visit,
                                 bridge=SimpleNamespace(command=command))
        guest_view = switches.GuestView()
        client.last_game = await guest_view.project_resident(client, frame)
        self.assertNotIn(lamp, client.last_game[switches.KEY])
        client.last_game = await guest_view.project_resident(client, frame)
        self.assertEqual(client.last_game[switches.KEY], {lamp: broken})
        await guest_view.project_resident(client, frame)
        self.assertEqual(command.await_count, 2)
        self.assertTrue(all(call.args[-1] == f"{lamp}|0|broken|5" for call in command.await_args_list))

        repaired = observed(lamp, 8)
        host.observe_host_frame(dict(base, sequence=8, **{switches.KEY: {lamp: repaired}, switches.CENSUS: 7}))
        self.assertEqual(host.public_gameplay()[switches.KEY]["switches"], {lamp: repaired})
        host.observe_host_frame(dict(base, sequence=9, **{switches.CENSUS: 9}))
        self.assertEqual(host.public_gameplay()[switches.KEY]["switches"], {})
        host.observe_host_frame(dict(base, sequence=10, **{switches.KEY: {lamp: observed(lamp, 10, condition="removed")}}))
        host.zone_epoch = "f" * 32
        host.observe_host_frame(dict(base, sequence=11, **{switches.CENSUS: 11}))
        self.assertEqual(host.public_gameplay()[switches.KEY]["switches"], {})

    def test_late_guest_does_not_receive_superseded_streamed_lamp_damage(self):
        area, epoch = OBSERVATORY, "2" * 32
        room = "/CommunityMaps/Outbuilding.Outbuilding:PersistentLevel."
        lamp = f"Red-Lamp_C {room}Red-Lamp_C_1"
        other_lamp = f"Red-Lamp_C {room}Red-Lamp_C_2"
        bridge = runtime.Bridge(None, None)

        def status(sequence, *rows):
            report = f"schema\t1\nseq\t{sequence}\nsession\thost\thosting\t{area}\t1\t0\n"
            report += "".join("\t".join(row) + "\n" for row in rows)
            game = bridge._parse_status(report)
            self.assertIsNotNone(game)
            return game

        def power(tag, actor, version, condition):
            return tag, area, actor, "0", "0", "0", "0", "-", "-", condition, f"v={version}"

        for evidence in (
            (switches.RETIRED_TAG, area, lamp, "13"),
            power(switches.RETAINED_TAG, lamp, 13, "intact"),
        ):
            with self.subTest(evidence=evidence[0]):
                view = switches.HostView()
                broken = status(11, power(switches.TAG, lamp, 10, "broken"),
                                power(switches.TAG, other_lamp, 11, "removed"))
                view.observe(broken, epoch)
                earlier = status(12, (switches.RETIRED_TAG, area, lamp, "9"))
                view.observe(earlier, epoch)
                self.assertEqual(view.frame(earlier, epoch)["switches"], broken[switches.KEY])

                changed = status(13, evidence)
                view.observe(changed, epoch)
                self.assertEqual(view.frame(changed, epoch)["switches"],
                                 {other_lamp: broken[switches.KEY][other_lamp], **changed.get(switches.RETAINED, {})})

                # Native history is bounded. Its eventual eviction must never
                # make the original break become current again.
                expired = status(14)
                view.observe(expired, epoch)
                self.assertEqual(view.frame(expired, epoch)["switches"], {other_lamp: broken[switches.KEY][other_lamp]})

    async def test_guest_receives_lamp_removed_between_observed_frames(self):
        area, session, save, epoch = OBSERVATORY, "a" * 32, "b" * 32, "c" * 32
        actor = "Red-Lamp_C /CommunityMaps/Harbor-Room.Harbor:PersistentLevel.Red-Lamp_C_1"
        pawn = f"Player_FP_C {area}.Observitory_P:PersistentLevel.Player_FP_C_2"
        bridge = runtime.Bridge(None, None)

        def status(sequence, *rows):
            return bridge._parse_status(
                f"schema\t1\nseq\t{sequence}\nsession\thost\thosting\t{area}\t1\t0\n"
                f"native-save-scope\t{save}\n"
                + "".join("\t".join(row) + "\n" for row in rows)
            )

        def lamp(tag, condition, version):
            return tag, area, actor, "0", "0", "0", "0", "-", "-", condition, f"v={version}"

        host = switches.HostView()
        intact = status(4, lamp(switches.TAG, "intact", 4))
        host.observe(intact, epoch)
        # The worker misses the native frame containing the live removal.
        hidden = status(6, lamp(switches.RETAINED_TAG, "removed", 5))
        self.assertIsNotNone(hidden)
        host.observe(hidden, epoch)
        removed = hidden[switches.RETAINED][actor]
        self.assertEqual(host.frame(hidden, epoch)["switches"], {actor: removed})

        expired = status(7)
        host.observe(expired, epoch)
        frame = host.frame(expired, epoch)
        self.assertEqual(frame["switches"], {actor: removed})
        visit = session, epoch, area, pawn
        game = {"state": "connected", "map": area, "save_scope": save, "sequence": 10,
                "pawns": {"local": {"name": pawn}}, runtime.NATIVE_RESIDENT_GUEST_STATUS: True}
        command = AsyncMock(return_value={"state": "connected", "map": area, "sequence": 10,
                                          doors.LOCAL_SCOPE: pawn, switches.KEY: {actor: removed}})
        client = SimpleNamespace(last_game=game, stock_interaction_scope=lambda: visit,
                                 bridge=SimpleNamespace(command=command))
        self.assertEqual((await switches.GuestView().project_resident(client, frame))[switches.KEY], {actor: removed})
        command.assert_awaited_once_with(switches.RESIDENT_PROJECT, area, f"{session}@{epoch}@{save}@{pawn}",
                                         "-", f"{actor}|0|removed|5", timeout=.35, update_status=False, skip_if_busy=True)

        replacement = status(8, lamp(switches.TAG, "intact", 8))
        host.observe(replacement, epoch)
        host.observe(status(9), epoch)
        self.assertEqual(host.frame(status(9), epoch), {})

    async def test_late_guest_gets_intact_lamp_state_after_host_unloads_its_room(self):
        area, session, save, epoch = OBSERVATORY, "a" * 32, "b" * 32, "c" * 32
        room = "/CommunityMaps/LoadedHarbor.Harbor:PersistentLevel."
        first = f"Gas-Lamp_C {room}Gas-Lamp_C_1"
        second = f"Oil-Lamp_C {room}Oil-Lamp_C_2"
        wall = f"AlarmLight_BP_C {room}AlarmLight_BP_C_3"
        pawn = f"Player_FP_C {area}.Observitory_P:PersistentLevel.Player_FP_C_2"
        tag = "native-stock-switch-retained"

        def status(sequence, *rows):
            return ("schema\t1\n" + f"seq\t{sequence}\nsession\thost\thosting\t{area}\t1\t0\n"
                    + f"native-save-scope\t{save}\nnative-resident-host-status\t1\n"
                    + "".join("\t".join(row) + "\n" for row in rows))

        def lamp(actor, powered, version, *, record=tag):
            return record, area, actor, str(powered), "0", "0", "0", "-", "-", "intact", f"v={version}"

        bridge = runtime.Bridge(None, None)
        host_view = switches.HostView()
        visible = bridge._parse_status(status(8, lamp(first, 1, 6, record=switches.TAG),
                                              lamp(second, 0, 7, record=switches.TAG),
                                              lamp(wall, 1, 8, record=switches.TAG)))
        host_view.observe(visible, epoch)
        hidden = bridge._parse_status(status(9, (switches.CENSUS_TAG, area, "9"),
                                             lamp(first, 1, 6), lamp(second, 0, 7)))
        host_view.observe(hidden, epoch)
        frame = host_view.frame(hidden, epoch)
        expected = {actor: visible[switches.KEY][actor] for actor in (first, second)}
        self.assertEqual(frame, {"map": area, "epoch": epoch, "sequence": 9, "switches": expected})

        visit = session, epoch, area, pawn
        game = {"state": "connected", "map": area, "save_scope": save, "sequence": 11,
                "pawns": {"local": {"name": pawn}}, runtime.NATIVE_RESIDENT_GUEST_STATUS: True}
        command = AsyncMock(return_value={"state": "connected", "map": area, "sequence": 11,
                                          doors.LOCAL_SCOPE: pawn, switches.KEY: expected})
        guest = SimpleNamespace(last_game=game, stock_interaction_scope=lambda: visit, bridge=SimpleNamespace(command=command))
        self.assertEqual((await switches.GuestView().project_resident(guest, frame))[switches.KEY], expected)
        command.assert_awaited_once_with(switches.RESIDENT_PROJECT, area, f"{session}@{epoch}@{save}@{pawn}",
                                         "-", f"{first}|1|intact|6", f"{second}|0|intact|7",
                                         timeout=.35, update_status=False, skip_if_busy=True)

        reloaded = bridge._parse_status(status(12, lamp(first, 0, 12, record=switches.TAG), lamp(second, 0, 7)))
        host_view.observe(reloaded, epoch)
        self.assertEqual(host_view.frame(reloaded, epoch)["switches"][first], reloaded[switches.KEY][first])
        self.assertFalse(host_view.frame(reloaded, epoch)["switches"][first]["powered"])
        self.assertEqual(host_view.frame(hidden, "d" * 32)["switches"], {})

        broken = {**expected[first], "powered": False, "lamp": "broken", switches.OBSERVED: 5}
        host_view.observe({**visible, switches.KEY: {first: broken}}, epoch)
        self.assertEqual(host_view.frame(hidden, epoch)["switches"], expected)
        newer_break = {**broken, switches.OBSERVED: 8}
        host_view.observe({**visible, switches.KEY: {first: newer_break}}, epoch)
        with patch.object(switches, "_MAX_POWER_ROWS", 1):
            self.assertEqual(host_view.frame(hidden, epoch)["switches"], {first: newer_break})

        invalid = (lamp(first, 1, 6)[:-1], (*lamp(first, 1, 6)[:-2], "broken", "v=6"),
                   lamp(f"Gas-Lamp_C {area}.Observitory_P:PersistentLevel.Gas-Lamp_C_1", 1, 6))
        for row in invalid:
            with self.subTest(row=row):
                self.assertIsNone(bridge._parse_status(status(9, row)))
        self.assertIsNone(bridge._parse_status(status(9, lamp(first, 1, 6), lamp(first, 1, 6))))

    async def test_streamed_candle_and_media_keep_power_and_playback_until_host_returns(self):
        area, session, save, epoch = OBSERVATORY, "a" * 32, "b" * 32, "c" * 32
        room = "/CommunityMaps/Harbor-Room.Harbor:PersistentLevel."
        candle = f"Custom-Candle_C {room}Custom-Candle_C_1"
        radio = f"Custom-Radio_C {room}Custom-Radio_C_2"
        television = f"Custom-TV_C {room}Custom-TV_C_3"
        pawn = f"Player_FP_C {area}.Observitory_P:PersistentLevel.Player_FP_C_2"
        origin = 1_795_000_000_000

        def power(tag, actor, version, enabled=True, filename=None):
            base = (tag, area, actor, str(int(enabled)), "0", "0", "0", "-", "-")
            return (*base, *((f"media={filename}", f"t={origin}") if filename else ()), f"v={version}")

        muted = power(switches.RETAINED_TAG, radio, 10, enabled=False)
        rows = (power(switches.RETAINED_TAG, candle, 4),
                power(switches.RETAINED_TAG, radio, 5, filename="Même chanson.wav"),
                power(switches.RETAINED_TAG, television, 6, filename="TV.mov"))
        header = (f"schema\t1\nseq\t9\nsession\thost\thosting\t{area}\t1\t0\n"
                  f"native-save-scope\t{save}\nnative-resident-host-status\t1\n"
                  f"{switches.CENSUS_TAG}\t{area}\t9\n")
        bridge = runtime.Bridge(None, None)
        host_view = switches.HostView()
        game = bridge._parse_status(header + "".join("\t".join(row) + "\n" for row in rows))
        host_view.observe(game, epoch)
        frame = host_view.frame(game, epoch)
        self.assertEqual(frame["switches"], game[switches.RETAINED])
        self.assertEqual(frame["switches"][radio][switches.MEDIA_ORIGIN], origin)
        self.assertEqual(frame["switches"][television]["media"], "TV.mov")
        self.assertEqual(frame["sequence"], 9)

        current = {"state": "connected", "map": area, "save_scope": save, "sequence": 11,
                   "pawns": {"local": {"name": pawn}}, runtime.NATIVE_RESIDENT_GUEST_STATUS: True}
        command = AsyncMock(return_value=dict(current, **{doors.LOCAL_SCOPE: pawn, switches.KEY: frame["switches"]}))
        guest = SimpleNamespace(last_game=current, stock_interaction_scope=lambda: (session, epoch, area, pawn),
                                bridge=SimpleNamespace(command=command))
        view = switches.GuestView()
        view.note_media_clock({"zone": area, "zone_epoch": epoch, switches.MEDIA_CLOCK: origin + 5000}, received_at=10.0)
        with patch.object(switches.time, "monotonic", return_value=10.25):
            projected = await view.project_resident(guest, frame)
        self.assertEqual(projected[switches.KEY], frame["switches"])
        command.assert_awaited_once_with(
            switches.RESIDENT_PROJECT, area, f"{session}@{epoch}@{save}@{pawn}", "-",
            f"{candle}|1|-|4", f"{radio}|1|media=Même chanson.wav|5|{origin}:5250",
            f"{television}|1|media=TV.mov|6|{origin}:5250", timeout=.35, update_status=False, skip_if_busy=True,
        )

        after = bridge._parse_status(header + "\t".join(muted) + "\n"
                                     + "\t".join(power(switches.TAG, candle, 11, enabled=False)) + "\n")
        host_view.observe(after, epoch)
        newest = host_view.frame(after, epoch)["switches"]
        self.assertFalse(newest[radio]["powered"] or newest[candle]["powered"])
        self.assertNotIn("media", newest[radio])
        self.assertNotIn(switches.MEDIA_ORIGIN, newest[radio])
        self.assertEqual(host_view.frame(after, "d" * 32)["switches"], after[switches.KEY])
        for extra in (f"door={television}", "removed"):
            invalid = (*rows[0][:-1], extra, rows[0][-1])
            with self.subTest(extra=extra), self.assertRaises(ValueError):
                switches.parse(invalid, "hosting", area)

    def test_power_history_reserves_snapshot_space_for_live_devices(self):
        view = switches.HostView()
        epoch = "a" * 32
        base = {"state": "hosting", "map": OBSERVATORY}
        template = "Light_BP_C /CommunityMaps/Shop.Shop:PersistentLevel.Light_BP_C_{}"
        first, second, third = (template.format(index) for index in range(1, 4))
        lights = {first: {"lamp": "broken", switches.OBSERVED: 1},
                  second: {"lamp": "broken", switches.OBSERVED: 2},
                  third: {"lamp": "removed", switches.OBSERVED: 3}}
        live = {VALVE: {"powered": True}}
        with patch.object(switches, "_MAX_POWER_ROWS", 2):
            for actor, state in lights.items():
                view.observe({**base, switches.KEY: {actor: state}}, epoch)
            self.assertEqual(view.frame(base, epoch)["switches"], {third: lights[third], second: lights[second]})
            self.assertEqual(view.frame({**base, switches.KEY: live}, epoch)["switches"], {**live, third: lights[third]})

    async def test_late_latch_interaction_updates_the_exact_linked_door_before_the_census(self):
        area = "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P"
        prefix = area + ".CrossRoads_P:PersistentLevel."
        latch = "DoorLatch_BP_C " + prefix + "DoorLatch_BP_C_2"
        door = "Door_Metal_03_BP_C " + prefix + "Door_Metal_03_Window_BP_C_16"
        other = door[:-2] + "17"
        ticket, epoch, local = "a" * 32, "b" * 32, "exact local pawn"
        shape = {"locked": True, "open": False, "yaw": 0}
        game = {"state": "hosting", "map": area, "sequence": 8, "pawns": {"local": {"name": local}},
                doors.KEY: {door: shape, other: shape}}
        host = SimpleNamespace(
            zone_epoch=epoch, last_game=game, native_recipients=lambda: {"guest": {"connected": True, "pawn": "bound guest"}},
            transitioning=False, stopping=False, native_checkpoint_unsafe=False,
            party={"players": {"guest": {"downed": False}}, "wipe": None, "pending_spawns": {}, "receipts": {}},
        )
        raw = (f"native-stock-interaction-reply\t1\t{ticket}\thosting\t{area}\t8\t{local}\taccepted\t"
               f"stock switch interaction dispatched\n{switches.TAG}\t{area}\t{latch}\t0\t90\t0\t0\t-\t-\tdoor={door}\n")
        captured = runtime.Bridge._local_stock_interaction_reply(raw, (ticket, switches.ACTION, latch, "bound guest"))
        bridge = SimpleNamespace(command=AsyncMock(return_value=captured))
        result = await switches.interact(host, bridge, "guest", f"{epoch}@{latch}", ticket)
        bridge.command.assert_awaited_once_with(switches.ACTION, latch, "bound guest", timeout=3)
        self.assertEqual(host.last_game[doors.KEY], {door: dict(shape, locked=False), other: shape})
        self.assertEqual(host.last_game[switches.KEY][latch]["door"], door)
        self.assertIs(game[doors.KEY][door], shape)

        connected = dict(game, state="connected")
        projected = dict(captured, state="connected")
        client = SimpleNamespace(last_game=connected, zone_epoch=epoch, gameplay={}, needs_travel=False,
                                 server_transitioning=False, stock_switch_view=switches.GuestView(),
                                 bridge=SimpleNamespace(command=AsyncMock(return_value=projected)))
        await switches.apply_interaction(client, result[switches.KEY], latch)
        client.bridge.command.assert_awaited_once_with(switches.PROJECT, latch, area, "0", "90.0", "0.0", "0.0",
                                                      f"door={door}", timeout=2)
        self.assertEqual(client.last_game[doors.KEY], host.last_game[doors.KEY])
        with self.assertRaisesRegex(RuntimeError, "invalid state"):
            runtime.Bridge._local_stock_interaction_reply(raw.replace("door=" + door, "door=../wrong"),
                                                         (ticket, switches.ACTION, latch, "bound guest"))
        bridge.command.reset_mock()
        bridge.command.return_value = dict(captured, ack={"message": "stock latch interaction dispatched"})
        operation = "c" * 32
        pending = await switches.interact(host, bridge, "guest", f"{epoch}@{latch}", operation)
        self.assertEqual(pending, {"native_stock_switch_interaction": {"actor": latch, "powered": False, "pending": True}})
        self.assertEqual(await switches.interact(host, bridge, "guest", f"{epoch}@{latch}", operation), pending)
        bridge.command.assert_awaited_once_with(switches.ACTION, latch, "bound guest", timeout=3)

    async def test_guest_power_report_applies_absolute_result_once(self):
        area = "/CommunityMaps/Shelter"
        actor = f"Prop_Radio01_C {area}.Shelter:PersistentLevel.Radio_1"
        epoch, nonce = "e" * 32, "a" * 32
        off = {"powered": False, "angles": [0, 0, 0], "lights": {}}
        game = {"map": area, "state": "hosting", switches.KEY: {actor: off}}
        host = SimpleNamespace(zone_epoch=epoch, last_game=game, native_recipients=lambda: {"guest": {
            "connected": True, "pawn": "qualified guest"}}, transitioning=False, stopping=False,
            native_checkpoint_unsafe=False, party={"players": {"guest": {"downed": False}}, "wipe": None,
                                                   "pending_spawns": {}, "receipts": {}})
        reply = dict(game, ack={"message": "stock switch report applied"})
        bridge = SimpleNamespace(command=AsyncMock(return_value=reply))
        local = switches.local_outcome(f"stock-switch-state:12:0:{actor}")
        self.assertEqual(local, (actor, "0", "12"))
        for invalid in ("12:2", "0:0", "9007199254740992:0", "１２:0"):
            self.assertIsNone(switches.local_outcome(f"stock-switch-state:{invalid}:{actor}"))
        request = f"{epoch}@{actor}@0"
        result = await switches.interact(host, bridge, "guest", request, nonce, switches.REPORT)
        self.assertEqual(result["native_stock_switch_interaction"], {"actor": actor, "powered": False, "origin": "player"})
        self.assertEqual(await switches.interact(host, bridge, "guest", request, nonce, switches.REPORT), result)
        bridge.command.assert_awaited_once_with(switches.REPORT, actor, "qualified guest", "0", timeout=3)
        with self.assertRaisesRegex(switches.party.RuleError, "operation_id_conflict"):
            await switches.interact(host, bridge, "guest", f"{epoch}@{actor}@1", nonce, switches.REPORT)

        connected = dict(game, state="connected")
        bridge.command.reset_mock()
        bridge.command.return_value = connected
        frame = result[switches.KEY]
        self.assertIs(await switches.project(bridge, connected, frame, epoch), connected)
        bridge.command.assert_not_awaited()
        self.assertIs(await switches.project(bridge, connected, frame, epoch, sequence="12"), connected)
        bridge.command.assert_awaited_once_with(switches.PROJECT, actor, area, "0", "0", "0", "0", "ack=12", timeout=2)

    async def test_lost_guest_switch_reply_reuses_host_receipt_without_releasing_preview(self):
        actor = f"Prop_Radio01_C {OBSERVATORY}.Observitory_P:PersistentLevel.Prop_Radio01_C_1"
        epoch, operation = "e" * 32, "a" * 32
        visit = "session", epoch, OBSERVATORY, "local pawn"
        game = {"map": OBSERVATORY, "state": "hosting"}
        host = SimpleNamespace(zone_epoch=epoch, last_game=game, native_recipients=lambda: {"guest": {
            "connected": True, "pawn": "qualified guest"}}, transitioning=False, stopping=False,
            native_checkpoint_unsafe=False, resident_native_host=True,
            party={"players": {"guest": {"downed": False}}, "wipe": None, "pending_spawns": {}, "receipts": {}})
        row = {"powered": True, "angles": [0, 0, 0], "panel": "-", "lights": {}}
        engine = SimpleNamespace(command=AsyncMock(side_effect=[
            LocalCommandNotSubmitted("the game did not claim the report"),
            {**game, switches.KEY: {actor: row}, "ack": {"message": "stock switch report applied"}},
        ]))

        disconnected = asyncio.Event()
        recovered = False

        async def request(action, nonce, target):
            result = await switches.interact(host, engine, "guest", f"{epoch}@{target}", nonce, action)
            if client.gameplay_action.await_count == 2:
                client.last_game["state"] = "disconnected"
                disconnected.set()
                raise link.ActionTimeout("lost after host settlement")
            self.assertTrue(recovered)
            return result

        client = service.Client.__new__(service.Client)
        client.host_session, client.zone_epoch, client.expected_zone = visit[:3]
        client.stopping = client.needs_travel = client.suspended = False
        client.last_game = {service.NATIVE_RESIDENT_GUEST_STATUS: True, "save_scope": "save", "map": OBSERVATORY,
                            "state": "connected", "pawns": {"local": {"name": visit[3]}}}
        client.stock_interaction_scope = lambda: visit if client.last_game["state"] == "connected" else None
        client.bridge = SimpleNamespace(command=AsyncMock())
        client.gameplay_action = AsyncMock(side_effect=request)
        target = f"stock-switch-state:12:1:{actor}"
        with patch.object(switches, "apply_interaction", new_callable=AsyncMock) as project:
            task = asyncio.create_task(client.apply_stock_interaction(visit, operation, target))
            try:
                await asyncio.wait_for(disconnected.wait(), 1)
                await asyncio.sleep(.18)
                self.assertFalse(task.done())
                self.assertEqual(client.gameplay_action.await_count, 2)
                project.assert_not_awaited()
                recovered = True
                client.last_game["state"] = "connected"
                result = await asyncio.wait_for(task, 1.)
            finally:
                task.cancel()
                await asyncio.gather(task, return_exceptions=True)
            project.assert_awaited_once_with(client, result[switches.KEY], actor, sequence="12", media_clock=None)
        expected = (switches.REPORT, operation, f"{actor}@1")
        self.assertEqual([call.args for call in client.gameplay_action.await_args_list], [expected] * 3)
        engine.command.assert_awaited_with(switches.RESIDENT_REPORT, "qualified guest", "guest", actor, "1", operation, OBSERVATORY,
                                           timeout=3, update_status=False)
        self.assertEqual(engine.command.await_args_list, [engine.command.await_args] * 2)
        client.bridge.command.assert_not_awaited()

        async def leave_save(*args):
            client.last_game["save_scope"] = "next save"
            raise link.ActionTimeout("old visit ended")

        client.gameplay_action.reset_mock(side_effect=True)
        client.gameplay_action.side_effect = leave_save
        with patch.object(switches, "apply_interaction", new_callable=AsyncMock) as project:
            with self.assertRaisesRegex(ValueError, "stock interaction visit changed"):
                await service.Client.apply_stock_interaction(client, visit, operation, target)
            project.assert_not_awaited()
        client.gameplay_action.assert_awaited_once_with(*expected)
        client.bridge.command.assert_not_awaited()

    async def test_lost_native_power_reply_preserves_newer_toggle_and_retirement(self):
        area = OBSERVATORY
        actor = f"Prop_Radio01_C {area}.Observitory_P:PersistentLevel.Prop_Radio01_C_1"
        pawn = f"Player_FP_C {area}.Observitory_P:PersistentLevel.Player_FP_C_1"
        epoch, first, second, ticket = (key * 32 for key in "1234")
        game = {"map": area, "state": "hosting", "sequence": 20, "pawns": {"local": {"name": pawn}}}
        roster = {guest: {"connected": True, "pawn": guest + " pawn"} for guest in ("first", "second")}
        host = SimpleNamespace(zone_epoch=epoch, last_game=game, native_recipients=lambda: roster,
            transitioning=False, stopping=False, native_checkpoint_unsafe=False, resident_native_host=True,
            party={"players": {guest: {"downed": False} for guest in roster}, "wipe": None,
                   "pending_spawns": {}, "receipts": {}})

        def wire(args, sequence, version, status="accepted"):
            power = args[4]
            header = f"native-resident-stock-switch-reply\t1\t{ticket}\thosting\t{area}\t{sequence}\t{pawn}\t{status}\t"
            row = f"{switches.TAG}\t{area}\t{actor}\t{power}\t0\t0\t0\t-\t-\tv={version}"
            return switches.parse_resident_reply(f"{header}\n{row}\n", (ticket, *args))

        async def native(*args, **options):
            self.assertEqual(args[6], area)
            self.assertEqual(options, {"timeout": 3, "update_status": False})
            if args[5] == second:
                return wire(args, 22, 23)
            self.assertEqual(args[5], first)
            if bridge.command.await_count == 1:
                raise LocalCommandReplyUnavailable("lost after the game applied the change")
            return wire(args, 24, 21, "replayed")

        bridge = SimpleNamespace(command=AsyncMock(side_effect=native))
        old_request, new_request = f"{epoch}@{actor}@1", f"{epoch}@{actor}@0"
        with self.assertRaisesRegex(switches.party.RuleError, switches.REPORT_BUSY):
            await switches.interact(host, bridge, "first", old_request, first, switches.REPORT)
        settled = await switches.interact(host, bridge, "second", new_request, second, switches.REPORT)
        current = host.last_game
        # The worker can still be waiting for the newer native observation.
        host.last_game = game
        replay = await switches.interact(host, bridge, "first", old_request, first, switches.REPORT)
        self.assertIs(host.last_game, game)
        self.assertFalse(settled[switches.KEY]["switches"][actor]["powered"])
        original = replay[switches.KEY]["switches"][actor]
        self.assertTrue(original["powered"])
        self.assertEqual(original[switches.OBSERVED], 21)
        self.assertEqual(bridge.command.await_args_list[0], bridge.command.await_args_list[2])
        self.assertEqual(await switches.interact(host, bridge, "first", old_request, first, switches.REPORT), replay)
        self.assertEqual(bridge.command.await_count, 3)

        self.assertIs(switches.merge_readback(current, actor, original), current)
        retired = {**game, switches.RETIRED: {actor: 25}}
        self.assertIs(switches.merge_readback(retired, actor, original), retired)
        retained = {**game, switches.RETAINED: {actor: current[switches.KEY][actor]}}
        self.assertIs(switches.merge_readback(retained, actor, original), retained)

    def test_native_power_press_waits_for_a_playable_scope_and_discards_an_earlier_save(self):
        session, visit, save, old_save, stale_visit = (key * 32 for key in "12345")
        scope = session, visit, OBSERVATORY, "pawn"
        earlier_scope = session, visit, OBSERVATORY, "earlier pawn"
        actor = f"Prop_Radio01_C {OBSERVATORY}.Observitory_P:PersistentLevel.Prop_Radio01_C_1"
        target = f"stock-switch-state:2:1:{actor}"
        memory = Mock(side_effect=[[
            ((session, visit, old_save, *scope[2:]), 1, f"stock-switch-state:1:0:{actor}"),
            ((session, visit, save, *scope[2:]), 2, target),
            ((session, stale_visit, save, *scope[2:]), 3, f"stock-switch-state:3:0:{actor}"),
        ], [], [], []])
        client = service.Client.__new__(service.Client)
        client.host_session, client.zone_epoch, client.expected_zone = scope[:3]
        client.last_game = {"save_scope": old_save}
        client.bridge = SimpleNamespace(resident_power_presses=memory, input_namespace=service.uuid.UUID(int=1))
        deferred = deque()
        operation = service.uuid.uuid5(client.bridge.input_namespace, f"{session}:{visit}:{save}:power:2").hex

        with patch.object(service.time, "monotonic", return_value=10.) as clock:
            self.assertEqual(list(client.resident_power_inputs(earlier_scope, deferred)), [])
            self.assertEqual(len(deferred), 2)
            clock.return_value = 10.2
            self.assertEqual(list(client.resident_power_inputs(None, deferred)), [])
            clock.return_value = 10.4
            client.last_game = {"save_scope": save}
            self.assertEqual(list(client.resident_power_inputs(scope, deferred)), [(operation, target)])
            self.assertEqual(len(deferred), 1)
            clock.return_value = 12.
            client.last_game = {"save_scope": old_save}
            self.assertEqual(list(client.resident_power_inputs(scope, deferred)), [])
            self.assertFalse(deferred)

    async def test_resident_power_frames_confirm_the_exact_device_and_visit(self):
        area = "/Game/Classes/Maps/Maps_OverWorld/Observitory_P"
        pawn = f"Player_FP_C {area}.Observitory_P:PersistentLevel.Player_FP_C_1"
        lamp = f"Prop_Lantern_01_C {area}.Observitory_P:PersistentLevel.Prop_Lantern_01_C_1"
        session, epoch, scope, nonce = ("1" * 32, "2" * 32, "3" * 32, "4" * 32)
        context = "@".join((session, epoch, scope, pawn))
        expected = {"powered": True, "angles": [0.0, 0.0, 0.0], "panel": "-", "lights": {}, "lamp": "intact"}
        command = (nonce, switches.RESIDENT_PROJECT, area, context, "14", f"{lamp}|1|intact|6")
        reply = (f"native-resident-stock-switch-reply\t1\t{nonce}\tconnected\t{area}\t8\t{pawn}\taccepted\t\n"
                 f"{switches.TAG}\t{area}\t{lamp}\t1\t0\t0\t0\t-\t-\tintact\n")
        parsed = switches.parse_resident_reply(reply, command)
        frame = {"map": area, "epoch": epoch, "switches": {lamp: dict(expected, observed_at=6)}}
        game = {"map": area, "state": "connected", "pawns": {"local": {"name": pawn}}, "sequence": 8,
                "save_scope": scope, "native_resident_guest_status": True}
        client = SimpleNamespace(last_game=game, stock_interaction_scope=lambda: (session, epoch, area, pawn),
                                 bridge=SimpleNamespace(command=AsyncMock(return_value=parsed)))
        projected = await switches.GuestView().project_resident(client, frame, sequence="14", exact_actor=lamp)
        self.assertEqual(projected[switches.KEY], {lamp: expected})
        client.bridge.command.assert_awaited_once_with(*command[1:], timeout=2, update_status=False)
        with self.assertRaisesRegex(RuntimeError, "unexpected device"):
            switches.parse_resident_reply(reply.replace("Prop_Lantern_01_C_1", "Prop_Lantern_01_C_2"), command)
        with self.assertRaisesRegex(RuntimeError, "different guest"):
            switches.parse_resident_reply(reply.replace("Player_FP_C_1", "Player_FP_C_2"), command)

    async def test_hidden_power_device_retries_without_delaying_a_new_state_or_local_ack(self):
        area, session, visit, save, nonce = "/CommunityMaps/Shelter", *("1" * 32, "2" * 32, "3" * 32, "4" * 32)
        pawn = f"Player_FP_C {area}.Shelter:PersistentLevel.Player_FP_C_1"
        lamp = f"Prop_Lantern_01_C {area}.Shelter:PersistentLevel.Prop_Lantern_01_C_1"
        state = {"powered": True, "lamp": "intact", switches.OBSERVED: 6}
        frame = {"map": area, "epoch": visit, "switches": {lamp: state}}
        header = f"native-resident-stock-switch-reply\t1\t{nonce}\tconnected\t{area}\t8\t{pawn}\taccepted\t\n"
        hidden = f"{switches.UNAVAILABLE_TAG}\t{area}\t{lamp}\n"
        context = "@".join((session, visit, save, pawn))
        command = (nonce, switches.RESIDENT_PROJECT, area, context, "-", f"{lamp}|1|intact|6")
        unavailable = switches.parse_resident_reply(header + hidden, command)
        self.assertEqual(unavailable["unavailable_switches"], {lamp})
        self.assertEqual(unavailable[switches.KEY], {})
        applied = f"{switches.TAG}\t{area}\t{lamp}\t1\t0\t0\t0\t-\t-\tintact\tv=7\n"
        for payload in (hidden + hidden, applied + hidden, hidden.replace(lamp, lamp + "2")):
            with self.assertRaisesRegex(RuntimeError, "unexpected device"):
                switches.parse_resident_reply(header + payload, command)
        with self.assertRaisesRegex(RuntimeError, "unexpected device"):
            switches.parse_resident_reply(header + hidden, (*command[:-1], f"{lamp}|0|absent|6"))

        game = {"map": area, "state": "connected", "sequence": 8, "save_scope": save,
                "native_resident_guest_status": True, "pawns": {"local": {"name": pawn}}}
        bridge = SimpleNamespace(command=AsyncMock(return_value=unavailable))
        client = SimpleNamespace(last_game=game, bridge=bridge,
                                 stock_interaction_scope=lambda: (session, visit, area, pawn))
        view = switches.GuestView()
        with patch.object(switches.time, "monotonic", return_value=10) as clock:
            await view.project_resident(client, frame)
            clock.return_value = 10.02
            self.assertIs(await view.project_resident(client, frame), game)
            bridge.command.assert_awaited_once_with(*command[1:], timeout=.35, update_status=False, skip_if_busy=True)

            await view.project_resident(client, frame, sequence="12", exact_actor=lamp)
            bridge.command.assert_awaited_with(*command[1:4], "12", command[5], timeout=2, update_status=False)
            newer = {**frame, "switches": {lamp: {**state, switches.OBSERVED: 7}}}
            await view.project_resident(client, newer)
            self.assertEqual(bridge.command.await_count, 3)

            bridge.command.return_value = switches.parse_resident_reply(
                header + applied, (*command[:-1], f"{lamp}|1|intact|7"))
            clock.return_value = 10.18
            projected = await view.project_resident(client, newer)
            self.assertTrue(projected[switches.KEY][lamp]["powered"])
            self.assertNotIn(lamp, view.projection_retry.pending)

    async def test_busy_resident_power_projects_only_the_latest_device_state(self):
        area, session, epoch, save = "/CommunityMaps/Shelter", *("1" * 32, "2" * 32, "3" * 32)
        pawn = f"Player_FP_C {area}.Shelter:PersistentLevel.Player_FP_C_1"
        lamp = f"Prop_Lantern_01_C {area}.Shelter:PersistentLevel.Prop_Lantern_01_C_1"
        game = {"map": area, "state": "connected", "sequence": 8, "save_scope": save,
                "native_resident_guest_status": True, "pawns": {"local": {"name": pawn}}}
        on = {"powered": True, "lamp": "intact", switches.OBSERVED: 6}
        off = {**on, "powered": False, switches.OBSERVED: 7}
        frame = {"map": area, "epoch": epoch, "switches": {lamp: on}}
        newest = {**frame, "switches": {lamp: off}}

        async def command(*args, skip_if_busy=False, **_options):
            if bridge.command.await_count == 1:
                self.assertTrue(skip_if_busy)
                raise LocalCommandDeferred("busy")
            return {**game, "sequence": 9, doors.LOCAL_SCOPE: pawn, switches.KEY: {lamp: off}}

        bridge = SimpleNamespace(command=AsyncMock(side_effect=command))
        client = SimpleNamespace(last_game=game, bridge=bridge,
                                 stock_interaction_scope=lambda: (session, epoch, area, pawn))
        view = switches.GuestView()
        self.assertIs(await view.project_resident(client, frame), game)
        self.assertEqual(view.project_cursor, 0)
        self.assertFalse(view.projection_retry.pending)
        projected = await view.project_resident(client, newest)
        self.assertEqual(projected[switches.KEY], newest["switches"])
        bridge.command.assert_awaited_with(switches.RESIDENT_PROJECT, area, "@".join((session, epoch, save, pawn)),
                                           "-", f"{lamp}|0|intact|7", timeout=.35, update_status=False,
                                           skip_if_busy=True)

    async def test_flood_control_guest_can_recover_closure_from_a_host_snapshot(self):
        session, visit, save, nonce = ("1" * 32, "2" * 32, "3" * 32, "4" * 32)
        pawn = f"Player_FP_C {SUBWAY}.Subway_01_P:PersistentLevel.Player_FP_C_2"
        game = {"map": SUBWAY, "state": "connected", "sequence": 8, "save_scope": save,
                runtime.NATIVE_RESIDENT_GUEST_STATUS: True, "pawns": {"local": {"name": pawn}}}
        local_press = switches.local_outcome(f"stock-switch-state:12:1:{VALVE}")
        self.assertEqual(local_press, (VALVE, "1", "12"))
        fields = [switches.TAG, SUBWAY, VALVE, "1", "0", "0", "0", "-", "-"]
        closed = switches.parse([*fields, "v=8"], "hosting", SUBWAY)
        frame = {"map": SUBWAY, "epoch": visit, "switches": {VALVE: closed}}
        context = "@".join((session, visit, save, pawn))
        command = (nonce, switches.RESIDENT_PROJECT, SUBWAY, context, "-", f"{VALVE}|1|-|8")
        reply = (f"native-resident-stock-switch-reply\t1\t{nonce}\tconnected\t{SUBWAY}\t8\t{pawn}\taccepted\t\n"
                 + "\t".join(fields) + "\n")
        client = SimpleNamespace(
            last_game=game, stock_interaction_scope=lambda: (session, visit, SUBWAY, pawn),
            bridge=SimpleNamespace(command=AsyncMock(return_value=switches.parse_resident_reply(reply, command))),
        )
        view = switches.GuestView()
        self.assertIs(await view.project_resident(client, {**frame, "epoch": "5" * 32}), game)
        client.bridge.command.assert_not_awaited()
        client.last_game = await view.project_resident(client, frame)
        self.assertEqual(client.last_game[switches.KEY], {VALVE: switches.state_payload(closed)})
        self.assertIs(await view.project_resident(client, frame), client.last_game)
        client.bridge.command.assert_awaited_once_with(*command[1:], timeout=.35, update_status=False, skip_if_busy=True)

    async def test_resident_guest_retires_a_power_row_only_after_the_host_census_covers_it(self):
        area, session, epoch, scope, nonce = "/CommunityMaps/Shelter", *("1" * 32, "2" * 32, "3" * 32, "4" * 32)
        pawn = f"Player_FP_C {area}.Shelter:PersistentLevel.Player_FP_C_1"
        alarm = f"AlarmLight_BP_C {area}.Shelter:PersistentLevel.AlarmLight_BP_C_2"
        command = (nonce, switches.RESIDENT_PROJECT, area, "@".join((session, epoch, scope, pawn)), "-",
                   f"{alarm}|0|absent|13")
        raw = (f"native-resident-stock-switch-reply\t1\t{nonce}\tconnected\t{area}\t14\t{pawn}\taccepted\t\n"
               f"{switches.ABSENT_TAG}\t{area}\t{alarm}\n")
        parsed = switches.parse_resident_reply(raw, command)
        with self.assertRaisesRegex(RuntimeError, "unexpected device"):
            switches.parse_resident_reply(raw, (*command[:-1], f"{alarm}|1|intact|13"))
        state = switches.parse([switches.TAG, area, alarm, "1", "0", "0", "0", "-", "-", "intact", "v=12"],
                               "connected", area)
        game = {"map": area, "state": "connected", "pawns": {"local": {"name": pawn}}, "sequence": 14,
                "save_scope": scope, "native_resident_guest_status": True, switches.KEY: {alarm: state}}
        client = SimpleNamespace(last_game=game, stock_interaction_scope=lambda: (session, epoch, area, pawn),
                                 bridge=SimpleNamespace(command=AsyncMock(return_value=parsed)))
        view = switches.GuestView()
        frame = {"map": area, "epoch": epoch, "switches": {}}
        self.assertIs(await view.project_resident(client, frame), game)
        self.assertIs(await view.project_resident(client, {**frame, "sequence": 11}), game)
        client.bridge.command.assert_not_awaited()
        projected = await view.project_resident(client, {**frame, "sequence": 13})
        self.assertEqual(projected[switches.KEY], {})
        client.bridge.command.assert_awaited_once_with(*command[1:], timeout=.35, update_status=False, skip_if_busy=True)

    async def test_full_host_power_view_retires_only_the_named_actor(self):
        area, session, epoch, save, nonce = OBSERVATORY, *("1" * 32, "2" * 32, "3" * 32, "4" * 32)
        root = f"{area}.Observitory_P:PersistentLevel."
        room = "/CommunityMaps/Outbuilding.Outbuilding:PersistentLevel."
        pawn = f"Player_FP_C {root}Player_FP_C_1"
        alarm = f"AlarmLight_BP_C {room}AlarmLight_BP_C_2"
        radio = f"Prop_Radio01_C {room}Prop_Radio01_C_3"
        lamp = f"Prop_Lantern_01_C {root}Prop_Lantern_01_C_4"

        def row(actor, version, *condition):
            return (switches.TAG, area, actor, "1", "0", "0", "0", "-", "-", *condition, f"v={version}")

        def status(*lines):
            return (f"schema\t1\nseq\t14\nsession\thost\thosting\t{area}\t1\t0\n"
                    + "".join("\t".join(fields) + "\n" for fields in lines))

        radio_state = switches.parse(row(radio, 12, "media=Current Song.wav"), "hosting", area)
        alarm_state = switches.parse(row(alarm, 12), "hosting", area)
        lamp_state = switches.parse(row(lamp, 14, "intact"), "hosting", area)
        context = "@".join((session, epoch, save, pawn))
        absence = f"{alarm}|0|absent|13"
        command = (nonce, switches.RESIDENT_PROJECT, area, context, "-", absence)
        reply = (f"native-resident-stock-switch-reply\t1\t{nonce}\tconnected\t{area}\t14\t{pawn}\taccepted\t\n"
                 f"{switches.ABSENT_TAG}\t{area}\t{alarm}\n")
        game = {"map": area, "state": "connected", "pawns": {"local": {"name": pawn}}, "sequence": 14,
                "save_scope": save, runtime.NATIVE_RESIDENT_GUEST_STATUS: True,
                switches.KEY: {alarm: alarm_state, radio: radio_state, lamp: lamp_state}}
        client = SimpleNamespace(last_game=game, stock_interaction_scope=lambda: (session, epoch, area, pawn),
                                 bridge=SimpleNamespace(command=AsyncMock(
                                     return_value=switches.parse_resident_reply(reply, command))))
        receipt = {"map": area, "epoch": epoch, "switches": {radio: radio_state}}
        alarm_receipt = {**receipt, "switches": {alarm: alarm_state}}
        view = switches.GuestView()
        gameplay = {}
        view.accept(gameplay, receipt, area, epoch, radio)

        bridge = runtime.Bridge(None, None)
        with patch.object(switches, "_MAX_POWER_ROWS", 1):
            host_game = bridge._parse_status(status((switches.RETIRED_TAG, area, alarm, "13"),
                                                     row(lamp, 14, "intact")))
            frame = switches.HostView().frame(host_game, epoch)
            self.assertEqual(frame["switches"], {lamp: lamp_state})
            self.assertEqual(frame["retired"], {alarm: 13})
            gameplay[switches.KEY] = frame
            view.reconcile(gameplay, area, epoch)
            self.assertEqual(view.receipts, {radio: radio_state})
            self.assertEqual(gameplay[switches.KEY]["switches"], {lamp: lamp_state, radio: radio_state})
            self.assertIsNone(view.accept(gameplay, alarm_receipt, area, epoch, alarm))
            self.assertIs(view.accept({switches.KEY: frame}, receipt, area, epoch, radio), receipt)
            projected = await view.project_resident(client, gameplay[switches.KEY])

        self.assertEqual(projected[switches.KEY], {lamp: lamp_state, radio: radio_state})
        client.bridge.command.assert_awaited_once_with(*command[1:], timeout=.35, update_status=False, skip_if_busy=True)

    async def test_room_reload_projects_last_confirmed_switch_after_snapshot_omission(self):
        area, session, epoch, save = OBSERVATORY, *("1" * 32, "2" * 32, "3" * 32)
        pawn = f"Player_FP_C {area}.Observitory_P:PersistentLevel.Player_FP_C_1"
        room = "/CommunityMaps/Outbuilding.Outbuilding:PersistentLevel."
        radio = f"Prop_Radio01_C {room}Radio_1"
        lamp = f"Prop_Lantern_01_C {room}Lamp_1"
        on = {"powered": True, "media": "Current Song.wav", switches.OBSERVED: 12}
        broken = {"powered": False, "lamp": "broken", switches.OBSERVED: 13}
        frame = {"map": area, "epoch": epoch, "switches": {radio: on, lamp: broken}}
        view = switches.GuestView()
        sent = gameplay_snapshot.HostSnapshots()
        received = gameplay_snapshot.ClientSnapshots()

        def receive(payload):
            wire = sent.encode("guest", "character", received.base or "",
                               {"zone": area, "zone_epoch": epoch, "gameplay": payload},
                               row_updates=True, field_updates=gameplay_snapshot.COMPACT_DELTA_LEVEL)
            displayed = received.read(wire)
            view.reconcile(displayed, area, epoch)
            return displayed

        receive({switches.KEY: frame})

        # Native retires local presentation while the room is hidden. The
        # newest bounded host snapshot can omit these devices altogether.
        game = {"map": area, "state": "connected", "pawns": {"local": {"name": pawn}}, "sequence": 16,
                "save_scope": save, runtime.NATIVE_RESIDENT_GUEST_STATUS: True}
        reply = {**game, doors.LOCAL_SCOPE: pawn, switches.KEY: {radio: on, lamp: broken}}
        client = SimpleNamespace(last_game=game, stock_interaction_scope=lambda: (session, epoch, area, pawn),
                                 bridge=SimpleNamespace(command=AsyncMock(return_value=reply)))
        gameplay = receive({})
        projected = await view.project_resident(client, gameplay.get(switches.KEY))
        self.assertEqual(projected[switches.KEY], {radio: on, lamp: broken})
        self.assertIsNone(received.read_only_section(switches.KEY))
        self.assertEqual(set(client.bridge.command.await_args.args[4:]),
                         {f"{radio}|1|media=Current Song.wav|12", f"{lamp}|0|broken|13"})

        # The next real observation supersedes the previous media and the
        # lamp's exact retirement must survive omission of the retirement row.
        off = {"powered": False, switches.OBSERVED: 16}
        newer = {**frame, "switches": {radio: off}, "retired": {lamp: 15}}
        displayed = receive({switches.KEY: newer})
        self.assertEqual(displayed[switches.KEY]["switches"], {radio: off})
        gameplay = receive({})
        self.assertEqual(gameplay[switches.KEY]["switches"], {radio: off})
        self.assertEqual(newer["switches"], {radio: off})
        gameplay = {}
        view.reconcile(gameplay, area, "4" * 32)
        self.assertEqual(gameplay, {})

    async def test_resident_power_projection_skips_the_legacy_projection(self):
        game = {"state": "connected", "native_resident_guest_status": True}
        frame = {"map": "/CommunityMaps/Shelter", "switches": {}}
        projected = {**game, switches.KEY: {}}
        projection = AsyncMock(return_value=projected)
        client = SimpleNamespace(
            last_game=game, stock_interaction_scope=lambda: ("session", "visit", frame["map"], "pawn"),
            next_resident_door_projection=0, next_resident_switch_projection=0, next_projection=0,
            project_resident_stock_doors=AsyncMock(), resident_world_view_job=None,
            poll_resident_world_view=AsyncMock(),
            crate_unlock_view=service.native_loot.CrateUnlockView(),
            gameplay_snapshots=gameplay_snapshot.ClientSnapshots(),
            placed_pickup_frame=lambda: service.Client.placed_pickup_frame(client),
            authored_quest_frame=lambda: service.Client.authored_quest_frame(client),
            gameplay={switches.KEY: frame}, stock_switch_view=SimpleNamespace(project_resident=projection),
            stock_explosion_playback=service.native_anomaly_effects.ResidentStockExplosionPlayback(),
            bridge=SimpleNamespace(local_bridge=object()), control=SimpleNamespace(event=Mock()),
            needs_travel=False, server_transitioning=False, viewer_role="guest", gameplay_seen=float("-inf"),
        )
        with patch.object(service, "project_players", new_callable=AsyncMock) as legacy:
            await service.Client.project_gameplay(client)
        projection.assert_awaited_once_with(client, frame)
        client.poll_resident_world_view.assert_awaited_once_with(None)
        self.assertIs(client.last_game, projected)
        legacy.assert_not_awaited()
        client.control.event.assert_not_called()

    def test_candle_variants_share_the_stock_switch_protocol(self):
        area = "/Game/Classes/Maps/Maps_Dungeons/Tut_Dock_P"
        for suffix in ("01", "02", "03"):
            kind = f"Prop_Candle_{suffix}_C"
            actor = f"{kind} {area}.Tut_Dock_P:PersistentLevel.{kind}_7"
            self.assertEqual(switches.target_actor(switches.TARGET + actor), actor)
            self.assertEqual(switches.parse([switches.TAG, area, actor, "0", "0", "0", "0", "-", "-"],
                                           "hosting", area)["powered"], False)
            with self.assertRaises(ValueError):
                switches.parse([switches.TAG, area, actor, "1", "0", "0", "0", "-", "-"], "hosting", "/wrong-map")

    def test_oil_lamps_use_placed_switch_state_and_accept_guest_ignition(self):
        area = "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P"
        prefix = area + ".CrossRoads_P:PersistentLevel."
        actor = "Prop_Lantern_01_C " + prefix + "Prop_Lantern_01_C_3"
        self.assertEqual(switches.input_target(switches.IGNITION_TARGET + actor), (switches.IGNITE, actor))
        self.assertEqual(switches.input_target(switches.TARGET + actor), (switches.ACTION, actor))
        self.assertTrue(switches.parse([switches.TAG, area, actor, "1", "0", "0", "0", "-", "-"],
                                       "connected", area)["powered"])
        self.assertIsNone(switches.input_target(switches.IGNITION_TARGET + "../Prop_Candle_01_C_1"))

    async def test_late_join_projects_removed_derived_lamp_on_a_mounted_map(self):
        area = "/CommunityMaps/Shelter/Shelter"
        actor = f"Red-Lamp_C {area}.Shelter:PersistentLevel.Red-Lamp_C_1"
        fields = [switches.TAG, area, actor, "0", "0", "0", "0", "-", "-"]
        intact = switches.parse([*fields, "intact"], "connected", area)
        removed = switches.parse([*fields, "removed"], "hosting", area)
        epoch = "e" * 32
        game = {"map": area, "state": "connected", switches.KEY: {actor: intact}}
        updated = {**game, switches.KEY: {actor: removed}}
        bridge = SimpleNamespace(command=AsyncMock(return_value=updated))
        frame = {"map": area, "epoch": epoch, "switches": {actor: removed}}
        self.assertIs(await switches.project(bridge, game, frame, "f" * 32), game)
        bridge.command.assert_not_awaited()
        self.assertIs(await switches.project(bridge, game, frame, epoch), updated)
        bridge.command.assert_awaited_once_with(switches.PROJECT, actor, area, "0", "0.0", "0.0", "0.0", "removed", timeout=2)

    async def test_ignition_is_qualified_by_the_host_lamp_state(self):
        area = "/CommunityMaps/Shelter"
        actor = f"CustomFixture_C {area}.Shelter:PersistentLevel.CustomFixture_C_1"
        epoch, nonce = "e" * 32, "a" * 32
        game = {"map": area, "state": "hosting", switches.KEY: {actor: {"powered": False}}}
        host = SimpleNamespace(zone_epoch=epoch, last_game=game, native_recipients=lambda: {"guest": {
            "connected": True, "pawn": "qualified guest"}}, transitioning=False, stopping=False,
            native_checkpoint_unsafe=False, party={"players": {"guest": {"downed": False}}, "wipe": None,
                                                   "pending_spawns": {}, "receipts": {}})
        reply = dict(game, ack={"message": "stock switch interaction dispatched"},
                     **{switches.KEY: {actor: {"powered": True, "lamp": "intact"}}})
        bridge = SimpleNamespace(command=AsyncMock(return_value=reply))
        with self.assertRaisesRegex(switches.party.RuleError, "stock_switch_scope_unavailable"):
            await switches.interact(host, bridge, "guest", epoch + "@" + actor, nonce, switches.IGNITE)
        bridge.command.assert_not_awaited()
        game[switches.KEY][actor]["lamp"] = "intact"
        result = await switches.interact(host, bridge, "guest", epoch + "@" + actor, nonce, switches.IGNITE)
        bridge.command.assert_awaited_once_with(switches.IGNITE, actor, "qualified guest", timeout=3)
        self.assertTrue(result["native_stock_switch_interaction"]["powered"])

    async def test_projection_routes_live_streamed_actors_and_skips_a_hidden_level(self):
        area = "/Game/Classes/Maps/Maps_OverWorld/Observitory_P"
        epoch = "e" * 32
        prefix = "/CommunityMaps/LoadedHarbor.Harbor:PersistentLevel."
        actor = "LightSwitch_BP_C " + prefix + "LightSwitch_BP_C_1"
        hidden = actor[:-1] + "2"
        inactive = actor[:-1] + "3"
        bulb = "WallLamp_01_C " + prefix + "WallLamp_01_C_1"
        fields = [switches.TAG, area, actor, "1", "0", "0", "0", "-", bulb + "|1|1"]
        on = switches.parse(fields, "hosting", area)
        off = dict(on, powered=False, lights={bulb: [False, False]})
        game = {"state": "connected", "map": area, switches.KEY: {hidden: off, actor: off}}
        updated = {**game, switches.KEY: {hidden: off, actor: on}}
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[RuntimeError("stock_switch_unavailable"), updated]))
        frame = {"map": area, "epoch": epoch, "switches": {hidden: on, inactive: on, actor: on}}
        self.assertIs(await switches.project(bridge, game, frame, "f" * 32), game)
        self.assertIs(await switches.project(bridge, game, frame, epoch), updated)
        self.assertEqual([call.args[1] for call in bridge.command.await_args_list], [hidden, actor])
        self.assertEqual(bridge.command.await_args.args[-1], bulb + "|1|1")

    async def test_reply_applies_exact_switch_before_another_world_snapshot(self):
        area = "/Game/Classes/Maps/Maps_Dungeons/Tut_Dock_P"
        epoch = "e" * 32
        prefix = area + ".Tut_Dock_P:PersistentLevel."
        radio = "Prop_Radio01_C " + prefix + "Prop_Radio01_C_3"
        wall = "LightSwitch_02_BP_C " + prefix + "LightSwitch_02_BP_C_1"
        off = {"powered": False, "angles": [0, 0, 0], "lights": {}}
        on = dict(off, powered=True)
        cached = {"map": area, "epoch": epoch, "switches": {radio: off, wall: off}}
        response = dict(cached, switches={radio: on})
        initial = {"map": area, "state": "connected", switches.KEY: cached["switches"]}
        updated = dict(initial, **{switches.KEY: {radio: on, wall: off}})
        client = SimpleNamespace(
            zone_epoch=epoch, last_game=initial, gameplay={switches.KEY: cached},
            needs_travel=False, server_transitioning=False, stock_switch_view=switches.GuestView(),
            bridge=SimpleNamespace(command=AsyncMock(return_value=updated)),
        )

        await switches.apply_interaction(client, dict(response, epoch="f" * 32), radio)
        await switches.apply_interaction(client, response, wall)
        client.bridge.command.assert_not_awaited()

        await switches.apply_interaction(client, response, radio)
        client.bridge.command.assert_awaited_once_with(
            switches.TAG + "-project", radio, area, "1", "0", "0", "0", timeout=2,
        )
        self.assertEqual(client.gameplay[switches.KEY]["switches"], {radio: on, wall: off})
        self.assertIs(client.last_game, updated)

        client.last_game = initial
        newer = dict(updated, sequence=17)

        async def delayed_projection(*_args, **_kwargs):
            client.last_game = newer
            return updated

        client.bridge.command.side_effect = delayed_projection
        await switches.apply_interaction(client, response, radio)
        self.assertIs(client.last_game, newer)

    def test_switch_receipt_retires_on_newer_readback_or_confirmed_absence(self):
        area = "/CommunityMaps/Shelter"
        prefix = area + ".Shelter:PersistentLevel."
        actor = "Prop_Radio01_C " + prefix + "Radio_1"
        lamp = "Prop_Lantern_C " + prefix + "Lamp_1"
        epoch = "e" * 32
        off = {"powered": False, switches.OBSERVED: 2}
        on = {"powered": True, switches.OBSERVED: 4}
        scope = {"map": area, "epoch": epoch}
        receipt = {**scope, "switches": {actor: on}}
        view = switches.GuestView()
        gameplay = {}
        self.assertEqual(view.accept(gameplay, receipt, area, epoch, actor), receipt)
        self.assertEqual(gameplay[switches.KEY]["switches"], {actor: on})

        stale = {**scope, "sequence": 8, "switches": {actor: off, lamp: dict(on, observed_at=8)}}
        gameplay = {switches.KEY: stale}
        view.reconcile(gameplay, area, epoch)
        self.assertEqual(gameplay[switches.KEY]["switches"], {**stale["switches"], actor: on})
        self.assertEqual(stale["switches"][actor], off)

        newer = {**scope, "sequence": 10, "switches": {actor: dict(off, observed_at=10)}}
        gameplay = {switches.KEY: newer}
        view.reconcile(gameplay, area, epoch)
        self.assertFalse(view.receipts)
        self.assertEqual(view.accept(gameplay, receipt, area, epoch, actor)["switches"], newer["switches"])
        self.assertEqual(gameplay[switches.KEY], newer)

        on_again = {**scope, "switches": {actor: dict(on, observed_at=11)}}
        self.assertEqual(view.accept(gameplay, on_again, area, epoch, actor), on_again)
        absent = {**scope, "sequence": 12, "switches": {}}
        gameplay = {switches.KEY: absent}
        view.reconcile(gameplay, area, epoch)
        self.assertFalse(view.receipts)
        self.assertIsNone(view.accept(gameplay, on_again, area, epoch, actor))
        self.assertEqual(gameplay[switches.KEY], absent)

    async def test_compact_switch_reply_merges_only_the_verified_actor(self):
        area = "/Game/Classes/Maps/Maps_Dungeons/Tut_Dock_P"
        radio = f"Prop_Radio01_C {area}.Tut_Dock_P:PersistentLevel.Prop_Radio01_C_3"
        other = radio[:-1] + "4"
        nonce, epoch, pawn = "a" * 32, "e" * 32, "guest pawn"
        fields = (nonce, switches.PROJECT, radio, area, "1", "0", "0", "0")
        raw = (
            f"native-stock-interaction-reply\t1\t{nonce}\tconnected\t{area}\t12\t{pawn}\taccepted\t"
            f"stock switch state projected\n{switches.TAG}\t{area}\t{radio}\t1\t0\t0\t0\t-\t-\n"
        )
        reply = runtime.Bridge._local_stock_interaction_reply(raw, fields)
        on = reply[switches.KEY][radio]
        off = dict(on, powered=False)
        game = {"state": "connected", "map": area, "sequence": 12, "pawns": {"local": {"name": pawn}},
                switches.KEY: {radio: off, other: off}, "native_loot_crates": {"crate": {}}}
        frame = {"map": area, "epoch": epoch, "switches": {radio: on}}
        bridge = SimpleNamespace(command=AsyncMock(return_value=reply))
        observed = await switches.project(bridge, game, frame, epoch)
        self.assertEqual(observed[switches.KEY], {radio: on, other: off})
        self.assertEqual(observed["native_loot_crates"], game["native_loot_crates"])
        stale = {**game, "sequence": 13}
        self.assertIs(await switches.project(bridge, stale, frame, epoch), stale)
        with self.assertRaises(RuntimeError):
            runtime.Bridge._local_stock_interaction_reply(raw.replace(f"{area}\t{radio}\t1", f"{area}\t{other}\t1"), fields)

    def test_compact_switch_reply_uses_visit_map_for_a_streamed_actor(self):
        area = "/Game/Classes/Maps/Maps_OverWorld/Observitory_P"
        sublevel = "/Game/Classes/Maps/Maps_Dungeons/CoopSwitchSublevel"
        switch = f"CircutBox_BP_C {sublevel}.Tut_Dock_P:PersistentLevel.CircutBox_BP_C_1"
        nonce = "a" * 32
        raw = (
            f"native-stock-interaction-reply\t1\t{nonce}\thosting\t{area}\t12\thost pawn\taccepted\t"
            f"stock switch interaction dispatched\n{switches.TAG}\t{area}\t{switch}\t1\t0\t0\t0\t-\t-\n"
        )
        fields = (nonce, switches.ACTION, switch, "guest pawn")
        reply = runtime.Bridge._local_stock_interaction_reply(raw, fields)
        self.assertEqual(reply["map"], area)
        self.assertTrue(reply[switches.KEY][switch]["powered"])

        projected = raw.replace("hosting", "connected").replace("interaction dispatched", "state projected")
        projection = (nonce, switches.PROJECT, switch, area, "1", "0", "0", "0")
        reply = runtime.Bridge._local_stock_interaction_reply(projected, projection)
        self.assertTrue(reply[switches.KEY][switch]["powered"])
        with self.assertRaises(RuntimeError):
            runtime.Bridge._local_stock_interaction_reply(projected, (*projection[:3], sublevel, *projection[4:]))

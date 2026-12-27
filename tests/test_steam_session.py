import asyncio
from contextlib import AsyncExitStack, asynccontextmanager
import ctypes
from dataclasses import replace
from hashlib import sha256
from pathlib import Path
import struct
import tempfile
import threading
import time
from types import SimpleNamespace
import unittest
from unittest.mock import AsyncMock, Mock, call, patch
import zlib

from tools.silverfish import (
    direct_ip, embedded_startup, interaction_timing, link, local_bridge, native_session_exit, native_title_entry, runtime,
    service, steam_browser, steam_network_report, steam_session, steam_transport, steamworks,
)
from tools.silverfish.campaign import CampaignStore
from tools.silverfish.control import Control, status as control_status
from tools.silverfish.multi_host import MultiHost
from tools.silverfish.native_title_forms import Action, GuestCreatorStatus, NativeTitleForms
from tools.silverfish.steam_transport import (
    SteamBuildMismatch, SteamLobbyChanged, SteamTransport, SteamTransportError, _BUILD_KEY, _CALLBACK_CREATED, _CALLBACK_ENTER,
    _CALLBACK_FRIEND_JOIN, _CALLBACK_INVITE, _CALLBACK_MATCH_LIST, _HEADER, _HOST_NAME, _MAGIC, _METADATA_KEY, _PUBLIC_KEY,
)
from tools.silverfish.title_handoff import Claim, DESCRIPTOR_FILE, REQUEST_FILE
from tools.silverfish.title_form_model import GuestCharacter
from tools.silverfish.title_join_forms import JoinForms
from tools.silverfish.title_join_settings import NativeJoinCatalog, TitleJoinSettings, _DraftError
from tools.silverfish.title_session import STATUS_FILE, SessionPlan, TitleSession
from tools.silverfish.travel import OBSERVATORY
from tools.silverfish.windows_adapters import InterfaceCounters

from tests.test_party_members import connection as native_connection, snapshot as native_census
from tests.test_steam_transport import BUILD, GUEST, HOST, LOBBY, OUTSIDER, VERSION, Inbox, Platform
from tests.test_title_handoff import ready as stock_title


class SteamSessionTests(unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        self.directory = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.platform = Platform()

    def test_oversized_fast_avatar_encoding_fits_both_title_menus(self):
        pixels = bytes(range(256)) * 16
        compress = zlib.compress

        def compressed(data, *, level):
            if level == 1:
                return b"x" * 4351
            return compress(data, level=level)

        with patch.object(steam_session.zlib, "compress", side_effect=compressed):
            encoded = steam_session._avatar_hex(pixels)
        self.assertLessEqual(len(encoded), 8500)
        png = bytes.fromhex(encoded)
        self.assertEqual(png[:8], b"\x89PNG\r\n\x1a\n")
        self.assertEqual(png[37:41], b"IDAT")
        size, = struct.unpack_from("!I", png, 33)
        scanlines = zlib.decompress(png[41:41 + size])
        self.assertEqual(scanlines, b"".join(b"\0" + pixels[i:i + 128] for i in range(0, len(pixels), 128)))

    def test_network_report_groups_stable_samples_and_keeps_travel_traffic_in_totals(self):
        with patch.object(time, "time", return_value=1010), patch.object(time, "monotonic", return_value=10):
            report = steam_network_report._Report()
        frame = {"state": "connected", "link_connected": True, "game": {"map": OBSERVATORY},
                 "generation": "session", "zone_epoch": "visit"}
        first = {"keepalive_probes_acked": 7, "keepalive_rtt_us": 95_000,
                 "game_payload_bytes_delivered": 300, "snapshot_received_bytes": 150, "relay_queue_expired_frames": 3}
        middle = {"keepalive_probes_acked": 8, "keepalive_rtt_us": 42_000,
                  "game_payload_bytes_delivered": 900, "snapshot_received_bytes": 330, "relay_queue_expired_frames": 4}
        last = {"keepalive_probes_acked": 9, "keepalive_rtt_us": 500_000,
                "game_payload_bytes_delivered": 1010, "snapshot_received_bytes": 385, "relay_queue_expired_frames": 4}
        report.sample(10, {**frame, "transport": first}, (10, 100, 5, 500, 3),
                      {"full_receive_batches": 3, "send_rejected_bytes": 0})
        report.sample(11, {**frame, "transport": middle}, (20, 300, 10, 1400, 3),
                      {"full_receive_batches": 7, "send_rejected_bytes": 0})
        report.sample(11.25, {**frame, "zone_epoch": "destination", "transport": last}, (21, 350, 13, 1650, 3),
                      {"full_receive_batches": 7, "send_rejected_bytes": 100})
        result = report.result("guest", VERSION)
        self.assertEqual(result["overall"]["sent_bytes"], 250)
        self.assertEqual(result["overall"]["received_bytes"], 1150)
        self.assertEqual(result["overall"]["mean_receive_bps"], 7360)
        self.assertEqual(result["overall"]["peak_receive_bps"], 7200)
        self.assertEqual(result["overall"]["peak_heartbeat_rtt_us"], 42_000)
        self.assertIsNone(result["overall"]["mean_heartbeat_rtt_us"])
        stable, travel = result["by_map_and_lobby_size"]
        self.assertEqual((stable["map"], stable["lobby_members"], stable["received_bytes"]), (OBSERVATORY, 3, 900))
        self.assertEqual((travel["map"], travel["lobby_members"], travel["received_bytes"]), (None, None, 250))
        self.assertIsNone(travel["peak_receive_bps"])
        self.assertIsNone(travel["peak_heartbeat_rtt_us"])
        self.assertEqual(stable["link_activity"], {"game_payload_bytes_delivered": 600,
                                                   "snapshot_received_bytes": 180, "relay_queue_expired_frames": 1,
                                                   "keepalive_probes_acked": 1})
        self.assertEqual(travel["link_activity"]["snapshot_received_bytes"], 55)
        self.assertEqual(result["overall"]["link_activity"]["game_payload_bytes_delivered"], 710)
        self.assertEqual(stable["steam_activity"], {"full_receive_batches": 4})
        self.assertEqual(travel["steam_activity"], {"send_rejected_bytes": 100})
        self.assertEqual(result["overall"]["steam_activity"], {"full_receive_batches": 4, "send_rejected_bytes": 100})
        peak = {"map": OBSERVATORY, "lobby_members": 3, "seconds": 1,
                "started_unix_ms": 1_010_000, "ended_unix_ms": 1_011_000, "link_activity": stable["link_activity"],
                "steam_activity": stable["steam_activity"], "sent_bytes": 200, "received_bytes": 900,
                "heartbeat_rtt_us": 42_000, "by_peer": {}}
        self.assertEqual(result["overall"]["peak_receive_interval"], peak)
        self.assertEqual(result["overall"]["peak_send_interval"], peak)

    def test_network_report_retains_the_matching_peer_window_even_when_it_is_not_a_peak(self):
        with patch.object(time, "time", return_value=1010), patch.object(time, "monotonic", return_value=10):
            peer = steam_network_report._Report()
        frame = {"state": "connected", "link_connected": True, "game": {"map": OBSERVATORY},
                 "generation": "session", "zone_epoch": "visit"}
        def transport(queued, congested, replaced, expired):
            return {**frame, "transport": {"keepalive_probes_queued": queued, "keepalive_ticks_congested": congested,
                                           "heartbeat_frames_replaced": replaced, "relay_queue_expired_frames": expired}}

        # The first boundary has no transport reading. Later deltas measure
        # scheduling independently of the confirmed heartbeat replies.
        peer.sample(10, frame, (0, 0, 0, 0, 4), {"sdk_receive_bytes": 0},
                    adapter_counters={48192: InterfaceCounters(0, 0, "wifi")})
        peer.sample(11, transport(10, 0, 0, 2), (1, 10, 9, 9_000, 4), {"sdk_receive_bytes": 12_000},
                    adapter_counters={48192: InterfaceCounters(10, 16_000, "wifi")},
                    frame_timing={"frames": 70, "longest": {"interval_us": 48_000}})
        peer.sample(12, transport(30, 0, 1, 5), (2, 32, 12, 10_000, 4), {"sdk_receive_bytes": 14_000},
                    adapter_counters={48192: InterfaceCounters(32, 19_500, "wifi")},
                    frame_timing={"frames": 71, "longest": {"interval_us": 17_000}},
                    heartbeat_window={"replies": 20, "max_rtt_us": 86_000, "replies_over_100_ms": 0},
                    interaction_window={"guest_interaction_replies": 2, "guest_interactions_over_100_ms": 1,
                                        "guest_interaction_round_trip_max_us": 127_000})

        with patch.object(time, "get_clock_info", return_value=SimpleNamespace(implementation="QueryPerformanceCounter()")):
            report = peer.result("guest", VERSION)
        self.assertEqual(report["qpc_unix_offset_ms"], 1_000_000)
        self.assertEqual(report["overall"]["peak_receive_interval"]["ended_unix_ms"], 1_011_000)
        timeline = report["sample_timeline"]
        rows = [dict(zip(timeline["columns"], row, strict=True)) for row in timeline["intervals"]]
        self.assertEqual(timeline["omitted_intervals"], 0)
        self.assertEqual(rows[1]["started_unix_ms"], 1_011_000)
        self.assertEqual(rows[1]["ended_unix_ms"], 1_012_000)
        self.assertEqual(rows[1]["map"], OBSERVATORY)
        self.assertEqual(rows[1]["steam_received_bytes"], 1_000)
        self.assertEqual(rows[1]["sdk_received_bytes"], 2_000)
        self.assertEqual(rows[1]["adapter_peak_received_bytes"], 3_500)
        self.assertEqual(rows[1]["longest_frame_us"], 17_000)
        self.assertEqual(rows[1]["gameplay_heartbeat_max_rtt_us"], 86_000)
        self.assertEqual(rows[1]["gameplay_heartbeat_replies_over_100_ms"], 0)
        self.assertEqual(rows[1]["keepalive_probes_queued"], 20)
        self.assertEqual(rows[1]["keepalive_ticks_congested"], 0)
        self.assertEqual(rows[1]["heartbeat_frames_replaced"], 1)
        self.assertEqual(rows[1]["relay_queue_expired_frames"], 3)
        self.assertIsNone(rows[0]["keepalive_probes_queued"])
        self.assertIsNone(rows[0]["gameplay_heartbeat_replies_over_100_ms"])
        self.assertEqual(rows[1]["guest_interaction_replies"], 2)
        self.assertEqual(rows[1]["guest_interactions_over_100_ms"], 1)
        self.assertEqual(rows[1]["guest_interaction_round_trip_max_us"], 127_000)
        self.assertIsNone(rows[0]["guest_interaction_round_trip_max_us"])
        self.assertIsNone(rows[1]["host_interaction_queue_max_us"])
        self.assertIsNone(rows[1]["quic_received_bytes"])
        self.assertIsNone(rows[0]["gameplay_heartbeat_max_rtt_us"])

    def test_network_report_bounds_the_timeline_without_losing_earlier_totals_or_peaks(self):
        with patch.object(steam_network_report, "MAX_TIMELINE_INTERVALS", 2):
            report = steam_network_report._Report()
        frame = {"state": "hosting", "link_connected": True, "game": {"map": OBSERVATORY},
                 "generation": "session", "zone_epoch": "visit",
                 "transport": {"quic_payload_bytes_received": 0}}
        report.sample(10, frame, (0, 0, 0, 0, 2), {})
        report.sample(11, frame, (0, 0, 20, 2000, 2), {})
        report.sample(12, {**frame, "zone_epoch": "transition"}, (0, 0, 30, 3000, 2), {})
        report.sample(13, {**frame, "zone_epoch": "transition"}, (0, 0, 35, 3500, 2), {})
        result = report.result("host", VERSION)
        self.assertEqual(result["overall"]["received_bytes"], 3500)
        self.assertEqual(result["overall"]["peak_receive_bps"], 16_000)
        timeline = result["sample_timeline"]
        rows = [dict(zip(timeline["columns"], row, strict=True)) for row in timeline["intervals"]]
        self.assertEqual(timeline["omitted_intervals"], 1)
        self.assertEqual(len(rows), 2)
        self.assertIsNone(rows[0]["map"])
        self.assertIsNone(rows[0]["lobby_members"])
        self.assertEqual(rows[1]["map"], OBSERVATORY)
        self.assertEqual(rows[1]["quic_received_bytes"], 0)
        self.assertIsNone(rows[1]["sdk_received_bytes"])
        self.assertIsNone(rows[1]["adapter_peak_received_bytes"])

    def test_network_report_measures_steam_receive_queue_per_map(self):
        report = steam_network_report._Report()
        frame = {"state": "connected", "link_connected": True, "game": {"map": OBSERVATORY},
                 "generation": "session", "zone_epoch": "visit"}
        report.sample(10, frame, (0, 0, 0, 0, 2), {
            "sdk_receive_queue_samples": 0, "sdk_receive_queue_total_us": 0, "sdk_receive_queue_over_5ms": 0,
        })
        report.sample(11, frame, (0, 0, 2, 90, 2), {
            "sdk_receive_queue_samples": 2, "sdk_receive_queue_total_us": 9800, "sdk_receive_queue_over_5ms": 1,
        })
        report.sample(12, frame, (0, 0, 2, 90, 2), None)
        report.sample(13, frame, (0, 0, 2, 90, 2), {"sdk_receive_queue_samples": 7})
        report.sample(14, frame, (0, 0, 2, 90, 2), {"sdk_receive_queue_samples": 2})
        result = report.result("guest", VERSION)
        self.assertEqual(result["overall"]["mean_steam_receive_queue_us"], 4900)
        self.assertEqual(result["by_map_and_lobby_size"][0]["mean_steam_receive_queue_us"], 4900)
        self.assertEqual(result["overall"]["peak_receive_interval"]["steam_activity"]["sdk_receive_queue_over_5ms"], 1)
        timeline = result["sample_timeline"]
        index = timeline["columns"].index("sdk_receive_queue_samples")
        self.assertEqual([row[index] for row in timeline["intervals"]], [2, None, None, None])

    def test_network_report_keeps_the_sdk_receive_peak_with_its_accepted_traffic(self):
        report = steam_network_report._Report()
        frame = {"state": "hosting", "link_connected": True, "game": {"map": OBSERVATORY},
                 "generation": "session", "zone_epoch": "visit"}
        filters = {"sdk_receive_filtered_bytes": 0, "receive_filtered_lobby_bytes": 0,
                   "receive_filtered_peer_bytes": 0}
        phase_fields = ("relay_lobby_work_ns", "relay_receive_work_ns", "relay_forward_work_ns", "relay_turns_over_5ms")
        initial_phases = dict.fromkeys(phase_fields, 0)
        peak_phases = dict(zip(phase_fields, (7_000_000, 12_000_000, 3_000_000, 1), strict=True))
        report.sample(10, frame, (0, 0, 0, 0, 4),
                      {**filters, **initial_phases, "sdk_receive_messages": 0, "sdk_receive_bytes": 0, "sdk_receive_polls": 0,
                       "sdk_receive_empty_polls": 0, "sdk_receive_poll_elapsed_ns": 0})
        report.sample(11, frame, (0, 0, 80, 85_000, 4),
                      {**filters, **initial_phases, "sdk_receive_messages": 85, "sdk_receive_bytes": 90_000, "sdk_receive_polls": 500,
                       "sdk_receive_filtered_bytes": 5_000,
                       "sdk_receive_empty_polls": 450, "sdk_receive_poll_elapsed_ns": 5_000_000})
        report.sample(12, frame, (0, 0, 140, 125_000, 4),
                      {**peak_phases, "sdk_receive_messages": 1_085, "sdk_receive_bytes": 1_090_000, "sdk_receive_polls": 960,
                       "sdk_receive_filtered_bytes": 25_000, "receive_filtered_lobby_bytes": 900_000,
                       "receive_filtered_peer_bytes": 40_000,
                       "sdk_receive_empty_polls": 750, "sdk_receive_poll_elapsed_ns": 15_000_000})
        result = report.result("host", VERSION)
        totals = result["overall"]
        self.assertEqual(totals["peak_receive_bps"], 680_000)
        self.assertEqual(totals["peak_sdk_receive_bps"], 8_000_000)
        timeline = result["sample_timeline"]
        first, second = [dict(zip(timeline["columns"], row, strict=True)) for row in timeline["intervals"]]
        fields = ("sdk_received_bytes", "steam_received_bytes", "sdk_receive_filtered_bytes",
                  "receive_filtered_lobby_bytes", "receive_filtered_peer_bytes", "receive_unforwarded_bytes")
        self.assertEqual(tuple(first[field] for field in fields), (90_000, 85_000, 5_000, 0, 0, None))
        self.assertEqual(tuple(second[field] for field in fields), (1_000_000, 40_000, 20_000, 900_000, 40_000, None))
        self.assertEqual(tuple(first[field] for field in phase_fields), (0, 0, 0, 0))
        self.assertEqual({field: second[field] for field in phase_fields}, peak_phases)
        sdk_peak = totals["peak_sdk_receive_interval"]
        self.assertEqual((sdk_peak["map"], sdk_peak["lobby_members"], sdk_peak["received_bytes"]),
                         (OBSERVATORY, 4, 40_000))
        self.assertEqual(sdk_peak["steam_activity"],
                         {**peak_phases, "sdk_receive_messages": 1_000, "sdk_receive_bytes": 1_000_000,
                          "sdk_receive_filtered_bytes": 20_000, "receive_filtered_lobby_bytes": 900_000,
                          "receive_filtered_peer_bytes": 40_000,
                          "sdk_receive_polls": 460, "sdk_receive_empty_polls": 300,
                          "sdk_receive_poll_elapsed_ns": 10_000_000})
        self.assertEqual(totals["steam_activity"]["sdk_receive_bytes"], 1_090_000)

    def test_network_report_aligns_adapter_peak_with_steam_and_frame_samples(self):
        report = steam_network_report._Report()
        frame = {"state": "hosting", "link_connected": True, "game": {"map": OBSERVATORY},
                 "generation": "session", "zone_epoch": "visit"}
        report.sample(10, frame, (0, 0, 0, 0, 4), {"sdk_receive_bytes": 0},
                      adapter_counters={48192: InterfaceCounters(1000, 10_000, "wifi"),
                                        67429: InterfaceCounters(7000, 20_000, "ethernet"),
                                        84620: InterfaceCounters(2, 2, "wifi")})
        report.sample(11, frame, (0, 0, 80, 85_000, 4), {"sdk_receive_bytes": 90_000},
                      adapter_counters={48192: InterfaceCounters(4000, 60_000, "wifi"),
                                        67429: InterfaceCounters(7100, 28_000, "ethernet"),
                                        84620: InterfaceCounters(7, 7, "wifi")})
        report.sample(12, frame, (0, 0, 140, 125_000, 4), {"sdk_receive_bytes": 140_000},
                      adapter_counters={48192: InterfaceCounters(9000, 1_060_000, "wifi"),
                                        67429: InterfaceCounters(100, 110, "ethernet"),
                                        30538: InterfaceCounters(200, 5_000_000, "ethernet")},
                      frame_timing={"frames": 70, "longest": {"interval_us": 25_000}})
        result = report.result("host", VERSION)
        totals = result["overall"]
        self.assertEqual(totals["peak_receive_bps"], 680_000)
        self.assertEqual(totals["peak_adapter_receive_bps"], 8_000_000)
        window = totals["peak_adapter_receive_interval"]
        self.assertEqual(window["adapter_activity"], {
            "sampled_interfaces": 1, "received_bytes": 1_000_000, "sent_bytes": 5000,
            "busiest_receive_bytes": 1_000_000, "busiest_receive_by_type": {"wifi": 1_000_000},
        })
        self.assertEqual(window["received_bytes"], 40_000)
        self.assertEqual(window["steam_activity"]["sdk_receive_bytes"], 50_000)
        self.assertEqual(window["frame_timing"]["longest"]["interval_us"], 25_000)
        self.assertEqual(totals["peak_receive_interval"]["adapter_activity"]["sampled_interfaces"], 3)
        self.assertEqual(totals["peak_adapter_receive_interval"], totals["slowest_frame_interval"])
        timeline = result["sample_timeline"]
        first, second = [dict(zip(timeline["columns"], values, strict=True)) for values in timeline["intervals"]]
        self.assertEqual(first["adapter_wifi_peak_received_bytes"], 50_000)
        self.assertEqual(first["adapter_ethernet_peak_received_bytes"], 8_000)
        self.assertEqual(second["adapter_wifi_peak_received_bytes"], 1_000_000)
        self.assertIsNone(second["adapter_ethernet_peak_received_bytes"])

    def test_missing_adapter_read_does_not_bridge_a_gap_or_drop_the_steam_report(self):
        report = steam_network_report._Report()
        frame = {"state": "connected", "link_connected": True, "game": {"map": OBSERVATORY},
                 "generation": "session", "zone_epoch": "visit"}
        report.sample(10, frame, (0, 0, 0, 0, 2), {}, adapter_counters={1: InterfaceCounters(100, 100)})
        report.sample(11, frame, (0, 0, 1, 300, 2), {})
        report.sample(12, frame, (0, 0, 2, 600, 2), {}, adapter_counters={1: InterfaceCounters(100, 2_000_000)})
        overall = report.result("guest", VERSION)["overall"]
        self.assertNotIn("peak_adapter_receive_interval", overall)
        self.assertEqual(overall["received_bytes"], 600)
        report.sample(13, frame, (0, 0, 3, 900, 2), {}, adapter_counters={1: InterfaceCounters(100, 2_000_100)})
        self.assertEqual(report.result("guest", VERSION)["overall"]["peak_adapter_receive_bps"], 800)

    def test_network_report_keeps_heartbeat_timer_and_snapshot_deltas(self):
        report = steam_network_report._Report()
        frame = {"state": "connected", "link_connected": True, "game": {"map": OBSERVATORY},
                 "generation": "session", "zone_epoch": "visit"}
        totals = {"keepalive_probes_acked": 3, "keepalive_rtt_total_us": 198_000,
                  "keepalive_rtt_over_100ms": 1, "quic_timer_callbacks": 30,
                  "quic_timer_late_over_20ms": 2, "quic_timer_late_over_100ms": 1,
                  "game_packets_compressed": 6, "game_fragments_saved_by_compression": 9,
                  "snapshot_responses_encoded": 9, "snapshot_delta_responses": 7,
                  "snapshot_responses_oversized": 1}
        report.sample(1, {**frame, "transport": dict.fromkeys(totals, 0)}, (0, 0, 0, 0, 2), {})
        report.sample(2, {**frame, "transport": {**totals, "keepalive_rtt_us": 25_000}},
                      (5, 1000, 3, 600, 2), {}, snapshot_window={"host_hint": 9, "periodic": 2})
        result = report.result("guest", VERSION)
        observed = result["by_map_and_lobby_size"][0]
        self.assertEqual(observed["link_activity"], totals)
        self.assertEqual(observed["mean_heartbeat_rtt_us"], 66_000)
        self.assertEqual(observed["peak_receive_interval"]["link_activity"], totals)
        self.assertEqual(observed["snapshot_triggers"], {"host_hint": 9, "periodic": 2})
        self.assertEqual(observed["peak_receive_interval"]["snapshot_triggers"], observed["snapshot_triggers"])
        timeline = result["sample_timeline"]
        row = dict(zip(timeline["columns"], timeline["intervals"][0], strict=True))
        self.assertEqual([row[f"snapshot_started_{key}"] for key in ("host_hint", "periodic", "local_update")],
                         [9, 2, 0])

    def test_network_report_keeps_slow_heartbeat_even_after_a_newer_ack(self):
        report = steam_network_report._Report()
        frame = {"state": "connected", "link_connected": True, "game": {"map": OBSERVATORY},
                 "generation": "session", "zone_epoch": "visit"}
        stats = SimpleNamespace(keepalive_probes_acked=0, keepalive_rtt_total_us=0, keepalive_rtt_over_100ms=0)
        protocol = SimpleNamespace(game_access=True, _heartbeat_timing=None, _stats=stats, _keepalive_latest_ack=0,
                                   _keepalive_probes={1: 245_000_000, 2: 380_000_000, 3: 200_000_000},
                                   keepalive_rtt_us=-1)
        report.sample(10, {**frame, "transport": vars(stats).copy()}, (0, 0, 0, 0, 2), {})
        with interaction_timing.capture() as capture, patch.object(link, "perf_counter_ns", return_value=400_000_000):
            link._ClientProtocol._acknowledge_keepalive(protocol, 2)
            link._ClientProtocol._acknowledge_keepalive(protocol, 1)
            link._ClientProtocol._acknowledge_keepalive(protocol, 1)
            sampled = {**vars(stats), "keepalive_rtt_us": protocol.keepalive_rtt_us}
            report.sample(11, {**frame, "transport": sampled}, (0, 0, 2, 210, 2), {},
                          heartbeat_window=capture.take_heartbeat_window())
            protocol.game_access = False
            link._ClientProtocol._acknowledge_keepalive(protocol, 3)
            self.assertEqual(capture.take_heartbeat_window(), {})
            protocol.game_access = True
            protocol._keepalive_probes[4] = 210_000_000
            link._ClientProtocol._acknowledge_keepalive(protocol, 4)
            report.sample(12, {**frame, "zone_epoch": "new-visit"}, (0, 0, 3, 330, 2), {},
                          heartbeat_window=capture.take_heartbeat_window())

        result = report.result("guest", VERSION)
        totals = result["overall"]
        self.assertEqual(totals["peak_heartbeat_rtt_us"], 20_000)
        self.assertEqual(totals["gameplay_heartbeat"], {"replies": 3, "replies_over_100_ms": 2, "max_rtt_us": 190_000})
        stable, travel = result["by_map_and_lobby_size"]
        self.assertEqual(stable["gameplay_heartbeat"], {"replies": 2, "replies_over_100_ms": 1, "max_rtt_us": 155_000})
        peak = stable["slowest_gameplay_heartbeat_interval"]
        self.assertEqual((peak["map"], peak["lobby_members"], peak["received_bytes"]), (OBSERVATORY, 2, 210))
        crossing = totals["slowest_gameplay_heartbeat_interval"]
        self.assertEqual(crossing, travel["slowest_gameplay_heartbeat_interval"])
        self.assertEqual((crossing["map"], crossing["received_bytes"]), (None, 120))

    def test_frame_reader_prefers_dispatch_work_and_keeps_legacy_samples_readable(self):
        for version, layout in ((4, local_bridge._FrameTimingSampleV4), (3, local_bridge._FrameTimingSampleV3)):
            with self.subTest(version=version):
                def read(output, size):
                    self.assertEqual(size, ctypes.sizeof(layout))
                    sample = ctypes.cast(output, ctypes.POINTER(layout)).contents
                    sample.histogram.timing.frames = 1
                    sample.histogram.timing.longest_us = 50_080
                    sample.longest_frame_work[2].calls = 1
                    sample.longest_frame_work[2].micros = 36
                    if version == 4:
                        sample.total_work[3].calls = 1
                        sample.total_work[3].micros = 31_000
                        sample.longest_frame_work[3] = sample.total_work[3]
                    return 1

                capture = Mock(return_value=1)
                selected = Mock(side_effect=read)
                library = SimpleNamespace(SilverfishSteamFrameCaptureV1=capture,
                                          SilverfishSteamFrameSampleV3=Mock(side_effect=read))
                setattr(library, f"SilverfishSteamFrameSampleV{version}", selected)
                with patch.object(local_bridge, "_loaded_bridge_library", return_value=library):
                    reader = local_bridge.SteamFrameTiming.start(Path("fixture.dll"))
                sample = reader.take()
                self.assertEqual(sample["longest"]["party_hud_us"], 36)
                if version == 4:
                    self.assertEqual(sample["bridge_command_total_us"], 31_000)
                    self.assertEqual(sample["longest"]["bridge_command_us"], 31_000)
                    self.assertEqual(sample["longest"]["placed_respawn_probe_us"], 0)
                    library.SilverfishSteamFrameSampleV3.assert_not_called()
                else:
                    self.assertNotIn("bridge_command_us", sample["longest"])
                reader.close()
                selected.assert_called_once()
                self.assertEqual(capture.call_args_list, [call(1), call(0)])

    def test_network_report_keeps_the_slowest_frame_interval_with_its_traffic(self):
        report = steam_network_report._Report()
        frame = {"state": "hosting", "link_connected": True, "game": {"map": OBSERVATORY},
                 "generation": "session", "zone_epoch": "visit", "transport": {"snapshot_received_bytes": 0}}
        initial = {"frames": 108, "total_us": 1_010_000, "over_33_ms": 0, "over_50_ms": 0, "missed_frames": 0,
                   "party_hud_calls": 20, "party_hud_total_us": 1_700,
                   "longest": {"interval_us": 19_530, "party_hud_calls": 1, "party_hud_us": 230}}
        hitch = {"frames": 21, "total_us": 252_000, "over_33_ms": 1, "over_50_ms": 1, "missed_frames": 1,
                 "party_hud_calls": 5, "party_hud_total_us": 420,
                 "bridge_command_calls": 2, "bridge_command_total_us": 31_250,
                 "placed_respawn_probe_calls": 1, "placed_respawn_probe_total_us": 29_300,
                 "longest": {"interval_us": 50_080, "dispatch_us": 31_060, "engine_bracket_us": 16_320,
                             "title_hook_us": 1_140, "party_hud_calls": 1, "party_hud_us": 36,
                             "bridge_command_us": 31_000, "placed_respawn_probe_us": 29_300}}
        report.sample(10, frame, (0, 0, 0, 0, 3), {})
        report.sample(11, frame, (10, 300, 10, 1_400, 3), {}, frame_timing=initial)
        report.sample(11.25, {**frame, "transport": {"snapshot_received_bytes": 135}}, (11, 350, 12, 1_600, 3), {},
                      frame_timing=hitch)
        result = report.result("host", VERSION)
        totals = result["overall"]
        self.assertEqual(totals["frame_timing"], {"frames": 129, "total_us": 1_262_000,
                                                  "over_33_ms": 1, "over_50_ms": 1, "missed_frames": 1,
                                                  "party_hud_calls": 25, "party_hud_total_us": 2_120,
                                                  "bridge_command_calls": 2, "bridge_command_total_us": 31_250,
                                                  "placed_respawn_probe_calls": 1, "placed_respawn_probe_total_us": 29_300})
        self.assertEqual(totals["peak_receive_interval"]["frame_timing"], initial)
        slow = totals["slowest_frame_interval"]
        self.assertEqual((slow["map"], slow["lobby_members"], slow["received_bytes"], slow["frame_timing"]),
                         (OBSERVATORY, 3, 200, hitch))
        self.assertEqual(slow["link_activity"]["snapshot_received_bytes"], 135)
        timeline = result["sample_timeline"]
        first, second = (dict(zip(timeline["columns"], row, strict=True)) for row in timeline["intervals"])
        for field in ("dispatch_us", "title_hook_us", "bridge_command_us", "placed_respawn_probe_us"):
            self.assertIsNone(first[field])
            self.assertEqual(second[field], hitch["longest"][field])
        for field in ("bridge_command_total_us", "placed_respawn_probe_total_us"):
            self.assertIsNone(first[field])
            self.assertEqual(second[field], hitch[field])

    def test_network_report_keeps_slowest_wire_replies_with_the_matching_traffic(self):
        with patch.object(steam_network_report, "MAX_TIMELINE_INTERVALS", 1):
            report = steam_network_report._Report()
        frame = {"state": "connected", "link_connected": True, "game": {"map": OBSERVATORY},
                 "generation": "session", "zone_epoch": "visit"}
        queued_small = "queued_unreal_payload_1_to_63_packets"
        queued_large = "queued_unreal_payload_over_1024_packets"
        decoded_large = "decoded_unreal_payload_over_1024_packets"
        report.sample(10, frame, (0, 0, 0, 0, 2), {}, packet_mix={})
        with interaction_timing.capture() as capture:
            capture.guest_wire_request(False, 130, 76, 1024, 0, 240_000_000, True)
            capture.guest_wire_request(False, 130, 36, 1024, 0, 120_000_000, False)
            report.sample(11, frame, (2, 200, 4, 400, 2), {}, packet_mix={queued_small: 4},
                          frame_timing={"frames": 1, "longest": {"interval_us": 57_000}},
                          interaction_window=capture.take_interaction_window())

            capture.guest_wire_request(False, 130, 1_500, 1024, 0, 460_000_000, True)
            capture.guest_wire_request(False, 130, 0, 1024, 0, 1_000_000_000, None)
            report.sample(12, frame, (5, 700, 6, 1_900, 2), {},
                          packet_mix={queued_small: 4, queued_large: 2, decoded_large: 1},
                          interaction_window=capture.take_interaction_window())
            report.sample(13, frame, (5, 700, 6, 1_900, 2), {},
                          packet_mix={queued_small: 4, queued_large: 2, decoded_large: 1})

        result = report.result("guest", VERSION)
        self.assertEqual(result["sample_timeline"]["omitted_intervals"], 2)
        slowest = result["overall"]["slowest_guest_wire_intervals"]
        self.assertEqual(set(slowest), {"small_interaction", "large_reply"})
        small, large = (slowest[key] for key in ("small_interaction", "large_reply"))
        self.assertEqual(small["guest_wire_peaks"]["small_interaction"],
                         {"rtt_us": 240_000, "request_bytes": 130, "reply_bytes": 76, "accepted": True})
        self.assertEqual(small["received_bytes"], 400)
        self.assertEqual(small["frame_timing"]["longest"]["interval_us"], 57_000)
        self.assertEqual(small["quic_packet_mix"], {queued_small: 4})
        self.assertEqual(large["guest_wire_peaks"]["large_reply"],
                         {"rtt_us": 460_000, "request_bytes": 130, "reply_bytes": 1_500, "accepted": True})
        self.assertEqual(large["received_bytes"], 1_500)
        self.assertEqual(large["quic_packet_mix"], {queued_large: 2, decoded_large: 1})
        self.assertEqual(large["started_unix_ms"] - small["started_unix_ms"], 1_000)
        group, = result["by_map_and_lobby_size"]
        self.assertEqual(group["slowest_guest_wire_intervals"], slowest)

    def test_network_timeline_counts_large_unreal_packets_and_preserves_unavailable_samples(self):
        report = steam_network_report._Report()
        frame = {"state": "hosting", "link_connected": True, "game": {"map": OBSERVATORY}}
        queued_small = "queued_unreal_payload_1_to_63_packets"
        queued_large = "queued_unreal_payload_over_1024_packets"
        decoded_small = "decoded_unreal_payload_1_to_63_packets"
        decoded_large = "decoded_unreal_payload_over_1024_packets"
        steam = (0, 0, 0, 0, 2)
        report.sample(20, frame, steam, {}, packet_mix={})
        counts = {queued_small: 10, queued_large: 2, decoded_small: 7, decoded_large: 1}
        report.sample(21, frame, steam, {}, packet_mix=counts)
        report.sample(22, frame, steam, {}, packet_mix=counts)
        report.sample(23, frame, steam, {}, packet_mix=None)
        report.sample(24, frame, steam, {}, packet_mix=counts)

        timeline = report.result("host", VERSION)["sample_timeline"]
        fields = ("queued_unreal_packets", "queued_unreal_packets_over_1024",
                  "decoded_unreal_packets", "decoded_unreal_packets_over_1024")
        rows = [dict(zip(timeline["columns"], row, strict=True)) for row in timeline["intervals"]]
        self.assertEqual([tuple(row[field] for field in fields) for row in rows],
                         [(12, 2, 8, 1), (0, 0, 0, 0), (None, None, None, None), (None, None, None, None)])

    def test_network_timeline_keeps_payload_breakdown_outside_local_peaks(self):
        report = steam_network_report._Report()
        frame = {"state": "hosting", "link_connected": True, "game": {"map": OBSERVATORY},
                 "generation": "session", "zone_epoch": "visit"}
        link_before, link_after = object(), object()
        link_initial = {"snapshot_encoded_bytes": 6_000, "snapshot_received_bytes": 800}
        mix_initial = {
            "sent_unreal_compact_frame_bytes": 90_000, "sent_unreal_fragment_frame_bytes": 30_000,
            "received_unreal_compact_frame_bytes": 80_000, "received_unreal_fragment_frame_bytes": 20_000,
            "sent_ack_only_bytes": 400, "received_ack_only_bytes": 5_000,
            "sent_stream_frame_bytes": 10_000, "received_stream_frame_bytes": 8_000,
            "sent_snapshot_stream_retransmit_bytes": 500, "sent_interaction_stream_retransmit_bytes": 200,
        }

        def sample(when, steam, transport, mix, *, link=link_before, started=18):
            report.sample(when, frame, (0, steam, 0, steam, 3), {},
                          live_link=(link, started, transport), packet_mix=mix)

        sample(20, 0, dict.fromkeys(link_initial, 0), {})
        sample(21, 250_000, link_initial, mix_initial)
        link_next = {"snapshot_encoded_bytes": 6_800, "snapshot_received_bytes": 950}
        mix_next = {**mix_initial, "sent_unreal_compact_frame_bytes": 96_000,
                    "received_unreal_fragment_frame_bytes": 21_200, "received_ack_only_bytes": 5_900,
                    "sent_stream_frame_bytes": 10_900, "received_stream_frame_bytes": 8_200,
                    "sent_snapshot_stream_retransmit_bytes": 600}
        sample(22, 270_000, link_next, mix_next)
        sample(23, 270_000, link_next, mix_next)
        sample(24, 270_000, dict.fromkeys(link_next, 0), None, link=link_after, started=23.5)

        result = report.result("host", VERSION)
        self.assertEqual(result["overall"]["peak_receive_interval"]["received_bytes"], 250_000)
        timeline = result["sample_timeline"]
        rows = [dict(zip(timeline["columns"], row, strict=True)) for row in timeline["intervals"]]
        expected = {"snapshot_encoded_bytes": 800, "snapshot_received_bytes": 150,
                    "sent_unreal_frame_bytes": 6_000, "received_unreal_frame_bytes": 1_200,
                    "sent_ack_only_bytes": 0, "received_ack_only_bytes": 900,
                    "sent_stream_frame_bytes": 900, "received_stream_frame_bytes": 200,
                    "sent_snapshot_stream_retransmit_bytes": 100, "sent_interaction_stream_retransmit_bytes": 0}
        self.assertEqual({name: rows[1][name] for name in expected}, expected)
        self.assertEqual({name: rows[2][name] for name in expected}, dict.fromkeys(expected, 0))
        self.assertEqual({name: rows[3][name] for name in expected}, dict.fromkeys(expected))

    def test_frame_histogram_merges_windows_before_computing_percentiles(self):
        report = steam_network_report._Report()
        frame = {"state": "hosting", "link_connected": True, "game": {"map": OBSERVATORY},
                 "generation": "session", "zone_epoch": "visit"}
        bounds = steam_network_report.FRAME_INTERVAL_UPPER_US
        first, second = ([0] * (len(bounds) + 1) for _ in range(2))
        first[bounds.index(10000)] = 90
        second[bounds.index(16667)] = 8
        second[-1] = 2
        report.sample(10, frame, (0, 0, 0, 0, 3), {})
        report.sample(11, frame, (0, 0, 0, 0, 3), {}, frame_timing={"frames": 90, "interval_counts": first})
        report.sample(12, frame, (0, 0, 0, 0, 3), {}, frame_timing={"frames": 10, "interval_counts": second})
        measured = report.result("host", VERSION)
        self.assertEqual(measured["frame_interval_upper_us"], bounds)
        timing = measured["overall"]["frame_timing"]
        self.assertEqual(timing["frames"], sum(timing["interval_counts"]))
        self.assertEqual(timing["p95_upper_us"], 16667)
        self.assertIsNone(timing["p99_upper_us"])
        self.assertEqual(timing, measured["by_map_and_lobby_size"][0]["frame_timing"])

    def test_network_report_rebases_link_counters_without_changing_steam_totals(self):
        report = steam_network_report._Report()
        frame = {"state": "connected", "link_connected": True, "game": {"map": OBSERVATORY}, "zone_epoch": "visit"}
        report.sample(10, {**frame, "generation": "old", "transport": {"snapshot_received_bytes": 900}},
                      (8, 200, 4, 700, 2), {})
        report.sample(11, {**frame, "generation": "new", "transport": {"snapshot_received_bytes": 1100}},
                      (10, 300, 6, 1300, 2), {})
        report.sample(12, {**frame, "generation": "new", "transport": {"snapshot_received_bytes": 1280}},
                      (13, 530, 10, 1600, 2), {})
        result = report.result("guest", VERSION)
        self.assertEqual(result["overall"]["received_bytes"], 900)
        self.assertEqual(result["overall"]["link_activity"], {"snapshot_received_bytes": 180})
        self.assertEqual(result["overall"]["peak_receive_interval"]["map"], None)
        self.assertEqual(result["overall"]["peak_receive_interval"]["link_activity"], {})
        self.assertEqual(result["overall"]["peak_send_interval"]["link_activity"], {"snapshot_received_bytes": 180})
        self.assertEqual(result["by_map_and_lobby_size"][0]["link_activity"], {})

    def test_live_link_counters_keep_the_adapter_peak_while_status_lags(self):
        report = steam_network_report._Report()
        counter = "quic_payload_bytes_received"
        # Gameplay status stays unchanged while the link and adapter see bursts.
        frame = {"state": "connected", "link_connected": True, "game": {"map": OBSERVATORY},
                 "generation": "session", "zone_epoch": "visit", "transport": {counter: 10}}
        original, replacement = object(), object()
        report.sample(10, frame, (0, 0, 0, 0, 2), {}, adapter_counters={"adapter": InterfaceCounters(0, 0)})
        report.sample(11, frame, (2, 250, 10, 180_000, 2), {}, adapter_counters={"adapter": InterfaceCounters(400, 720_000)},
                      live_link=(original, 10.25, {counter: 175_000}))
        report.sample(12, frame, (3, 500, 11, 182_000, 2), {}, adapter_counters={"adapter": InterfaceCounters(500, 722_400)},
                      live_link=(original, 10.25, {counter: 177_000}))
        report.sample(13, frame, (3, 500, 12, 183_000, 2), {}, live_link=(replacement, 12.5, {counter: 900_000}))
        report.sample(14, frame, (3, 500, 13, 185_000, 2), {}, live_link=(replacement, 12.5, {counter: 902_000}))
        result = report.result("guest", VERSION)
        peak = result["overall"]["peak_adapter_receive_interval"]
        self.assertEqual(peak["link_activity"][counter], 175_000)
        self.assertEqual(peak["received_bytes"], 180_000)
        self.assertEqual(peak["adapter_activity"]["busiest_receive_bytes"], 720_000)
        self.assertEqual(result["overall"]["link_activity"][counter], 179_000)
        timeline = result["sample_timeline"]
        index = timeline["columns"].index("quic_received_bytes")
        self.assertEqual([sample[index] for sample in timeline["intervals"]], [175_000, 2_000, None, 2_000])

    def test_network_report_distinguishes_quic_payload_and_delayed_frames_at_the_peak(self):
        report = steam_network_report._Report()
        frame = {"state": "connected", "link_connected": True, "game": {"map": OBSERVATORY},
                 "generation": "session", "zone_epoch": "visit"}
        totals = {"quic_payload_bytes_received": 800_000, "game_wire_payload_bytes_received": 420_000,
                  "snapshot_received_bytes": 180_000, "snapshot_field_delta_responses": 7,
                  "snapshot_journal_deltas_encoded": 3, "snapshot_journal_deltas_decoded": 2,
                  "snapshot_journal_delta_encoded_bytes": 817,
                  "relay_queue_departed_frames": 10, "relay_queue_wait_total_ns": 200_000_000,
                  "relay_queue_wait_over_20ms_frames": 4, "relay_queue_wait_over_50ms_frames": 1}
        report.sample(1, {**frame, "transport": dict.fromkeys(totals, 0)}, (0, 0, 0, 0, 4),
                      {"receive_unforwarded_bytes": 0}, peers={}, packet_mix={})
        burst = {"received_datagram_bytes": 420_000, "sent_ack_only_packets": 6,
                 "queued_unreal_payload_1_to_63_packets": 45, "decoded_unreal_payload_over_1024_packets": 3,
                 "received_drop_pose_frame_bytes": 18_000, "received_prop_pose_frame_bytes": 7_000,
                 "single_datagram_received_packet_bytes": 210_000, "single_datagram_received_payload_bytes": 85_000}
        report.sample(2, {**frame, "transport": totals}, (8, 800, 750, 820_000, 4),
                      {"receive_unforwarded_bytes": 5_000},
                      {"1": (3, 300, 500, 650_000), "2": (5, 500, 250, 170_000)},
                      packet_mix=burst)
        final_mix = {**burst, "queued_unreal_payload_1_to_63_packets": 48,
                     "received_control_only_bytes": 150, "single_datagram_received_packet_bytes": 210_045}
        report.sample(3, {**frame, "transport": totals}, (8, 800, 751, 820_150, 4),
                      {"receive_unforwarded_bytes": 5_000},
                      {"1": (3, 300, 500, 650_000), "2": (5, 500, 251, 170_150)},
                      packet_mix=final_mix)
        overall = report.result("guest", VERSION)["overall"]
        self.assertEqual(overall["mean_relay_queue_wait_us"], 20_000)
        peak = overall["peak_receive_interval"]
        self.assertEqual(peak["received_bytes"], 820_000)
        self.assertEqual(peak["link_activity"], totals)
        self.assertEqual(peak["steam_activity"], {"receive_unforwarded_bytes": 5_000})
        self.assertEqual(peak["quic_packet_mix"], burst)
        self.assertEqual(overall["quic_packet_mix"], final_mix)
        self.assertEqual({peer: row["received_bytes"] for peer, row in peak["by_peer"].items()},
                         {"1": 650_000, "2": 170_000})
        self.assertEqual({peer: row["received_bytes"] for peer, row in overall["by_peer"].items()},
                         {"1": 650_000, "2": 170_150})

    async def test_network_report_keeps_traffic_when_frame_timing_fails(self):
        _, session, _ = await self.start(HOST)
        output = self.directory / steam_network_report.REPORT_FILE
        (self.directory / steam_network_report.ENABLE_FILE).touch()
        frame = Mock()
        frame.take.side_effect = [OSError("frame sampler unavailable"), {"frames": 2, "total_us": 4000}]
        frame.close.side_effect = OSError("frame sampler closed")
        with Control(self.directory / "run", resident=True) as control:
            control.status(active=True, state="hosting", game={"map": OBSERVATORY}, link_connected=True)
            with (patch.object(steam_network_report, "content_root", return_value=self.directory),
                  patch.object(steam_network_report.SteamFrameTiming, "start", return_value=frame),
                  patch.object(session.transport, "measure_peer_traffic", side_effect=RuntimeError("peer counters unavailable")),
                  # This check concerns frame sampler failures. The stalled adapter has its own test.
                  patch.object(steam_network_report, "ADAPTER_SAMPLE_BUDGET", .25),
                  patch.object(steam_network_report.windows_adapters, "byte_counters", return_value={})):
                async with steam_network_report.capture(self.directory, control.run, session.transport, "host"):
                    session.transport.received_messages += 1
                    session.transport.received_bytes += 320
                    self.assertFalse(output.exists())

        report = runtime.read_json(output)
        self.assertEqual(report["overall"]["received_bytes"], 320)
        self.assertEqual(report["overall"]["frame_timing"]["frames"], 2)
        self.assertEqual(report["capture_errors"], {"peer_start": 1, "frame_timing": 1, "frame_close": 1})
        frame.close.assert_called_once()

    async def test_stalled_adapter_read_keeps_session_and_other_samples_moving(self):
        _, session, _ = await self.start(HOST)
        (self.directory / steam_network_report.ENABLE_FILE).touch()
        unblock_adapter = threading.Event()
        reads = Mock()
        periodic_sample = asyncio.Event()
        traffic = session.transport.traffic_counters
        frames = Mock()
        frames.take.side_effect = [None, {"frames": 1, "total_us": 45_000, "longest": {"interval_us": 45_000}}, None]

        def adapter_counters():
            reads()
            unblock_adapter.wait()
            return {1: InterfaceCounters(0, 10_000_000, "wifi")}

        def steam_counters():
            counters = traffic()
            if counters[3]:
                periodic_sample.set()
            return counters

        async def play(run):
            async with steam_network_report.capture(self.directory, run, session.transport, "host"):
                session.transport.received_messages += 1
                session.transport.received_bytes += 320
                await periodic_sample.wait()

        with Control(self.directory / "run", resident=True) as control:
            control.status(active=True, state="hosting", game={"map": OBSERVATORY}, link_connected=True)
            with (patch.object(steam_network_report, "SAMPLE_SECONDS", .05),
                  patch.object(steam_network_report, "content_root", return_value=self.directory),
                  patch.object(steam_network_report.SteamFrameTiming, "start", return_value=frames),
                  patch.object(steam_network_report.windows_adapters, "byte_counters", side_effect=adapter_counters),
                  patch.object(session.transport, "traffic_counters", side_effect=steam_counters)):
                try:
                    await asyncio.wait_for(play(control.run), .75)
                finally:
                    unblock_adapter.set()

        reads.assert_called_once()
        report = runtime.read_json(self.directory / steam_network_report.REPORT_FILE)
        self.assertGreaterEqual(report["capture_errors"]["adapters_timeout"], 2)
        self.assertEqual(report["overall"]["received_bytes"], 320)
        self.assertEqual(report["overall"]["slowest_frame_interval"]["frame_timing"]["longest"]["interval_us"], 45_000)
        self.assertNotIn("peak_adapter_receive_bps", report["overall"])

    async def test_network_report_keeps_the_final_hitch_without_steam_message_totals(self):
        _, session, _ = await self.start(HOST)
        output = self.directory / steam_network_report.REPORT_FILE
        (self.directory / steam_network_report.ENABLE_FILE).touch()
        frames = Mock()
        longest = {"interval_us": 52_000, "engine_bracket_us": 48_000, "avatar_projection_us": 350}
        frames.take.side_effect = [None, {"frames": 2, "total_us": 56_000, "longest": longest}]
        with Control(self.directory / "run", resident=True) as control:
            control.status(active=True, state="hosting", game={"map": OBSERVATORY}, link_connected=True)
            original = session.transport.traffic_counters()
            with (patch.object(steam_network_report, "content_root", return_value=self.directory),
                  patch.object(steam_network_report.SteamFrameTiming, "start", return_value=frames),
                  patch.object(steam_network_report.windows_adapters, "byte_counters",
                               side_effect=[{1: InterfaceCounters(0, 0)}, {1: InterfaceCounters(10, 62_000)}]),
                  patch.object(session.transport, "traffic_counters",
                               side_effect=[original, RuntimeError("message counters unavailable")])):
                async with steam_network_report.capture(self.directory, control.run, session.transport, "host"):
                    self.assertFalse(output.exists())

        report = runtime.read_json(output)
        self.assertEqual(report["capture_errors"], {"traffic": 1})
        overall = report["overall"]
        self.assertEqual(overall["frame_timing"]["frames"], 2)
        self.assertEqual(overall["slowest_frame_interval"]["frame_timing"]["longest"], longest)
        self.assertEqual(overall["slowest_frame_interval"]["map"], OBSERVATORY)
        self.assertEqual(overall["steam_covered_seconds"], 0)
        self.assertIsNone(overall["mean_receive_bps"])
        self.assertIsNone(overall["slowest_frame_interval"]["received_bytes"])
        timeline = report["sample_timeline"]
        row, = [dict(zip(timeline["columns"], values, strict=True)) for values in timeline["intervals"]]
        self.assertIsNone(row["steam_received_bytes"])
        self.assertEqual(row["adapter_peak_received_bytes"], 62_000)
        self.assertEqual(row["engine_bracket_us"], 48_000)
        self.assertEqual(row["avatar_projection_us"], 350)

    def test_network_report_does_not_attribute_a_counter_gap_to_a_single_window(self):
        report = steam_network_report._Report()
        frame = {"state": "hosting", "link_connected": True, "game": {"map": OBSERVATORY},
                 "generation": "session", "zone_epoch": "visit"}
        report.sample(10, frame, (0, 0, 0, 0, 2), {"sdk_receive_bytes": 0})
        report.sample(11, frame, None, {"sdk_receive_bytes": 1_500_000})
        report.sample(12, frame, (1, 50, 100, 1_500_000, 2), {"sdk_receive_bytes": 1_500_000})
        report.sample(13, frame, (2, 100, 110, 1_501_000, 2), {"sdk_receive_bytes": 1_501_000})

        result = report.result("host", VERSION)
        overall = result["overall"]
        self.assertEqual(overall["steam_covered_seconds"], 1)
        self.assertEqual(overall["peak_receive_bps"], 8_000)
        self.assertEqual(overall["mean_receive_bps"], 8_000)
        self.assertEqual(overall["peak_sdk_receive_bps"], 12_000_000)
        self.assertEqual(result["steam_traffic_across_gaps"], {
            "sent_messages": 1, "sent_bytes": 50, "received_messages": 100, "received_bytes": 1_500_000, "seconds": 2,
        })
        timeline = result["sample_timeline"]
        rows = [dict(zip(timeline["columns"], row, strict=True)) for row in timeline["intervals"]]
        self.assertEqual([row["steam_received_bytes"] for row in rows], [None, None, 1_000])
        self.assertEqual([row["sdk_received_bytes"] for row in rows], [1_500_000, 0, 1_000])

    async def test_network_report_does_not_replace_the_session_error(self):
        _, session, _ = await self.start(HOST)
        (self.directory / steam_network_report.ENABLE_FILE).touch()
        with Control(self.directory / "run", resident=True) as control:
            control.status(active=True, state="hosting", game={"map": OBSERVATORY}, link_connected=True)
            original = session.transport.traffic_counters()
            with (patch.object(steam_network_report.windows_adapters, "byte_counters", return_value={}),
                  patch.object(session.transport, "traffic_counters",
                               side_effect=[original, RuntimeError("traffic sample unavailable")])):
                with self.assertRaisesRegex(ValueError, "original session failure"):
                    async with steam_network_report.capture(self.directory, control.run, session.transport, "host"):
                        raise ValueError("original session failure")

    async def test_opt_in_steam_report_writes_once_at_session_exit_and_skips_direct_ip(self):
        _, session, _ = await self.start(HOST)
        _, client, _ = await self.start(GUEST)
        _, visitor, _ = await self.start(GUEST + 20)
        session.work = self.directory
        client.work = self.directory / "guest"
        client.work.mkdir()
        output = self.directory / steam_network_report.REPORT_FILE
        guest_output = client.work / steam_network_report.REPORT_FILE
        (self.directory / steam_network_report.ENABLE_FILE).touch()
        (client.work / steam_network_report.ENABLE_FILE).touch()
        game, _ = await asyncio.get_running_loop().create_datagram_endpoint(
            asyncio.DatagramProtocol, local_addr=("127.0.0.1", 0))
        self.addCleanup(game.close)
        with Control(self.directory / "run", resident=True) as control, Control(client.work / "run", resident=True) as guest:
            control.status(active=True, state="hosting", game={"map": OBSERVATORY}, link_connected=True)
            guest.status(active=True, state="connected", game={"map": OBSERVATORY}, link_connected=True)
            async with session.playing(role="host", network_run=control.run):
                await session.transport.host(game.get_extra_info("sockname")[1], fingerprint="e" * 64)
                route = client._route = await client.transport.join(LOBBY)
                with patch.object(steam_network_report, "capture", wraps=steam_network_report.capture) as capture:
                    async with client.playing(route.host, route.port + 1, role="guest", network_run=guest.run):
                        self.assertIsNone(client.transport.lobby)
                    capture.assert_called_once_with(client.work, None, client.transport, "guest")
                route = client._route = await client.transport.join(LOBBY)
                payload = b"test packet"
                async with client.playing(route.host, route.port, role="guest", network_run=guest.run):
                    client.transport._guest_udp(payload, ("127.0.0.1", 32125))
                    with patch.object(client.transport.api, "send_datagram", return_value=False):
                        client.transport._guest_udp(payload, ("127.0.0.1", 32125))
                    await self.ready(lambda: session.transport.received_messages)
                    await visitor.transport.join(LOBBY)
                    await self.ready(lambda: session.transport.traffic_counters()[-1] == 3)
                    visiting_payload = b"second peer data" * 12
                    visitor.transport._guest_udp(visiting_payload, ("127.0.0.1", 32126))
                    await self.ready(lambda: session.transport.received_messages == 2)
                    # A valid lobby message can reach a short-lived route that has already gone away.
                    stale = _HEADER.pack(_MAGIC, LOBBY, 0xF123456789ABCDEF) + b"late catalogue response"
                    session.transport.api.send_datagram(GUEST, stale)
                    await self.ready(lambda: client.transport.pressure_counters()["receive_unforwarded_messages"] == 1)
                    self.assertFalse(output.exists())
                    self.assertFalse(guest_output.exists())
        report = runtime.read_json(output)
        guest_report = runtime.read_json(guest_output)
        self.assertEqual(report["overall"]["received_messages"], 2)
        self.assertNotIn("interaction_timing", report)
        self.assertNotIn("interaction_timing", guest_report)
        self.assertEqual(report["overall"]["received_bytes"], len(payload) + len(visiting_payload) + 2 * _HEADER.size)
        self.assertEqual(report["overall"]["by_peer"]["1"]["received_bytes"], guest_report["overall"]["sent_bytes"])
        self.assertEqual(guest_report["overall"]["sent_messages"], 1)
        for captured in (report, guest_report):
            with self.subTest(role=captured["role"]):
                timeline = captured["sample_timeline"]
                self.assertEqual(timeline["omitted_intervals"], 0)
                self.assertEqual(len(timeline["intervals"]), captured["overall"]["samples"])
                for key in ("sent_bytes", "received_bytes"):
                    column = timeline["columns"].index(f"steam_{key}")
                    self.assertEqual(sum(row[column] for row in timeline["intervals"]), captured["overall"][key])
                for key in ("relay_lobby_work_ns", "relay_receive_work_ns", "relay_forward_work_ns"):
                    column = timeline["columns"].index(key)
                    observed = sum(row[column] for row in timeline["intervals"])
                    self.assertGreater(observed, 0)
                    self.assertEqual(observed, captured["overall"]["steam_activity"][key])
        self.assertEqual(report["overall"]["by_peer"], {
            "1": {"sent_messages": 0, "sent_bytes": 0, "received_messages": 1,
                  "received_bytes": len(payload) + _HEADER.size},
            "2": {"sent_messages": 0, "sent_bytes": 0, "received_messages": 1,
                  "received_bytes": len(visiting_payload) + _HEADER.size},
        })
        self.assertEqual(guest_report["overall"]["by_peer"], {"1": {
            "sent_messages": 1, "sent_bytes": len(payload) + _HEADER.size,
            "received_messages": 1, "received_bytes": len(stale),
        }})
        self.assertEqual(session.transport.peer_traffic_counters(), {})
        self.assertEqual(client.transport.peer_traffic_counters(), {})
        activity = guest_report["overall"]["steam_activity"]
        self.assertEqual({key: value for key, value in activity.items() if not key.startswith("relay_")}, {
            "send_rejected_messages": 1, "send_rejected_bytes": len(payload) + struct.calcsize("!4sQQ"),
            "receive_unforwarded_messages": 1, "receive_unforwarded_bytes": len(stale),
        })
        self.assertNotIn(str(HOST), output.read_text())
        self.assertNotIn(str(GUEST), output.read_text())
        self.assertNotIn(str(GUEST + 20), output.read_text())

    async def test_local_bridge_report_counts_queue_reply_and_deferrals_separately(self):
        bridge = local_bridge.LocalBridge.__new__(local_bridge.LocalBridge)
        bridge._lock = asyncio.Lock()
        bridge._command_count = 0
        bridge._submit = Mock(return_value=1)
        bridge._wait = Mock(return_value=-2)
        bridge._cancel = Mock()
        known = b"a" * 32 + b"\tnative-stock-door-project\tprivate-target\n"
        unknown = b"a" * 32 + b"\tprivate-action\n"

        with interaction_timing.capture() as timing:
            async with bridge._lock:
                waiting = asyncio.create_task(bridge.command(known, 1))
                await asyncio.sleep(0)
                with self.assertRaises(local_bridge.LocalCommandDeferred):
                    await bridge.command(known, 1, skip_if_busy=True)
                bridge._submit.assert_not_called()
            with self.assertRaises(local_bridge.LocalCommandNotSubmitted):
                await waiting
            with self.assertRaises(local_bridge.LocalCommandNotSubmitted):
                await bridge.command(unknown, 1)
            with interaction_timing.capture() as other:
                self.assertEqual(other.result(), {})

        result = timing.result()
        self.assertEqual(list(result["local_bridge_queue_wait"]), ["door_projection"])
        self.assertEqual(result["local_bridge_queue_wait"]["door_projection"]["completed"], 1)
        self.assertEqual(result["local_bridge_reply_wait"]["door_projection"]["completed"], 0)
        self.assertEqual(result["local_bridge_reply_wait"]["door_projection"]["incomplete"], 1)
        self.assertEqual(result["local_bridge_busy"], {"door_projection": 1})
        window = timing.take_interaction_window()
        self.assertEqual(window["local_bridge_busy"], 1)
        self.assertIn("local_bridge_queue_max_us", window)
        self.assertNotIn("local_bridge_reply_max_us", window)
        self.assertEqual(bridge._command_count, 0)

    async def test_steam_timing_measures_stock_request_on_both_sides_of_the_tunnel(self):
        _, host, _ = await self.start(HOST)
        _, guest, _ = await self.start(GUEST)
        reports = {}
        for side, session in (("host", host), ("guest", guest)):
            session.work = self.directory / side
            session.work.mkdir()
            (session.work / steam_network_report.ENABLE_FILE).touch()
            reports[side] = session.work / steam_network_report.REPORT_FILE
        identity = link.make_server_identity()
        store = self.enterContext(CampaignStore(self.directory / "campaign"))
        host_control = self.enterContext(Control(host.work / "run", resident=True))
        guest_control = self.enterContext(Control(guest.work / "run", resident=True))
        authority = service.Host(store, host_control, BUILD, identity, "127.0.0.1", 0, False, None,
                                 native_backend=None, native_events=False, native_guest=False)
        epoch = "a" * 32
        authority.last_game = {"state": "hosting", "map": OBSERVATORY}
        authority.zone_epoch = epoch
        authority.authenticated_guest = Mock(return_value=("guest", "fixture-character"))
        authority.guest_lease_ids = Mock(return_value={"fixture-character": "fixture-lease"})
        request = {"guest_id": "fixture-guest", "credential": "x" * 32, "character_id": "fixture-character",
                   "protocol_version": service.PROTOCOL, "game_build": BUILD}

        def admit(payload):
            if payload != request:
                return {"accepted": False, "reason": "guest_unavailable"}
            return {"accepted": True, "character_id": request["character_id"]}

        async def dispatch():
            await authority.native_request_ready.wait()
            await authority.service_guest_native_requests(Mock())

        async def claim(*args, **kwargs):
            await asyncio.sleep(.12)
            return {"fixture": "private_item"}

        loose = service.native_loose_pickup
        self.enterContext(patch.object(loose, "claim", AsyncMock(side_effect=claim)))
        async with host.playing(role="host", network_run=host_control.run):
            server = await link.start_host("127.0.0.1", 0, "127.0.0.1", 32123, identity, admit,
                                           on_request=authority.guest_request)
            self.addAsyncCleanup(server.close)
            await host.transport.host(server.address[1], fingerprint=sha256(identity.certificate_pem.encode()).hexdigest())
            route = guest._route = await guest.transport.join(LOBBY)
            async with asyncio.TaskGroup() as actions:
                queued = actions.create_task(dispatch())
                async with guest.playing(route.host, route.port, role="guest", network_run=guest_control.run):
                    wire = await link.start_client()
                    self.addAsyncCleanup(wire.close)
                    answer = await wire.connect(route.host, route.port, identity.certificate_pem, request)
                    self.assertTrue(answer["accepted"])
                    client = service.Client(guest_control, wire, request, Mock())
                    client.zone_epoch, client.expected_zone, client.host_session = epoch, OBSERVATORY, "session"
                    client.last_game = {"state": "connected", "map": OBSERVATORY}
                    target = f"loose:{OBSERVATORY}.Observitory_P:PersistentLevel.Case_Test_C_1"
                    late = await wire.request({"action": loose.CLAIM, "operation_id": "c" * 32,
                                               "target": target, "zone_epoch": "d" * 32})
                    self.assertEqual(late, {"ok": False, "error": "game_snapshot_unavailable"})
                    loose.claim.assert_not_called()
                    self.assertEqual(await client.gameplay_action(loose.CLAIM, "b" * 32, target),
                                     {"fixture": "private_item"})
                    bridge = local_bridge.LocalBridge.__new__(local_bridge.LocalBridge)
                    bridge._lock, bridge._command_count = asyncio.Lock(), 0
                    bridge._submit, bridge._cancel = Mock(return_value=1), Mock()
                    receipt = b"private_stock_game_receipt\n"

                    def game_tick(ticket, timeout):
                        time.sleep(.035)
                        return len(receipt)

                    def copy_receipt(ticket, buffer, count):
                        buffer.raw = receipt
                        return True

                    bridge._wait, bridge._copy = game_tick, copy_receipt
                    self.assertEqual(await bridge.command(b"b" * 32 + b"\tnative-world-loot-present-claim\tprivate_item\n", 1),
                                     receipt.decode("ascii"))
                    await queued
                    await self.ready(lambda: wire.statistics()["keepalive_probes_acked"] > 0)
                    self.assertFalse(any(report.exists() for report in reports.values()))
                    await wire.close()
            await server.close()
        host_report, guest_report = (runtime.read_json(reports[side]) for side in ("host", "guest"))
        host_timing, guest_timing = (report["interaction_timing"] for report in (host_report, guest_report))
        self.assertEqual(host_timing["host_queue_wait"]["pickup"]["accepted"], 1)
        self.assertEqual(host_timing["host_settlement"]["pickup"]["accepted"], 1)
        self.assertEqual(guest_timing["guest_round_trip"]["pickup"]["accepted"], 1)
        self.assertGreaterEqual(guest_timing["guest_wire_round_trip"]["small_interaction"]["accepted"], 1)
        peak = guest_report["overall"]["slowest_guest_wire_intervals"]["small_interaction"]
        self.assertEqual(peak["guest_wire_peaks"]["small_interaction"]["rtt_us"],
                         guest_timing["guest_wire_round_trip"]["small_interaction"]["max_us"])
        self.assertNotIn("slowest_guest_wire_intervals", host_report["overall"])
        self.assertNotIn("guest_round_trip", host_timing)
        self.assertNotIn("guest_wire_round_trip", host_timing)
        self.assertNotIn("host_settlement", guest_timing)
        local_apply = guest_timing["local_bridge_reply_wait"]["pickup_projection"]
        self.assertEqual(local_apply["completed"], 1)
        self.assertGreaterEqual(local_apply["max_us"], 35_000)
        self.assertNotIn("local_bridge_reply_wait", host_timing)
        guest_heartbeat = guest_report["overall"]["gameplay_heartbeat"]
        self.assertGreaterEqual(guest_heartbeat["replies"], 1)
        self.assertGreater(guest_heartbeat["max_rtt_us"], 0)
        self.assertNotIn("gameplay_heartbeat", host_report["overall"])
        host_timeline, guest_timeline = (report["sample_timeline"] for report in (host_report, guest_report))
        host_rows, guest_rows = ([dict(zip(timeline["columns"], row, strict=True)) for row in timeline["intervals"]]
                                 for timeline in (host_timeline, guest_timeline))
        for report, rows, active_link in ((host_report, host_rows, server), (guest_report, guest_rows, wire)):
            received = active_link.statistics()["quic_payload_bytes_received"]
            self.assertGreater(received, 0)
            self.assertEqual(report["overall"]["link_activity"].get("quic_payload_bytes_received"), received)
            self.assertEqual(sum(row["quic_received_bytes"] or 0 for row in rows), received)
        self.assertEqual(sum(row["guest_interaction_replies"] or 0 for row in guest_rows), 1)
        self.assertEqual(sum(row["guest_interactions_over_100_ms"] or 0 for row in guest_rows), 1)
        self.assertEqual(max(row["guest_interaction_round_trip_max_us"] or 0 for row in guest_rows),
                         guest_timing["guest_round_trip"]["pickup"]["max_us"])
        self.assertEqual(max(row["local_bridge_reply_max_us"] or 0 for row in guest_rows), local_apply["max_us"])
        self.assertEqual(max(row["local_bridge_queue_max_us"] or 0 for row in guest_rows),
                         guest_timing["local_bridge_queue_wait"]["pickup_projection"]["max_us"])
        self.assertEqual(max(row["host_interaction_queue_max_us"] or 0 for row in host_rows),
                         host_timing["host_queue_wait"]["pickup"]["max_us"])
        self.assertEqual(max(row["host_interaction_settlement_max_us"] or 0 for row in host_rows),
                         host_timing["host_settlement"]["pickup"]["max_us"])
        self.assertGreater(host_timing["host_settlement"]["pickup"]["max_us"], 100_000)
        for report in reports.values():
            self.assertNotIn("private_item", report.read_text())
            self.assertNotIn("private_stock_game_receipt", report.read_text())
            self.assertNotIn(request["guest_id"], report.read_text())

    async def start(self, peer, *, native_title=False):
        api = self.platform.client(peer)
        transport = SteamTransport(api, build=BUILD, version=VERSION)
        bridge = self.directory / str(peer)
        bridge.mkdir()
        pump = asyncio.create_task(transport.run())
        session = steam_session.SteamSession(transport, bridge, pump, native_title=native_title)
        inbox = asyncio.create_task(session.receive_invites())

        async def stop():
            inbox.cancel()
            pump.cancel()
            await asyncio.gather(inbox, pump, return_exceptions=True)

        self.addAsyncCleanup(stop)
        return api, session, bridge

    async def ready(self, predicate, *, timeout=3):
        async with asyncio.timeout(timeout):
            while not (value := predicate()):
                await asyncio.sleep(.02)
        return value

    async def test_native_title_admits_only_current_invites_and_discovered_lobbies_in_memory(self):
        _, host, _ = await self.start(HOST)
        guest_api, guest, mailbox = await self.start(GUEST, native_title=True)
        title = guest.title_join
        fingerprint = "e" * 64
        await host.transport.host(32124, fingerprint=fingerprint, access="public")

        with patch.object(guest_api, "join_lobby", wraps=guest_api.join_lobby) as join:
            with self.assertRaises(SteamTransportError):
                await title.open_lobby(LOBBY)
            row, = await title.public_lobbies()
            self.assertEqual((row.lobby, row.version, row.compatible), (LOBBY, VERSION, True))
            with self.assertRaises(SteamTransportError):
                await title.open_lobby(LOBBY + 1)
            join.assert_not_called()

            self.platform.metadata[_BUILD_KEY] = f"rc-abc1234:{'2' * 64}"
            with self.assertRaises(SteamBuildMismatch) as rejected:
                await title.open_lobby(LOBBY)
            self.assertEqual(rejected.exception.host_version, "rc-abc1234")
            self.assertIsNone(guest.transport.lobby)
            join.reset_mock()

            guest_api.callbacks.append((_CALLBACK_INVITE, struct.pack("<QQ", LOBBY, HOST), 0))
            await self.ready(title.poll_invite)
            join.assert_not_called()
            with self.assertRaises(SteamBuildMismatch):
                await title.take_invite()
            self.assertFalse(title.poll_invite())

        self.platform.metadata[_BUILD_KEY] = f"{VERSION}:{BUILD}"
        await title.public_lobbies()
        stale = await title.open_lobby(LOBBY)
        await title.cancel_title_route(replace(stale))
        self.assertEqual(guest.fingerprint_for(stale.host, stale.port), fingerprint)
        await title.cancel_title_route(stale)
        self.assertIsNone(guest.transport.lobby)

        guest.transport.queue_invite(LOBBY)
        with patch.object(steam_session, "time", wraps=time) as clock:
            clock.monotonic.return_value = time.monotonic() + steam_session._TITLE_OFFER_LIFETIME
            self.assertFalse(title.poll_invite())

        guest_api.callbacks.append((_CALLBACK_INVITE, struct.pack("<QQ", LOBBY, HOST), 0))
        await self.ready(title.poll_invite)
        route = await title.take_invite()
        self.assertIsNotNone(route)
        self.assertIsNone(await title.take_invite())
        await title.cancel_title_route(stale)
        async with guest.playing(route.host, route.port, role="guest"):
            await title.cancel_title_route(route)
            self.assertEqual(guest.fingerprint_for(route.host, route.port), fingerprint)
            guest.transport.queue_invite(LOBBY + 1)
            self.assertFalse(guest.transport.pending_invites.empty())
        self.assertFalse(title.poll_invite())
        self.assertIsNone(guest.transport.lobby)
        self.assertEqual(list(mailbox.iterdir()), [])

    async def test_native_title_explains_build_mismatches_before_requesting_a_catalogue(self):
        _, host, _ = await self.start(HOST, native_title=True)
        guest_api, guest, _ = await self.start(GUEST, native_title=True)
        await host.transport.host(32124, fingerprint="e" * 64, access="public")
        settings = Mock(spec=TitleJoinSettings)
        forms = JoinForms(settings, lambda: "a" * 32, steam=guest.title_join)
        self.addAsyncCleanup(forms.close)
        key = f"lobby-{LOBBY}"
        host_version = "v20261204.85235.0-rc.gc129a3f"

        self.platform.metadata[_HOST_NAME] = "\U0001f642" * 26
        self.platform.metadata[_BUILD_KEY] = f"{host_version}:{'2' * 64}"
        browse = await forms.open("steam-public")
        row = browse.choices[0]
        self.assertEqual(row.label, "\U0001f642" * 26)
        self.assertEqual(row.detail, f"Build {host_version} · Incompatible")
        with patch.object(guest_api, "join_lobby", wraps=guest_api.join_lobby) as enter:
            rejected = await forms.handle(key, {})
            enter.assert_not_called()
        self.assertEqual((rejected.name, rejected.focus), ("join-steam-public", key))
        self.assertIn(f"The host is running {host_version}. You're running {VERSION}.", rejected.note)

        self.platform.metadata[_BUILD_KEY] = f"{VERSION}:{BUILD}"
        await forms.handle("refresh", {})
        self.platform.metadata[_BUILD_KEY] = f"{VERSION}:{'2' * 64}"
        changed = await forms.handle(key, {})
        self.assertEqual(changed.focus, key)
        self.assertIn(f"Both copies show {VERSION}, but their builds differ.", changed.note)

        guest_api.callbacks.append((_CALLBACK_INVITE, struct.pack("<QQ", LOBBY, HOST), 0))
        await self.ready(guest.title_join.poll_invite)
        invite = await forms.open("steam-invite")
        self.assertEqual((invite.name, invite.note), ("join-steam-unavailable", changed.note))
        settings.connect_native.assert_not_awaited()
        self.assertIsNone(guest.transport.lobby)

    async def test_native_invite_retries_temporary_sdk_failures_before_opening_the_catalogue(self):
        _, host, _ = await self.start(HOST, native_title=True)
        guest_api, guest, mailbox = await self.start(GUEST, native_title=True)
        identity = link.make_server_identity()
        fingerprint = sha256(identity.certificate_pem.encode("utf-8")).hexdigest()
        store = self.enterContext(CampaignStore(self.directory / "invite-campaign"))
        control = self.enterContext(Control(self.directory / "invite-host", resident=True))
        authority = service.Host(store, control, BUILD, identity, "127.0.0.1", 0, False, None,
                                 native_backend=None, native_events=False, native_guest=False)
        enrollment = direct_ip.Enrollment(store, identity, BUILD, service.PROTOCOL, {"native_zones": True}, "",
                                          steam_profile=host.transport.peer_profile)
        server = await link.start_host(
            "127.0.0.1", 0, "127.0.0.1", 32123, identity,
            authority.admit, authority.disconnected, on_request=authority.guest_request, enroll=enrollment,
        )
        self.addAsyncCleanup(server.close)
        profile = self.directory / "invite-guest"
        profile.mkdir()
        settings = TitleJoinSettings(self.directory, mailbox, direct_profile=profile,
                                     endpoint_fingerprint=guest.fingerprint_for, native_title=True, timeout=6)
        forms = JoinForms(settings, lambda: "a" * 32, steam=guest.title_join)
        self.addAsyncCleanup(settings.close)
        self.addAsyncCleanup(forms.close)
        catalogue = AsyncMock(wraps=settings.connect_native)

        with patch.object(service, "staged_build", return_value=BUILD), patch.object(settings, "connect_native", catalogue):
            async with host.playing(role="host"):
                await host.transport.host(server.address[1], fingerprint=fingerprint, access="invite")
                guest_api.callbacks.append((_CALLBACK_INVITE, struct.pack("<QQ", LOBBY, HOST), 0))
                await self.ready(guest.title_join.poll_invite)
                with patch.object(guest_api, "join_lobby", return_value=0):
                    retry = await forms.open("steam-invite")
                self.assertEqual(retry.focus, "retry-invite")
                self.assertFalse(guest.title_join.poll_invite())
                catalogue.assert_not_awaited()

                build = self.platform.metadata.pop(_BUILD_KEY)
                try:
                    with patch.object(steam_transport, "_LOBBY_TIMEOUT", .2):
                        retry = await forms.handle("retry-invite", {})
                    self.assertEqual(retry.focus, "retry-invite")
                    self.assertFalse(guest.title_join.poll_invite())
                    self.assertIsNone(guest.transport.lobby)
                    catalogue.assert_not_awaited()
                finally:
                    self.platform.metadata[_BUILD_KEY] = build
                page = await forms.handle("retry-invite", {})
                self.assertEqual((page.name, page.fields), ("join-catalogue", ()))
                catalogue.assert_awaited_once()
                guest_id, = CampaignStore.read_existing(store.directory)["guests"]
                self.assertTrue(enrollment.authorized(guest_id))

    async def test_native_invite_retry_keeps_the_original_expiry_and_yields_to_a_new_invite(self):
        _, host, _ = await self.start(HOST, native_title=True)
        guest_api, guest, _ = await self.start(GUEST, native_title=True)
        await host.transport.host(32124, fingerprint="e" * 64, access="invite")
        forms = JoinForms(Mock(spec=TitleJoinSettings), lambda: "a" * 32, steam=guest.title_join)
        self.addAsyncCleanup(forms.close)
        guest.transport.queue_invite(LOBBY)
        with patch.object(guest_api, "join_lobby", return_value=0):
            retry = await forms.open("steam-invite")
        self.assertEqual(retry.focus, "retry-invite")
        with patch.object(steam_session, "time", wraps=time) as clock:
            clock.monotonic.return_value = time.monotonic() + steam_session._TITLE_OFFER_LIFETIME + 1
            unavailable = await forms.handle("retry-invite", {})
        self.assertEqual(unavailable.name, "join-steam-unavailable")
        guest.transport.queue_invite(LOBBY)
        with patch.object(guest_api, "join_lobby", return_value=0):
            retry = await forms.open("steam-invite")
        self.assertEqual(retry.focus, "retry-invite")
        guest.transport.queue_invite(LOBBY + 1)
        self.assertTrue(guest.title_join.poll_invite())
        route = await guest.title_join.take_invite()
        self.assertEqual(route.lobby, LOBBY + 1)
        await guest.title_join.cancel_title_route(route)

    async def test_native_public_open_lobby_reaches_catalogue_and_transfers_exact_route(self):
        _, host, _ = await self.start(HOST, native_title=True)
        guest_api, guest, mailbox = await self.start(GUEST, native_title=True)
        identity = link.make_server_identity()
        fingerprint = sha256(identity.certificate_pem.encode("utf-8")).hexdigest()
        campaign = self.directory / "campaign"
        store = self.enterContext(CampaignStore(campaign))
        control = self.enterContext(Control(self.directory / "host-run", resident=True))
        authority = service.Host(store, control, BUILD, identity, "127.0.0.1", 0, False, None,
                                 native_backend=None, native_events=False, native_guest=False)
        enrollment = direct_ip.Enrollment(store, identity, BUILD, service.PROTOCOL, {"native_zones": True}, "",
                                          steam_profile=host.transport.peer_profile)
        server = await link.start_host(
            "127.0.0.1", 0, "127.0.0.1", 32123, identity,
            authority.admit, authority.disconnected, on_request=authority.guest_request, enroll=enrollment,
        )
        self.addAsyncCleanup(server.close)
        profile = self.directory / "guest-profile"
        profile.mkdir()
        portrait_ready, portrait_finished = asyncio.Event(), asyncio.Event()
        portrait = steam_session._avatar_hex(bytes((72, 152, 218, 255)) * 1024)

        async def profile_avatars(accounts):
            await portrait_ready.wait()
            portrait_finished.set()
            return dict.fromkeys(accounts, portrait)

        settings = TitleJoinSettings(self.directory, mailbox, direct_profile=profile,
                                     endpoint_fingerprint=guest.fingerprint_for, native_title=True, timeout=6,
                                     profile_avatars=profile_avatars)
        generation = "a" * 32
        forms = JoinForms(settings, lambda: generation, steam=guest.title_join)
        self.addAsyncCleanup(settings.close)
        self.addAsyncCleanup(forms.close)
        lobby_key = f"lobby-{LOBBY}"
        with patch.object(service, "staged_build", return_value=BUILD):
            async with host.playing(role="host"):
                await host.transport.host(server.address[1], fingerprint=fingerprint, access="public")
                browse = await forms.open("steam-public")
                self.assertEqual(browse.name, "join-steam-public")
                self.assertEqual(browse.choices[0].label, "Fixture Host")
                self.assertEqual(browse.choices[0].detail, f"Build {VERSION}")
                self.assertIs(await forms.handle(f"lobby-{LOBBY + 1}", {}), browse)
                self.assertIsNone(guest.transport.lobby)
                # The same listing can refresh and open without requiring another click.
                forms._lobbies_expires = guest.title_join._public_expires = 0

                read_metadata = guest_api.lobby_data
                public_reads_after_entry = 0

                def delayed_public_flag_and_build(lobby, field):
                    nonlocal public_reads_after_entry
                    if field == _BUILD_KEY and GUEST not in self.platform.members:
                        return ""
                    if field == _PUBLIC_KEY and GUEST in self.platform.members:
                        public_reads_after_entry += 1
                        if public_reads_after_entry == 1:
                            return ""
                    return read_metadata(lobby, field)

                with patch.object(guest_api, "lobby_data", side_effect=delayed_public_flag_and_build):
                    browse = await forms.handle("refresh", {})
                    self.assertEqual(browse.choices[0].detail, "Build details pending")
                    self.assertIsNone(guest.transport.lobby)
                    # Refresh once more on selection to cover stale pending rows.
                    forms._lobbies_expires = guest.title_join._public_expires = 0
                    catalogue = await forms.handle(lobby_key, {})
                self.assertEqual((catalogue.name, catalogue.fields, catalogue.note),
                                 ("join-catalogue", (), "Created by Fixture Guest"))
                self.assertGreaterEqual(public_reads_after_entry, 2)
                self.assertEqual([item.key for item in catalogue.choices], ["new-character", "back"])
                guest_id, = CampaignStore.read_existing(campaign)["guests"]
                self.assertTrue(enrollment.authorized(guest_id))
                self.assertFalse(server.connected(guest_id))
                character = store.create_linked_character(guest_id, "Public Scout", "b" * 32)["character_id"]
                other_character = store.create_linked_character(guest_id, "Second Scout", "d" * 32)["character_id"]

                browse = await forms.handle("back", {})
                self.assertEqual(browse.name, "join-steam-public")
                self.assertIsNone(guest.transport.lobby)
                self.assertEqual(guest_api.left, [LOBBY])
                catalogue = await forms.handle(lobby_key, {})
                character_key = f"character-{character}"
                if catalogue.focus == character_key:
                    character = other_character
                    character_key = f"character-{character}"
                self.assertEqual((catalogue.name, catalogue.fields), ("join-catalogue", ()))
                self.assertIn(character_key, {item.key for item in catalogue.choices})
                self.assertFalse(portrait_finished.is_set())
                self.assertTrue(all(not choice.avatar for choice in catalogue.choices))
                wire = Mock(action=Mock(return_value=None), reply=Mock(return_value=True))
                controller = NativeTitleForms(wire, Mock(), mailbox, settings=settings)
                controller._join, controller._side, controller._page = forms, "join", catalogue
                controller._lease = 9
                portrait_ready.set()
                await asyncio.wait_for(portrait_finished.wait(), timeout=1)
                await controller.service(Mock())
                lease, serial, refreshed = wire.reply.call_args.args
                self.assertEqual((lease, serial), (9, 0))
                self.assertEqual(refreshed, replace(catalogue, choices=tuple(
                    replace(choice, avatar=portrait) if choice.key.startswith("character-") else choice
                    for choice in catalogue.choices)))
                await controller.service(Mock())
                wire.reply.assert_called_once()
                self.assertEqual((await forms.handle(character_key, {})).name, "join-confirm")
                self.assertEqual((await forms.handle("back", {})).focus, character_key)
                abandoned_draft = forms._catalogue.import_id
                browse = await forms.handle("back", {})
                self.assertEqual((browse.name, browse.focus), ("join-steam-public", lobby_key))
                with self.assertRaisesRegex(ValueError, "title_join_unverified_character"):
                    settings.resolve(generation, abandoned_draft, character)
                self.assertEqual((await forms.handle(lobby_key, {})).name, "join-catalogue")
                self.assertEqual((await forms.handle(character_key, {})).name, "join-confirm")
                selection = await forms.handle("confirm", {})
                draft, profile_name, selected = selection.join_settings
                self.assertEqual((selection.action, profile_name, selected), ("join", "", character))
                with self.assertRaisesRegex(ValueError, "title_join_stale_generation"):
                    settings.resolve("c" * 32, draft, character)
                details = settings.resolve(generation, draft, character).session(character)
                route = guest._route
                self.assertEqual((details["guest_id"], details["host"], details["port"]),
                                 (guest_id, route.host, route.port))
                self.assertEqual(guest.fingerprint_for(route.host, route.port), fingerprint)
                await forms.close()
                async with guest.playing(route.host, route.port, role="guest"):
                    await guest.title_join.cancel_title_route(route)
                    self.assertEqual(guest.transport.lobby, LOBBY)
                self.assertIsNone(guest.transport.lobby)
        self.assertEqual(list(mailbox.iterdir()), [])

    async def test_native_title_waits_for_lobby_details_before_binding_a_guest_relay(self):
        _, host, _ = await self.start(HOST, native_title=True)
        guest_api, guest, _ = await self.start(GUEST, native_title=True)
        fingerprint = "e" * 64
        await host.transport.host(32124, fingerprint=fingerprint, access="public")
        listing = await guest.title_join.public_lobbies()
        self.assertEqual([row.lobby for row in listing], [LOBBY])
        read = guest_api.lobby_data
        delayed = asyncio.Event()
        roster_delayed = asyncio.Event()
        metadata_ready = False
        roster_ready = False

        def metadata(lobby, key):
            if not metadata_ready and key in {_METADATA_KEY, _BUILD_KEY}:
                delayed.set()
                return ""
            return read(lobby, key)

        def members(lobby):
            if not roster_ready:
                roster_delayed.set()
                return {HOST}
            return set(self.platform.members)

        with (patch.object(guest_api, "lobby_data", side_effect=metadata),
              patch.object(guest_api, "lobby_members", side_effect=members)):
            task = asyncio.create_task(guest.title_join.open_lobby(LOBBY))
            try:
                await asyncio.wait_for(delayed.wait(), 1)
                self.assertFalse(task.done())
                self.assertIsNone(guest.transport._guest)
                metadata_ready = True
                await asyncio.wait_for(roster_delayed.wait(), 1)
                self.assertFalse(task.done())
                self.assertIsNone(guest._route)
                roster_ready = True
                route = await asyncio.wait_for(task, 1)
            finally:
                task.cancel()
                await asyncio.gather(task, return_exceptions=True)

        self.assertEqual((route.lobby, route.peer_id, route.fingerprint), (LOBBY, HOST, fingerprint))
        await guest.title_join.cancel_title_route(route)
        self.assertIsNone(guest.transport.lobby)

    async def test_native_public_lobby_with_pending_build_still_refuses_mismatch_after_entry(self):
        _, host, _ = await self.start(HOST, native_title=True)
        guest_api, guest, _ = await self.start(GUEST, native_title=True)
        await host.transport.host(32124, fingerprint="e" * 64, access="public")
        read_metadata = guest_api.lobby_data
        settings = Mock(spec=TitleJoinSettings)
        settings.connect_native = AsyncMock()
        forms = JoinForms(settings, lambda: "a" * 32, steam=guest.title_join)
        self.addAsyncCleanup(forms.close)
        key = f"lobby-{LOBBY}"

        def build_after_entry(lobby, field):
            if field == _BUILD_KEY:
                return f"{VERSION}:{'f' * 64}" if GUEST in self.platform.members else ""
            return read_metadata(lobby, field)

        with (patch.object(guest_api, "lobby_data", side_effect=build_after_entry),
              patch.object(guest_api, "join_lobby", wraps=guest_api.join_lobby) as enter):
            page = await forms.open("steam-public")
            result = await forms.handle(key, {})
            self.assertEqual(page.choices[0].detail, "Build details pending")
            enter.assert_called_once_with(LOBBY)
        self.assertEqual((result.name, result.focus), ("join-steam-public", key))
        self.assertIn("their builds differ", result.note)
        settings.connect_native.assert_not_awaited()
        self.assertIsNone(guest.transport.lobby)
        self.assertIsNone(guest.transport._guest)
        self.assertIsNone(guest._route)

    async def test_native_title_preserves_a_new_invite_while_the_previous_lobby_opens(self):
        host_api, host, _ = await self.start(HOST, native_title=True)
        guest_api, guest, _ = await self.start(GUEST, native_title=True)
        await host.transport.host(32124, fingerprint="e" * 64, access="invite")
        guest_api.callbacks.append((_CALLBACK_INVITE, struct.pack("<QQ", LOBBY, HOST), 0))
        await self.ready(guest.title_join.poll_invite)
        enter = guest_api.join_lobby
        opening = asyncio.Event()
        newer = LOBBY + 1

        def hold_callback(lobby):
            handle = enter(lobby)
            opening.set()
            return handle

        with patch.object(guest_api, "join_lobby", side_effect=hold_callback):
            first = asyncio.create_task(guest.title_join.take_invite())
            try:
                await asyncio.wait_for(opening.wait(), 1)
                guest.transport._callback(_CALLBACK_INVITE, struct.pack("<QQ", newer, HOST), 0)
                route = await asyncio.wait_for(first, 1)
            finally:
                first.cancel()
                await asyncio.gather(first, return_exceptions=True)
        self.assertEqual(route.lobby, LOBBY)
        self.assertFalse(guest.title_join.poll_invite())
        await guest.title_join.cancel_title_route(route)
        self.assertTrue(guest.title_join.poll_invite())
        host.transport.leave()

        def create_replacement(*, access):
            self.platform.members.add(HOST)
            host_api.callbacks.append((_CALLBACK_CREATED, struct.pack("<i4xQ", 1, newer), 25))
            return 25

        fingerprint = "f" * 64
        with patch.object(host_api, "create_lobby", side_effect=create_replacement):
            await host.transport.host(32124, fingerprint=fingerprint, access="invite")
        replacement = await guest.title_join.take_invite()
        self.assertEqual((replacement.lobby, replacement.peer_id, replacement.fingerprint), (newer, HOST, fingerprint))
        await guest.title_join.cancel_title_route(replacement)

    async def test_native_public_protected_lobby_prompts_only_after_the_host_requests_password(self):
        _, host, _ = await self.start(HOST, native_title=True)
        _, guest, mailbox = await self.start(GUEST, native_title=True)
        identity = link.make_server_identity()
        fingerprint = sha256(identity.certificate_pem.encode("utf-8")).hexdigest()
        store = self.enterContext(CampaignStore(self.directory / "campaign"))
        control = self.enterContext(Control(self.directory / "host-run", resident=True))
        authority = service.Host(store, control, BUILD, identity, "127.0.0.1", 0, False, None,
                                 native_backend=None, native_events=False, native_guest=False)
        enrollment = direct_ip.Enrollment(store, identity, BUILD, service.PROTOCOL, {"native_zones": True},
                                          "fixture password", steam_profile=host.transport.peer_profile)
        server = await link.start_host(
            "127.0.0.1", 0, "127.0.0.1", 32123, identity, authority.admit, authority.disconnected,
            on_request=authority.guest_request, enroll=enrollment,
        )
        self.addAsyncCleanup(server.close)
        profile = self.directory / "guest-profile"
        profile.mkdir()
        settings = TitleJoinSettings(self.directory, mailbox, direct_profile=profile,
                                     endpoint_fingerprint=guest.fingerprint_for, native_title=True, timeout=6)
        forms = JoinForms(settings, lambda: "a" * 32, steam=guest.title_join)
        self.addAsyncCleanup(settings.close)
        self.addAsyncCleanup(forms.close)
        async with host.playing(role="host"):
            await host.transport.host(server.address[1], fingerprint=fingerprint, access="public")
            with patch.object(service, "staged_build", return_value=BUILD):
                listing = await forms.open("steam-public")
                self.assertEqual(listing.fields, ())
                page = await forms.handle(listing.focus, {})
                self.assertEqual((page.name, page.focus), ("join-password", "password"))
                self.assertTrue(page.fields[0].password)
                rejected = await forms.handle("connect", {"password": "incorrect"})
                self.assertEqual((rejected.name, rejected.focus), ("join-password", "password"))
                catalogue = await forms.handle("connect", {"password": "fixture password"})
                self.assertEqual((catalogue.name, catalogue.fields), ("join-catalogue", ()))
                self.assertEqual(guest.transport.lobby, LOBBY)
        self.assertEqual(list(mailbox.iterdir()), [])

    async def test_two_steam_guests_create_characters_during_travel_without_profile_images(self):
        _, host, _ = await self.start(HOST, native_title=True)
        identity = link.make_server_identity()
        fingerprint = sha256(identity.certificate_pem.encode("utf-8")).hexdigest()
        campaign = self.directory / "campaign"
        store = self.enterContext(CampaignStore(campaign))
        control = self.enterContext(Control(self.directory / "host-run", resident=True))
        authority = service.Host(store, control, BUILD, identity, "127.0.0.1", 0, False, None,
                                 native_backend=None, native_events=False, native_guest=False)
        enrollment = direct_ip.Enrollment(store, identity, BUILD, service.PROTOCOL, {"native_zones": True}, "",
                                          steam_profile=host.transport.peer_profile)
        authority.transitioning = True
        created = set()
        all_creating = asyncio.Event()
        arrivals = set()
        lost_reply = []
        replayed = []
        creation_calls = []
        checkpoint_revision = []

        def admit(request):
            if request.get("catalog") and request["guest_id"] in created:
                return {"accepted": False, "reason": "guest_already_connected"}
            return authority.admit(request)

        async def handle(guest_id, request):
            if request["action"] == "create-character":
                creation_calls.append(request["name"])
                arrivals.add(guest_id)
                if len(arrivals) == 2 and not all_creating.is_set():
                    store._checkpoint_idle.clear()
                    all_creating.set()
                await asyncio.wait_for(all_creating.wait(), 5)
                before = store.status()["revision"]
                reply = await authority.guest_request(guest_id, request)
                after = store.status()["revision"]
                if reply["ok"] and request["name"] == "Émile":
                    operation = guest_id, request["operation_id"], reply["character"]["character_id"]
                    if not lost_reply:
                        lost_reply.append(operation)
                        raise TimeoutError("The first creation reply was interrupted after saving the character.")
                    self.assertEqual(after, before)
                    replayed.append(operation)
                if reply["ok"]:
                    created.add(guest_id)
                return reply
            return authority.guest_request(guest_id, request)

        server = await link.start_host("127.0.0.1", 0, "127.0.0.1", 32123, identity, admit, authority.disconnected,
                                       on_request=handle, max_game_guests=2, enroll=enrollment)
        self.addAsyncCleanup(server.close)
        generation = "a" * 32
        attempt = "b" * 32
        appearance = "-|-|-|-|-|-|0.12500,0.50000,0.25000,1.00000|-|-|3"
        profile = "kit0|-|1.0000|-|-|-||-"

        async def join_and_create(account, name):
            api, seat, directory = await self.start(account, native_title=True)
            photos = AsyncMock(side_effect=OSError("Steam profile unavailable"))
            settings = TitleJoinSettings(self.directory, directory, direct_profile=directory,
                                         endpoint_fingerprint=seat.fingerprint_for, profile_avatars=photos,
                                         native_title=True, timeout=9)
            self.addAsyncCleanup(settings.close)
            forms = JoinForms(settings, lambda: generation, steam=seat.title_join)
            self.addAsyncCleanup(forms.close)
            api.callbacks.append((_CALLBACK_INVITE, struct.pack("<QQ", LOBBY, HOST), 0))
            await self.ready(seat.title_join.poll_invite)
            catalogue = await forms.open("steam-invite")
            self.assertEqual(catalogue.name, "join-catalogue")
            await forms.handle("new-character", {})
            page = await forms.resume_creator(generation, attempt, GuestCharacter(name, appearance, profile))
            self.assertEqual(page.name, "join-catalogue")
            self.assertIn(name, {choice.label for choice in page.choices}, page.note)
            await asyncio.sleep(0)
            photos.assert_awaited_once_with({str(account)})
            key, = (choice.key for choice in page.choices if choice.label == name)
            await forms.handle(key, {})
            selected = await forms.handle("confirm", {})
            draft_id, _, character = selected.join_settings
            connection = settings.resolve(generation, draft_id, character)
            return connection.details["guest_id"], character

        async with host.playing(role="host"):
            await host.transport.host(server.address[1], fingerprint=fingerprint, access="public")
            # Hold the checkpoint gate after both capture requests reach the host.
            # A save lasting longer than one ordinary request should keep both
            # original catalogues open until the host can write their characters.
            async def release_checkpoint():
                try:
                    await asyncio.wait_for(all_creating.wait(), 5)
                    await asyncio.sleep(.6)
                    state = store.status()
                    self.assertFalse(state["characters"])
                    checkpoint_revision.append(state["revision"])
                finally:
                    store._checkpoint_idle.set()

            with (patch.object(service, "staged_build", return_value=BUILD),
                  patch.object(link, "_ACTION_TIMEOUT", .4)):
                async with asyncio.TaskGroup() as tasks:
                    tasks.create_task(release_checkpoint())
                    first = tasks.create_task(join_and_create(GUEST, "Mara"))
                    second = tasks.create_task(join_and_create(GUEST + 1, "Émile"))
                first, second = first.result(), second.result()
        self.assertNotEqual(first[1], second[1])
        self.assertCountEqual(creation_calls, ["Mara", "Émile", "Émile"])
        self.assertEqual(lost_reply, [(second[0], attempt, second[1])])
        self.assertEqual(replayed, lost_reply)
        self.assertEqual(created, {first[0], second[0]})
        persisted = CampaignStore.read_existing(campaign)
        self.assertEqual(persisted["revision"], checkpoint_revision[0] + 2)
        self.assertEqual(set(persisted["characters"]), {first[1], second[1]})
        for account, name, (guest_id, character) in ((GUEST, "Mara", first), (GUEST + 1, "Émile", second)):
            self.assertEqual(persisted["guests"][guest_id]["steam_account"], str(account))
            self.assertEqual(persisted["characters"][character]["name"], name)
            self.assertEqual(persisted["characters"][character]["guest_id"], guest_id)
            self.assertEqual(persisted["characters"][character]["state"],
                             {"creator_appearance": appearance, "creator_profile": profile})

    async def test_steam_creator_recovers_its_exact_relay_and_creation_receipt(self):
        # Keep the real catalogue idle-timeout path short inside this simulated lobby.
        self.enterContext(patch.object(link, "PEER_IDLE_TIMEOUT", 2.0))
        _, host, _ = await self.start(HOST, native_title=True)
        identity = link.make_server_identity()
        fingerprint = sha256(identity.certificate_pem.encode("utf-8")).hexdigest()
        store = self.enterContext(CampaignStore(self.directory / "creator-campaign"))
        control = self.enterContext(Control(self.directory / "creator-host", resident=True))
        authority = service.Host(store, control, BUILD, identity, "127.0.0.1", 0, False, None,
                                 native_backend=None, native_events=False, native_guest=False)
        enrollment = direct_ip.Enrollment(store, identity, BUILD, service.PROTOCOL, {"native_zones": True},
                                          "fixture password", steam_profile=host.transport.peer_profile)
        guests, creations = {}, {}

        def lose_membership(account):
            seat = guests[account]
            self.platform.members.remove(account)
            left = struct.pack("<QQQI4x", LOBBY, account, account, 2)
            seat.transport._callback(steamworks.LOBBY_CHAT_UPDATE, left, 0)
            self.assertIsNone(seat.transport.lobby)
            self.assertTrue(seat.transport.guest_can_retry(LOBBY))

        async def handle(guest_id, request):
            if request["action"] != "create-character":
                return authority.guest_request(guest_id, request)
            reply = await authority.guest_request(guest_id, request)
            self.assertTrue(reply["ok"])
            entries = creations.setdefault(request["name"], [])
            entries.append((guest_id, request["operation_id"], reply["character"]["character_id"]))
            if request["name"] == "Saved before return" and len(entries) == 1:
                lose_membership(GUEST + 1)
                raise TimeoutError("The old relay closed after the save committed")
            return reply

        server = await link.start_host("127.0.0.1", 0, "127.0.0.1", 32123, identity, authority.admit,
                                       authority.disconnected, on_request=handle, max_game_guests=2,
                                       enroll=enrollment)
        self.addAsyncCleanup(server.close)
        appearance = "-|-|-|-|-|-|0.12500,0.50000,0.25000,1.00000|-|-|3"
        profile = "kit0|-|1.0000|-|-|-||-"
        attempt = "b" * 32

        async with host.playing(role="host"):
            await host.transport.host(server.address[1], fingerprint=fingerprint, access="public")
            with patch.object(service, "staged_build", return_value=BUILD):
                for offset, name in enumerate(("Finished editing", "Saved before return", "Changed lobby",
                                              "Host roster recovered", "Empty roster recovered",
                                              "Unrelated roster recovered")):
                    with self.subTest(name=name):
                        account = GUEST + offset
                        api, seat, mailbox = await self.start(account, native_title=True)
                        guests[account] = seat
                        settings = TitleJoinSettings(self.directory, mailbox, direct_profile=mailbox, native_title=True,
                                                     endpoint_fingerprint=seat.fingerprint_for, timeout=3)
                        self.addAsyncCleanup(settings.close)
                        generation = "a" * 32
                        forms = JoinForms(settings, lambda: generation, steam=seat.title_join)
                        self.addAsyncCleanup(forms.close)
                        api.callbacks.append((_CALLBACK_INVITE, struct.pack("<QQ", LOBBY, HOST), 0))
                        await self.ready(seat.title_join.poll_invite)
                        self.assertEqual((await forms.open("steam-invite")).name, "join-password")
                        connected = await forms.handle("connect", {"password": "fixture password"})
                        self.assertEqual(connected.name, "join-catalogue")
                        previous = seat._route
                        await forms.handle("new-character", {})
                        generation = "c" * 32
                        if offset == 0:
                            # Steam can return a populated roster without this guest
                            # while the owner still resolves and no callback arrives.
                            with patch.object(api, "lobby_owner", return_value=HOST):
                                self.platform.members.remove(account)
                                seat.transport._refresh_roster()
                                self.assertFalse(seat.transport._allowed(HOST))
                                self.assertTrue(seat.title_join.route_available(previous))
                                self.platform.members.add(account)
                                seat.transport._refresh_roster()
                                self.assertTrue(seat.transport._allowed(HOST))
                                self.platform.members.remove(account)
                                await self.ready(lambda: seat.transport.lobby is None, timeout=2)
                            self.assertTrue(seat.transport.guest_can_retry(LOBBY))
                        elif offset == 2:
                            lose_membership(account)
                        elif offset == 3:
                            # The guest's roster can omit the host even when the
                            # host's own connection and Steam owner lookup still work.
                            with patch.object(api, "lobby_members", return_value=(account,)):
                                seat.transport._refresh_roster()
                                self.assertFalse(seat.transport._allowed(HOST))
                                self.assertTrue(seat.title_join.route_available(previous))
                            seat.transport._refresh_roster()
                            self.assertTrue(seat.transport._allowed(HOST))
                            with patch.object(api, "lobby_members", return_value=(account,)):
                                await self.ready(lambda: seat.transport.lobby is None, timeout=2)
                            self.assertTrue(seat.title_join.route_recoverable(previous))
                        elif offset in (4, 5):
                            members = () if offset == 4 else (OUTSIDER,)
                            with (patch.object(api, "lobby_members", return_value=members),
                                  patch("tools.silverfish.steam_transport._GUEST_ROSTER_READ_GRACE", .25)):
                                await self.ready(lambda: seat.transport.lobby is None, timeout=2)
                            self.assertTrue(seat.title_join.route_recoverable(previous))
                        marker = self.platform.metadata[_METADATA_KEY]
                        if offset == 2:
                            self.platform.metadata[_METADATA_KEY] = marker.replace(fingerprint, "f" * 64)
                        try:
                            with patch.object(direct_ip, "connect", wraps=direct_ip.connect) as enroll_again:
                                capture = GuestCharacter(name, appearance, profile)
                                if offset == 0:
                                    build = self.platform.metadata.pop(_BUILD_KEY)
                                    try:
                                        with patch("tools.silverfish.steam_transport._LOBBY_TIMEOUT", .2):
                                            pending = await forms.resume_creator(generation, attempt, capture)
                                        self.assertEqual((pending.name, pending.focus), ("join-catalogue", "retry-create"))
                                        self.assertNotIn(name, creations)
                                        self.assertTrue(seat.transport.guest_can_retry(LOBBY))
                                    finally:
                                        self.platform.metadata[_BUILD_KEY] = build
                                    page = await forms.handle("retry-create", {})
                                else:
                                    page = await forms.resume_creator(generation, attempt, capture)
                                enroll_again.assert_not_awaited()
                            if offset == 2:
                                self.assertEqual(page.name, "join-steam-unavailable")
                                self.assertNotIn(name, creations)
                                self.assertIsNone(seat.transport.lobby)
                                continue
                            self.assertEqual(page.name, "join-catalogue", page.note)
                            self.assertIsNot(seat._route, previous)
                            self.assertEqual((seat._route.lobby, seat._route.peer_id, seat._route.fingerprint),
                                             (LOBBY, HOST, fingerprint))
                            self.assertIn(name, {choice.label for choice in page.choices},
                                          (page.note, len(creations.get(name, ()))))
                            option, = (choice.key for choice in page.choices if choice.label == name)
                            if offset == 0:
                                self.assertEqual((await forms.handle(option, {})).name, "join-confirm")
                                lose_membership(account)
                                build = self.platform.metadata.pop(_BUILD_KEY)
                                try:
                                    with patch("tools.silverfish.steam_transport._LOBBY_TIMEOUT", .2):
                                        back = await forms.handle("back", {})
                                        self.assertEqual((back.name, back.focus), ("join-catalogue", option))
                                        pending = await forms.handle(option, {})
                                    self.assertEqual((pending.name, pending.focus), ("join-catalogue", option))
                                    self.assertTrue(seat.transport.guest_can_retry(LOBBY))
                                finally:
                                    self.platform.metadata[_BUILD_KEY] = build
                            self.assertEqual((await forms.handle(option, {})).name, "join-confirm")
                            selected = await forms.handle("confirm", {})
                            draft, _, character = selected.join_settings
                            connection = settings.resolve(generation, draft, character)
                            self.assertEqual(connection.details["port"], seat._route.port)
                            attempts = 2 if name == "Saved before return" else 1
                            self.assertEqual(creations[name], [(connection.details["guest_id"], attempt, character)] * attempts)
                        finally:
                            self.platform.metadata[_METADATA_KEY] = marker
                            await forms.close(discard_selection=True)
        persisted = CampaignStore.read_existing(self.directory / "creator-campaign")
        self.assertCountEqual((row["name"] for row in persisted["characters"].values()), creations)

    async def test_public_selection_requires_the_same_host_and_public_listing(self):
        _, host, _ = await self.start(HOST, native_title=True)
        guest_api, guest, _ = await self.start(GUEST, native_title=True)
        original, replacement = "e" * 64, "f" * 64
        await host.transport.host(32124, fingerprint=original, access="public")
        saved = self.platform.metadata.copy()
        settings = Mock(spec=TitleJoinSettings)
        settings.connect_native = AsyncMock(return_value=NativeJoinCatalog("c" * 32, (), None, ""))
        forms = JoinForms(settings, lambda: "a" * 32, steam=guest.title_join)
        self.addAsyncCleanup(forms.close)
        key = f"lobby-{LOBBY}"

        for expired in (False, True):
            with self.subTest(expired=expired):
                self.platform.metadata.update(saved)
                listing = await forms.open("steam-public")
                self.assertEqual(listing.focus, key)
                if expired:
                    forms._lobbies_expires = guest.title_join._public_expires = 0
                self.platform.metadata[_METADATA_KEY] = saved[_METADATA_KEY].replace(original, replacement)
                with patch.object(guest_api, "join_lobby", wraps=guest_api.join_lobby) as enter:
                    refreshed = await forms.handle(key, {})
                self.assertEqual(enter.call_count, 0 if expired else 1)
                self.assertEqual((refreshed.name, refreshed.focus, refreshed.note),
                                 ("join-steam-public", key, "This lobby changed. Select it again to join."))
                settings.connect_native.assert_not_awaited()
                self.assertIsNone(guest.transport.lobby)
                self.assertIsNone(guest._route)

        self.platform.metadata[_PUBLIC_KEY] = "0"
        unavailable = await forms.handle(key, {})
        self.assertEqual((unavailable.name, unavailable.focus), ("join-steam-public", "refresh"))
        settings.connect_native.assert_not_awaited()
        self.assertIsNone(guest.transport.lobby)
        with self.assertRaises(SteamLobbyChanged):
            await guest.transport.join(LOBBY)
        settings.connect_native.assert_not_awaited()
        self.assertIsNone(guest.transport.lobby)
        self.assertNotIn(GUEST, self.platform.members)

        self.platform.metadata.update(saved)
        await forms.handle("refresh", {})
        catalogue = await forms.handle(key, {})
        self.assertEqual((catalogue.name, catalogue.fields), ("join-catalogue", ()))
        settings.connect_native.assert_awaited_once()
        self.assertEqual(settings.connect_native.await_args.args[-2:], ("", original))

    async def test_guest_transport_loss_reopens_catalogue_and_admits_a_fresh_runtime(self):
        idle_timeout = 3.5
        self.enterContext(patch.object(link, "PEER_IDLE_TIMEOUT", idle_timeout))
        _, host, _ = await self.start(HOST, native_title=True)
        _, guest, mailbox = await self.start(GUEST, native_title=True)
        identity = link.make_server_identity()
        fingerprint = sha256(identity.certificate_pem.encode("utf-8")).hexdigest()
        campaign = self.directory / "campaign"
        store = self.enterContext(CampaignStore(campaign))
        control = self.enterContext(Control(self.directory / "host-run", resident=True))
        authority = MultiHost(store, control, BUILD, identity, "127.0.0.1", 0, False, None, max_guests=3,
                              native_backend="cpp", native_events=True, native_guest=True, verify_native_roster=True,
                              persist_native_guest=True, native_profile=object())
        authority.observe_host_frame(native_census(1, map_name=OBSERVATORY))
        enrollment = direct_ip.Enrollment(store, identity, BUILD, service.PROTOCOL, {"native_zones": True}, "",
                                          steam_profile=host.transport.peer_profile)
        server = await link.start_host(
            "127.0.0.1", 0, "127.0.0.1", 32123, identity,
            authority.admit, authority.disconnected, on_request=authority.guest_request, enroll=enrollment,
        )
        self.addAsyncCleanup(server.close)
        authority.relay = server
        gameplay = await link.start_client()
        self.addAsyncCleanup(gameplay.close)
        settings = TitleJoinSettings(self.directory, mailbox, direct_profile=mailbox,
                                     endpoint_fingerprint=guest.fingerprint_for, native_title=True)
        generation = "a" * 32
        settings.begin_native(generation)
        self.addAsyncCleanup(settings.close)
        with patch.object(service, "staged_build", return_value=BUILD):
            async with host.playing(role="host"):
                await host.transport.host(server.address[1], fingerprint=fingerprint, access="public")
                await guest.title_join.public_lobbies()
                route = await guest.title_join.open_lobby(LOBBY)
                initial = await settings.connect_native(generation, route.host, str(route.port), "", fingerprint)
                self.assertEqual(initial.characters, ())
                guest_id, = CampaignStore.read_existing(campaign)["guests"]
                character = store.create_linked_character(guest_id, "Returning Scout", "a" * 32)["character_id"]
                populated = await settings.connect_native(generation, route.host, str(route.port), "", fingerprint)
                invite = settings.resolve(generation, populated.import_id, character).session(character)
                player = service.Client(Mock(), gameplay, invite, Mock(), allowed_maps=frozenset({OBSERVATORY}))
                self.assertEqual((await player.connect())["character_id"], character)
                self.assertTrue(server.connected(guest_id))
                authority.observe_host_frame(native_census(2, native_connection(1), map_name=OBSERVATORY))
                original = authority.members.observe(authority.last_game).assignment
                authority.members.mark_ready(guest_id, original)
                lease_id = authority.members.get(guest_id).lease_id
                previous_endpoint = server.guest_endpoint(guest_id)
                revision = store.status()["revision"]
                lost = gameplay._protocol
                self.enterContext(patch.object(lost, "datagram_received", return_value=None))
                self.enterContext(patch.object(lost._transport, "sendto", return_value=None))
                # Opening the list must succeed while the host still has the old game link.
                self.assertTrue(server.connected(guest_id))
                opened = await settings.connect_native(generation, route.host, str(route.port), "", fingerprint)
                self.assertEqual(opened.characters, ((character, "Returning Scout"),))
                self.assertTrue(server.connected(guest_id))
                self.assertEqual(server.guest_endpoint(guest_id), previous_endpoint)
                # QUIC invalidates the link before the host callback reserves the campaign lease.
                def disconnect_settled():
                    member = authority.members.get(guest_id)
                    return not server.connected(guest_id) and member is not None and member.disconnected_at is not None

                await self.ready(disconnect_settled, timeout=idle_timeout + 1)
                self.assertEqual(store.status()["revision"], revision)
                self.assertFalse(authority.stopping)
                reserved, = store.status()["leases"]
                self.assertEqual((reserved["character_id"], reserved["state"]), (character, "reserved"))
                self.assertEqual((host.transport.lobby, guest.transport.lobby), (LOBBY, LOBBY))

                replacement = await link.start_client()
                self.addAsyncCleanup(replacement.close)
                self.assertNotEqual(replacement.runtime_id, gameplay.runtime_id)
                selected = settings.resolve(generation, opened.import_id, character).session(character)
                returning = service.Client(Mock(), replacement, selected, Mock(), allowed_maps=frozenset({OBSERVATORY}))
                member = authority.members.get(guest_id)
                authority.last_game[runtime.NATIVE_RESIDENT_HOST_STATUS] = True
                await authority._release_replaced_game_route(server, member)
                self.assertEqual(server.guest_endpoint(guest_id), previous_endpoint)
                join = asyncio.create_task(returning.connect(queue=True))
                try:
                    await self.ready(lambda: guest_id in authority.guest_runtime_replacements)
                    self.assertFalse(join.done())
                    await authority._release_replaced_game_route(server, member)
                    self.assertEqual(server.guest_endpoint(guest_id), previous_endpoint)
                    exact_save = "c" * 32
                    retained_frame = dict(authority.last_game, save_scope=exact_save,
                                          native_guest_save_retention=True,
                                          native_guest_save_members={original.pawn: {"state": "bound", "pawn": original.pawn}})
                    authority.last_game = retained_frame

                    async def retain(action, pawn, owner, *, timeout):
                        self.assertEqual((action, pawn, owner, timeout),
                                         ("native-guest-save-retain", original.pawn, character, 1))
                        if bridge.command.await_count == 1:
                            nonce = "d" * 32
                            raw = (f"native-resident-host-reply\t1\t{nonce}\t{action}\t2\terror\t{exact_save}\t"
                                   "The native host save receipt was unavailable\n")
                            return runtime.Bridge._local_resident_lifecycle_reply(raw, (nonce, action, pawn, owner))
                        return dict(retained_frame, sequence=3)

                    bridge = Mock(command=AsyncMock(side_effect=retain))
                    await authority.retain_disconnected_guest(bridge, guest_id, character, original.pawn)
                    await authority.retain_disconnected_guest(bridge, guest_id, character, original.pawn)
                    bridge.command.assert_awaited_once()
                    await authority._release_replaced_game_route(server, member)
                    self.assertEqual(server.guest_endpoint(guest_id), previous_endpoint)
                    authority.last_game = dict(retained_frame, sequence=3)
                    await authority.retain_disconnected_guest(bridge, guest_id, character, original.pawn)
                    self.assertEqual(bridge.command.await_count, 2)
                    self.assertEqual(authority.pending_guest_saves[character][0], original.pawn)
                    await authority._release_replaced_game_route(server, member)
                    self.assertIsNone(server.guest_endpoint(guest_id))
                    self.assertFalse(join.done())
                    same_runtime = dict(selected, runtime_id=gameplay.runtime_id)
                    self.assertEqual(authority.admit(same_runtime), {
                        "accepted": False, "reason": service.NATIVE_RUNTIME_RETIRING,
                    })

                    authority.observe_host_frame(native_census(4, map_name=OBSERVATORY))
                    self.assertEqual(authority.members.observe(authority.last_game).state, "idle")
                    result = await asyncio.wait_for(join, 6)
                finally:
                    if not join.done():
                        join.cancel()
                        await asyncio.gather(join, return_exceptions=True)
                self.assertEqual((result["character_id"], result["resumed"], returning.host_session),
                                 (character, True, control.generation))
                self.assertEqual(authority.members.get(guest_id).lease_id, lease_id)
                self.assertNotEqual(server.guest_endpoint(guest_id), previous_endpoint)
                self.assertTrue(server.connected(guest_id))
                authority.observe_host_frame(native_census(5, native_connection(2), map_name=OBSERVATORY))
                rebound = authority.members.observe(authority.last_game).assignment
                self.assertEqual((rebound.character_id, rebound.connection_id), (character, "c2"))
                self.assertNotEqual(rebound.pawn, original.pawn)
                self.assertEqual(store.status()["revision"], revision)
                self.assertFalse(authority.stopping)

    async def test_public_lobby_reopens_the_same_campaign_after_a_host_interruption(self):
        host_api, host, _ = await self.start(HOST, native_title=True)
        guest_api, guest, _ = await self.start(GUEST, native_title=True)
        campaign = self.directory / "campaign"
        profile = self.directory / "guest-profile"
        profile.mkdir()
        identity = direct_ip.resident_host_identity(self.directory, campaign)
        fingerprint = sha256(identity.certificate_pem.encode("utf-8")).hexdigest()

        @asynccontextmanager
        async def public_host(lobby):
            def create_lobby(*, access):
                host_api.lobby_access = access
                self.platform.members.add(HOST)
                host_api.callbacks.append((_CALLBACK_CREATED, struct.pack("<i4xQ", 1, lobby), 25))
                return 25

            recovered_identity = direct_ip.resident_host_identity(self.directory, campaign)
            self.assertEqual(recovered_identity.certificate_pem, identity.certificate_pem)
            with CampaignStore(campaign) as store, Control(self.directory / "host-run", resident=True) as control:
                authority = service.Host(store, control, BUILD, recovered_identity, "127.0.0.1", 0, False, None,
                                         native_backend=None, native_events=False, native_guest=False)
                authority.last_game = {"state": "hosting", "map": OBSERVATORY}
                authority.last_seen = time.monotonic()
                enrollment = direct_ip.Enrollment(store, recovered_identity, BUILD, service.PROTOCOL,
                                                  {"native_zones": True}, "", steam_profile=host.transport.peer_profile)
                server = await link.start_host("127.0.0.1", 0, "127.0.0.1", 32123, recovered_identity,
                                               authority.admit, authority.disconnected,
                                               on_request=authority.guest_request, enroll=enrollment)
                async with host.playing(role="host"):
                    try:
                        with (patch.object(host_api, "create_lobby", side_effect=create_lobby),
                              patch.object(guest_api, "list_lobbies", side_effect=lambda count: (lobby,) if count else ())):
                            await host.transport.host(server.address[1], fingerprint=fingerprint, access="public")
                            self.assertEqual(host_api.lobby_access, "public")
                            yield server, store, control.generation
                    finally:
                        await server.close()

        async def enroll(lobby):
            row, = await guest.title_join.public_lobbies()
            self.assertEqual((row.lobby, row.compatible), (lobby, True))
            route = await guest.title_join.open_lobby(lobby)
            self.assertEqual(route.fingerprint, fingerprint)
            connection = await direct_ip.connect(profile, route.host, route.port, "", BUILD, service.PROTOCOL,
                                                 verified_fingerprint=route.fingerprint, require_trust=True)
            return route, connection

        async with AsyncExitStack() as guest_scope:
            stop_reason = None
            reopened = LOBBY + 1
            async with public_host(LOBBY) as (server, store, generation):
                route, connection = await enroll(LOBBY)
                # An accepted invitation can arrive after the current title has
                # authenticated the campaign but before it hands off to gameplay.
                guest_api.callbacks.append((_CALLBACK_INVITE, struct.pack("<QQ", reopened, HOST), 0))
                await self.ready(lambda: not guest.transport.pending_invites.empty())
                await guest_scope.enter_async_context(guest.playing(
                    route.host, route.port, role="guest", guest_stop_reason=lambda: stop_reason))
                created = await service._character_catalog(connection.session(), "Public Scout", "d" * 32)
                self.assertTrue(created["ok"], created)
                character = created["character"]
                guest_id = connection.details["guest_id"]
                campaign_id = store.status()["campaign_id"]
                transport = await link.start_client()
                try:
                    player = service.Client(Mock(), transport, connection.session(character["character_id"]), Mock(),
                                            allowed_maps=frozenset({OBSERVATORY}))
                    joined = await player.connect()
                    self.assertEqual(joined["character_id"], character["character_id"])
                    checkpoint = store.checkpoint({"map": OBSERVATORY}, {})
                    self.assertEqual(await server.announce_session_end(generation, checkpoint, recovery=True), 1)
                    self.assertTrue(player.check_host_end())
                    stop_reason = player.session_stop_reason
                    self.assertEqual(stop_reason, "host_session_interrupted")
                finally:
                    await transport.close()

            # The encrypted session has ended, but Steam still reports the old lobby.
            self.assertEqual(guest.transport.lobby, LOBBY)
            self.assertFalse(guest.title_join.poll_invite())
            self.assertFalse(guest.transport.pending_invites.empty())
            guest_api.callbacks.append((_CALLBACK_INVITE, struct.pack("<QQ", LOBBY, HOST), 0))
            await self.ready(lambda: guest.transport.pending_invites.qsize() == 2)
            with patch.object(steam_session, "time", wraps=time) as clock:
                clock.monotonic.return_value = time.monotonic() + service.DEFAULT_RECONNECT_GRACE
                await guest_scope.aclose()
                self.assertTrue(guest.title_join.poll_invite())
            self.assertIn(LOBBY, guest_api.left)
            async with public_host(reopened) as (server, store, generation):
                next_route = await guest.title_join.take_invite()
                self.assertEqual((next_route.lobby, next_route.fingerprint), (reopened, fingerprint))
                connection = await direct_ip.connect(profile, next_route.host, next_route.port, "", BUILD,
                                                     service.PROTOCOL, verified_fingerprint=next_route.fingerprint,
                                                     require_trust=True)
                async with guest.playing(next_route.host, next_route.port, role="guest"):
                    self.assertEqual((store.status()["campaign_id"], store.status()["revision"]),
                                     (campaign_id, checkpoint))
                    self.assertEqual(connection.details["guest_id"], guest_id)
                    catalog = await service._character_catalog(connection.session(), None, None)
                    self.assertEqual(catalog["characters"], [character])
                    transport = await link.start_client()
                    try:
                        player = service.Client(Mock(), transport, connection.session(character["character_id"]), Mock(),
                                                allowed_maps=frozenset({OBSERVATORY}))
                        joined = await player.connect()
                        self.assertEqual((joined["character_id"], player.host_session),
                                         (character["character_id"], generation))
                        self.assertTrue(server.connected(guest_id))
                    finally:
                        await transport.close()

    async def test_native_guest_can_use_a_same_lobby_invite_after_reconnect_timeout(self):
        _, host, _ = await self.start(HOST, native_title=True)
        guest_api, guest, _ = await self.start(GUEST, native_title=True)
        fingerprint = "e" * 64
        await host.transport.host(32124, fingerprint=fingerprint, access="invite")
        callback = (_CALLBACK_INVITE, struct.pack("<QQ", LOBBY, HOST), 0)
        for reason, closed in ((native_session_exit.HOST_UNREACHABLE, False),
                               (native_session_exit.HOST_UNREACHABLE, True),
                               (native_session_exit.GUEST_TITLE_RETRY_EXHAUSTED, False),
                               (native_session_exit.GUEST_TITLE_RETRY_EXHAUSTED, True),
                               (native_session_exit.HOST_INTERRUPTED, False), ("guest_left", False)):
            with self.subTest(reason=reason, closed=closed):
                guest_api.callbacks.append(callback)
                await self.ready(guest.title_join.poll_invite)
                route = await guest.title_join.take_invite()
                async with guest.playing(route.host, route.port, role="guest", guest_stop_reason=lambda: reason):
                    guest_api.callbacks.append(callback)
                    await self.ready(lambda: not guest_api.callbacks)
                    self.assertFalse(guest.title_join.poll_invite())
                    self.assertEqual(guest.transport.lobby, LOBBY)
                    if closed:
                        with patch.object(guest_api, "lobby_members", return_value={GUEST}):
                            guest_api.callbacks.append(
                                (steamworks.LOBBY_CHAT_UPDATE, struct.pack("<QQQI4x", LOBBY, HOST, HOST, 2), 0)
                            )
                            await self.ready(lambda: guest.transport.lobby is None)
                self.assertEqual(host.transport.lobby, LOBBY)
                if reason in native_session_exit.GUEST_REJOIN_REASONS and not closed:
                    self.assertTrue(guest.title_join.poll_invite())
                    retry = await guest.title_join.take_invite()
                    self.assertEqual((retry.lobby, retry.fingerprint, retry.peer_id), (LOBBY, fingerprint, HOST))
                    self.assertIsNot(retry, route)
                    await guest.title_join.cancel_title_route(retry)
                else:
                    self.assertFalse(guest.title_join.poll_invite())

    async def test_orderly_steam_guest_exit_keeps_an_invite_to_a_different_lobby(self):
        host_api, host, _ = await self.start(HOST, native_title=True)
        guest_api, guest, _ = await self.start(GUEST, native_title=True)
        await host.transport.host(32124, fingerprint="e" * 64, access="invite")
        original_invite = (_CALLBACK_INVITE, struct.pack("<QQ", LOBBY, HOST), 0)
        guest_api.callbacks.append(original_invite)
        await self.ready(guest.title_join.poll_invite)
        original = await guest.title_join.take_invite()

        replacement = LOBBY + 1
        async with guest.playing(original.host, original.port, role="guest", guest_stop_reason=lambda: "guest_left"):
            guest_api.callbacks.extend((
                (_CALLBACK_INVITE, struct.pack("<QQ", replacement, HOST), 0),
                original_invite,
            ))
            await self.ready(lambda: guest.transport.pending_invites.qsize() == 2)
            self.assertFalse(guest.title_join.poll_invite())
            self.assertEqual(guest.transport.lobby, LOBBY)

        self.assertIsNone(guest.transport.lobby)
        self.assertEqual(host.transport.lobby, LOBBY)
        self.assertTrue(guest.title_join.poll_invite())
        host.transport.leave()

        def create_replacement(*, access):
            self.platform.members.add(HOST)
            host_api.callbacks.append((_CALLBACK_CREATED, struct.pack("<i4xQ", 1, replacement), 25))
            return 25

        fingerprint = "f" * 64
        with patch.object(host_api, "create_lobby", side_effect=create_replacement):
            await host.transport.host(32124, fingerprint=fingerprint, access="invite")
        route = await guest.title_join.take_invite()
        self.assertEqual((route.lobby, route.fingerprint, route.peer_id), (replacement, fingerprint, HOST))
        await guest.title_join.cancel_title_route(route)

    async def test_failed_invite_retry_keeps_same_lobby_campaign_until_rejoin(self):
        _, host, _ = await self.start(HOST, native_title=True)
        guest_api, guest, _ = await self.start(GUEST, native_title=True)
        fingerprint = "e" * 64
        await host.transport.host(32124, fingerprint=fingerprint, access="invite")
        callback = (_CALLBACK_INVITE, struct.pack("<QQ", LOBBY, HOST), 0)

        async def receive_invite():
            guest_api.callbacks.append(callback)
            await self.ready(guest.title_join.poll_invite)

        await receive_invite()
        route = await guest.title_join.take_invite()
        async with guest.playing(route.host, route.port, role="guest",
                                 guest_stop_reason=lambda: native_session_exit.HOST_UNREACHABLE):
            guest_api.callbacks.append(callback)
            await self.ready(lambda: not guest.transport.pending_invites.empty())
        self.assertTrue(guest.title_join.poll_invite())

        with patch.object(guest_api, "join_lobby", return_value=0):
            with self.assertRaisesRegex(SteamTransportError, "could not start"):
                await guest.title_join.take_invite()
        self.assertIsNone(guest.transport.lobby)
        self.assertEqual(host.transport.lobby, LOBBY)

        await receive_invite()
        draft = await guest.title_join.take_invite()
        await guest.title_join.cancel_title_route(draft)

        marker = self.platform.metadata[_METADATA_KEY]
        self.platform.metadata[_METADATA_KEY] = f"1:{HOST}:{'f' * 64}"
        await receive_invite()
        with self.assertRaises(SteamLobbyChanged):
            await guest.title_join.take_invite()
        self.assertIsNone(guest.transport.lobby)

        self.platform.metadata[_METADATA_KEY] = marker
        await receive_invite()
        recovered = await guest.title_join.take_invite()
        self.assertEqual((recovered.lobby, recovered.peer_id, recovered.fingerprint), (LOBBY, HOST, fingerprint))
        await guest.title_join.cancel_title_route(recovered)

    async def test_native_public_back_restores_the_listing_without_waiting_for_steam(self):
        _, host, _ = await self.start(HOST, native_title=True)
        _, guest, _ = await self.start(GUEST, native_title=True)
        await host.transport.host(32124, fingerprint="e" * 64, access="public")
        settings = Mock(spec=TitleJoinSettings)
        settings.connect_native = AsyncMock(
            return_value=NativeJoinCatalog("c" * 32, (("b" * 32, "Test Character"),), None, "")
        )
        forms = JoinForms(settings, lambda: "a" * 32, steam=guest.title_join)
        self.addAsyncCleanup(forms.close)
        lobby_key = f"lobby-{LOBBY}"
        await forms.open("steam-public")
        self.assertEqual((await forms.handle(lobby_key, {})).name, "join-catalogue")
        self.assertEqual(guest.transport.lobby, LOBBY)

        original_search = guest.title_join.public_lobbies
        with patch.object(guest.title_join, "public_lobbies", new_callable=AsyncMock) as search:
            search.side_effect = AssertionError("Back must work while a Steam search is unavailable")
            listing = await forms.handle("back", {})
            search.assert_not_awaited()
            self.assertEqual((listing.name, listing.focus), ("join-steam-public", lobby_key))
            self.assertIsNone(guest.transport.lobby)
            self.assertIsNone(guest._route)
            self.assertEqual(host.transport.lobby, LOBBY)

            search.side_effect = OSError("Steam search failed")
            unavailable = await forms.handle(lobby_key, {})
            self.assertEqual((unavailable.name, unavailable.focus), ("join-steam-public", "refresh"))
            self.assertIn(lobby_key, {item.key for item in unavailable.choices})
            self.assertIn("Showing previous results", unavailable.note)
            settings.connect_native.assert_awaited_once()
            self.assertIsNone(guest.transport.lobby)
            search.reset_mock()

            search.side_effect = original_search
            self.assertEqual((await forms.handle(lobby_key, {})).name, "join-catalogue")
            search.assert_awaited_once_with()
            listing = await forms.handle("back", {})
            self.assertEqual(listing.focus, lobby_key)
            search.assert_awaited_once_with()
            live_listing = await original_search()
            search.side_effect = None
            search.return_value = (replace(live_listing[0], fingerprint="f" * 64),)
            changed = await forms.handle(lobby_key, {})
            self.assertEqual(changed.name, "join-steam-public")
            self.assertIn("This lobby changed", changed.note)
        self.assertEqual(settings.connect_native.await_count, 2)
        self.assertIsNone(guest.transport.lobby)

    async def test_initial_steam_catalogue_recovers_only_the_same_lobby_identity(self):
        _, host, _ = await self.start(HOST, native_title=True)
        guest_api, guest, mailbox = await self.start(GUEST, native_title=True)
        identity = link.make_server_identity()
        fingerprint = sha256(identity.certificate_pem.encode("utf-8")).hexdigest()
        store = self.enterContext(CampaignStore(self.directory / "catalogue-recovery"))
        control = self.enterContext(Control(self.directory / "catalogue-host", resident=True))
        authority = service.Host(store, control, BUILD, identity, "127.0.0.1", 0, False, None,
                                 native_backend=None, native_events=False, native_guest=False)
        enrollment = direct_ip.Enrollment(store, identity, BUILD, service.PROTOCOL, {"native_zones": True},
                                          "", steam_profile=host.transport.peer_profile)
        server = await link.start_host("127.0.0.1", 0, "127.0.0.1", 32123, identity, authority.admit,
                                       authority.disconnected, on_request=authority.guest_request, enroll=enrollment)
        self.addAsyncCleanup(server.close)
        profile = self.directory / "catalogue-guest"
        saved = profile / "Saved"
        saved.mkdir(parents=True)
        generation = "a" * 32
        with patch.object(runtime, "private_native_stage", return_value=False):
            _, settings = embedded_startup._resident_direct_join_plan(
                self.directory, profile, mailbox, saved, False, available={}, steam=guest, native_title=True,
            )
        self.addAsyncCleanup(settings.close)
        forms = JoinForms(settings, lambda: generation, steam=guest.title_join)
        self.addAsyncCleanup(forms.close)
        connect = settings.connect_native
        join_lobby = guest_api.join_lobby
        lobby_key = f"lobby-{LOBBY}"
        async with host.playing(role="host"):
            await host.transport.host(server.address[1], fingerprint=fingerprint, access="public")
            for phase in ("lost-reply", "closed-after-reply", "retry-after-delay", "changed-certificate"):
                with self.subTest(phase=phase):
                    await forms.open("steam-public")
                    routes = []
                    delayed = False
                    marker = self.platform.metadata[_METADATA_KEY]

                    def join_after_delay(lobby):
                        nonlocal delayed
                        if routes and phase == "retry-after-delay" and not delayed:
                            delayed = True
                            return 0
                        return join_lobby(lobby)

                    async def observe_lookup(offer, address, port, password, certificate):
                        route = guest._route
                        routes.append(route)
                        self.assertEqual((offer, address, port, password, certificate),
                                         (generation, route.host, str(route.port), "", fingerprint))
                        if len(routes) > 1:
                            return await connect(offer, address, port, password, certificate)
                        result = (await connect(offer, address, port, password, certificate)
                                  if phase == "closed-after-reply" else None)
                        self.platform.members.remove(GUEST)
                        guest.transport._callback(
                            steamworks.LOBBY_CHAT_UPDATE, struct.pack("<QQQI4x", LOBBY, GUEST, GUEST, 2), 0,
                        )
                        self.assertIsNone(guest.transport.lobby)
                        self.assertTrue(guest.transport.guest_can_retry(LOBBY))
                        if phase == "changed-certificate":
                            self.platform.metadata[_METADATA_KEY] = f"1:{HOST}:{'f' * 64}"
                        if result is not None:
                            return result
                        raise _DraftError("catalog_unavailable")

                    try:
                        with (patch.object(service, "staged_build", return_value=BUILD),
                              patch.object(service, "guest_engine_options", return_value={}),
                              patch.object(settings, "connect_native", side_effect=observe_lookup),
                              patch.object(guest_api, "join_lobby", side_effect=join_after_delay)):
                            page = await forms.handle(lobby_key, {})
                            if phase == "retry-after-delay":
                                self.assertEqual((page.name, page.focus), ("join-steam-retry", "connect"))
                                self.assertEqual(len(routes), 1)
                                page = await forms.handle("connect", {})
                        if phase == "changed-certificate":
                            self.assertEqual(page.name, "join-steam-public")
                            self.assertEqual(len(routes), 1)
                            self.assertIsNone(guest.transport.lobby)
                            self.assertNotIn(lobby_key, {choice.key for choice in page.choices})
                        else:
                            self.assertEqual((page.name, page.fields), ("join-catalogue", ()), page.note)
                            previous, recovered = routes
                            self.assertIsNot(previous, recovered)
                            self.assertEqual((recovered.lobby, recovered.peer_id, recovered.fingerprint),
                                             (LOBBY, HOST, fingerprint))
                        self.assertEqual(host.transport.lobby, LOBBY)
                    finally:
                        self.platform.metadata[_METADATA_KEY] = marker
                        await forms.close()

    async def test_native_public_refresh_follows_the_current_page(self):
        _, host, _ = await self.start(HOST, native_title=True)
        _, guest, _ = await self.start(GUEST, native_title=True)
        await host.transport.host(32124, fingerprint="e" * 64, access="public")
        forms = JoinForms(Mock(spec=TitleJoinSettings), lambda: "a" * 32, steam=guest.title_join)
        self.addAsyncCleanup(forms.close)
        original, = await guest.title_join.public_lobbies()
        listings = tuple(replace(original, lobby=LOBBY + i) for i in range(16))
        anchor = f"lobby-{listings[7].lobby}"

        with patch.object(guest.title_join, "public_lobbies", new_callable=AsyncMock) as search:
            search.return_value = listings
            first = await forms.open("steam-public")
            self.assertEqual(first.heading, "Public Steam Lobbies (1/3)")
            self.assertEqual((await forms.handle("next", {})).focus, anchor)
            self.assertEqual((await forms.handle("refresh", {})).focus, anchor)

            search.return_value = (*listings[:7], *listings[8:], listings[7])
            moved = await forms.handle("refresh", {})
            self.assertEqual(moved.focus, anchor)
            self.assertEqual(moved.heading, "Public Steam Lobbies (3/3)")
            self.assertIn("previous", {item.key for item in moved.choices})
            self.assertNotIn("next", {item.key for item in moved.choices})

            search.return_value = listings[:6]
            shrunk = await forms.handle("refresh", {})
            self.assertEqual(shrunk.focus, f"lobby-{LOBBY}")
            self.assertEqual(shrunk.heading, "Public Steam Lobbies")
            self.assertNotIn("previous", {item.key for item in shrunk.choices})

            forms._lobbies_expires = 0
            search.return_value = listings[1:6]
            vanished = await forms.handle(shrunk.focus, {})
            self.assertEqual(vanished.focus, "refresh")
            self.assertIn("no longer available", vanished.note)
            self.assertNotIn(shrunk.focus, {item.key for item in vanished.choices})

    async def test_native_public_browser_recovers_when_a_selected_lobby_closes(self):
        _, host, _ = await self.start(HOST, native_title=True)
        guest_api, guest, _ = await self.start(GUEST, native_title=True)
        await host.transport.host(32124, fingerprint="e" * 64, access="public")
        settings = Mock(spec=TitleJoinSettings)
        character = "b" * 32
        settings.connect_native = AsyncMock(
            return_value=NativeJoinCatalog("c" * 32, ((character, "Public Scout"),), None, "")
        )
        forms = JoinForms(settings, lambda: "a" * 32, steam=guest.title_join)
        self.addAsyncCleanup(forms.close)
        lobby_key = f"lobby-{LOBBY}"
        listing = await forms.open("steam-public")
        self.assertEqual(listing.focus, lobby_key)
        marker = self.platform.metadata[_PUBLIC_KEY]

        def close_during_join(lobby):
            del self.platform.metadata[_PUBLIC_KEY]
            guest_api.callbacks.append((_CALLBACK_ENTER, struct.pack("<QIB3xI4x", lobby, 0, 0, 2), 26))
            return 26

        with patch.object(guest_api, "join_lobby", side_effect=close_during_join):
            unavailable = await forms.handle(lobby_key, {})
        self.assertEqual((unavailable.name, unavailable.focus), ("join-steam-public", "refresh"))
        self.assertNotIn(lobby_key, {item.key for item in unavailable.choices})
        self.assertIsNone(guest.transport.lobby)
        settings.connect_native.assert_not_awaited()

        for action in ("back", "confirm"):
            with self.subTest(action=action):
                self.platform.metadata[_PUBLIC_KEY] = marker
                await forms.handle("refresh", {})
                catalogue = await forms.handle(lobby_key, {})
                self.assertEqual((catalogue.name, catalogue.fields), ("join-catalogue", ()))
                self.assertEqual((await forms.handle(f"character-{character}", {})).name, "join-confirm")
                guest.transport.leave()
                del self.platform.metadata[_PUBLIC_KEY]
                with patch.object(guest.title_join, "public_lobbies", new_callable=AsyncMock) as search:
                    unavailable = await forms.handle(action, {})
                    search.assert_not_awaited()
                self.assertEqual((unavailable.name, unavailable.focus), ("join-steam-public", "refresh"))
                self.assertIn("This Steam lobby is no longer available", unavailable.note)
                self.assertNotIn(lobby_key, {item.key for item in unavailable.choices})
                self.assertIsNone(guest._route)
        self.assertEqual(settings.disarm_native.call_count, 2)
        self.assertEqual(settings.connect_native.await_count, 2)

    async def test_running_steam_guest_recovers_its_existing_link_after_losing_membership(self):
        host_api, host, _ = await self.start(HOST, native_title=True)
        guest_api, guest, _ = await self.start(GUEST, native_title=True)
        identity = link.make_server_identity()
        fingerprint = sha256(identity.certificate_pem.encode()).hexdigest()
        loop = asyncio.get_running_loop()
        host_game, host_packets = await loop.create_datagram_endpoint(Inbox, local_addr=("127.0.0.1", 0))
        guest_game, guest_packets = await loop.create_datagram_endpoint(Inbox, local_addr=("127.0.0.1", 0))
        self.addCleanup(host_game.close)
        self.addCleanup(guest_game.close)
        admit = Mock(return_value={"accepted": True, "character_id": "fixture-character"})
        handle_request = Mock(side_effect=lambda member, _: {"member": member})
        server = await link.start_host("127.0.0.1", 0, *host_game.get_extra_info("sockname"), identity, admit,
                                       on_request=handle_request)
        wire = await link.start_client()
        self.addAsyncCleanup(server.close)
        self.addAsyncCleanup(wire.close)
        await host.transport.host(server.address[1], fingerprint=fingerprint, access="public")
        await guest.title_join.public_lobbies()
        route = await guest.title_join.open_lobby(LOBBY)
        request = {"guest_id": "fixture-guest", "credential": "x" * 32, "character_id": "fixture-character",
                   "protocol_version": service.PROTOCOL, "game_build": BUILD}
        stop_reason = None

        def membership_lost(change=2):
            self.platform.members.remove(GUEST)
            event = (steamworks.LOBBY_CHAT_UPDATE, struct.pack("<QQQI4x", LOBBY, GUEST, GUEST, change), 0)
            host_api.callbacks.append(event)
            guest_api.callbacks.append(event)

        original_relay = guest.transport._guest

        @asynccontextmanager
        async def initial_capture(*_):
            # The real capture awaits its first adapter-counter sample before yielding.
            self.platform.members.remove(GUEST)
            guest.transport._callback(
                steamworks.LOBBY_CHAT_UPDATE,
                struct.pack("<QQQI4x", LOBBY, GUEST, GUEST, 4),
                0,
            )
            self.assertIsNone(guest.transport.lobby)
            self.assertIs(guest.transport._guest, original_relay)
            self.assertFalse(guest.guest_relay_closed(route))
            await self.ready(lambda: guest.transport.lobby == LOBBY and guest.transport._allowed(HOST))
            yield

        with patch.object(steam_session.steam_network_report, "capture", initial_capture):
            async with guest.playing(route.host, route.port, role="guest", guest_stop_reason=lambda: stop_reason):
                self.assertTrue((await wire.connect(route.host, route.port, identity.certificate_pem,
                                                    request))["accepted"])
                original_protocol = wire._protocol
                self.assertIs(guest.transport._guest, original_relay)
                original_game_endpoint = server.guest_endpoint(request["guest_id"])
                guest_game.sendto(b"before", wire.address)
                self.assertEqual(await host_packets.receive(), (b"before", original_game_endpoint))
                self.assertTrue(host.transport._host_flows)

                # Complete the existing Steam call only after both roster
                # handlers have seen the loss and the host has closed its socket.
                with (patch.object(guest_api, "join_lobby", side_effect=(26, 27, 28)) as rejoin,
                      patch("tools.silverfish.steam_transport._LOBBY_RETRY_INTERVAL", .02)):
                    membership_lost(change=4)
                    await self.ready(lambda: rejoin.called and not host.transport._host_flows)
                    self.assertFalse(guest.guest_relay_closed(route))
                    self.assertIs(guest.transport._guest, original_relay)
                    self.assertIsNone(guest.transport.lobby)
                    action = {"action": "test-connection"}
                    async with asyncio.TaskGroup() as inflight:
                        reply = inflight.create_task(wire.request(action))
                        await asyncio.sleep(0)
                        handle_request.assert_not_called()
                        guest_api.completed_lobbies[26] = _CALLBACK_ENTER, b"", 26
                        await self.ready(lambda: rejoin.call_count == 2 or guest.guest_relay_closed(route))
                        self.assertFalse(guest.guest_relay_closed(route))
                        self.assertIs(guest.transport._guest, original_relay)
                        guest_api.callbacks.append((_CALLBACK_ENTER, struct.pack("<QIB3xI4x", 0, 0, 0, 5), 27))
                        await self.ready(lambda: rejoin.call_count == 3)
                        self.assertFalse(guest.guest_relay_closed(route))
                        self.assertIs(guest.transport._guest, original_relay)
                        metadata = guest_api.lobby_data
                        restored = False

                        def recovering_metadata(lobby, key):
                            if key == _METADATA_KEY and not restored:
                                return ""
                            return metadata(lobby, key)

                        # Steam can report entry while the SDK samples are still incomplete.
                        with patch.object(guest_api, "lobby_data", side_effect=recovering_metadata) as sample:
                            guest_api.callbacks.append((_CALLBACK_ENTER, struct.pack("<QIB3xI4x", LOBBY, 0, 0, 1), 28))
                            await self.ready(lambda: sample.call_count >= 2 or guest.guest_relay_closed(route))
                            self.assertFalse(guest.guest_relay_closed(route))
                            self.assertIs(guest.transport._guest, original_relay)
                            self.assertFalse(guest.transport._allowed(HOST))
                            sampled = sample.call_count
                            restored = True
                            await self.ready(lambda: sample.call_count > sampled)
                            self.assertFalse(guest.transport._allowed(HOST))
                            self.platform.members.add(GUEST)
                            await self.ready(lambda: guest.transport._allowed(HOST))
                    self.assertEqual(reply.result(), {"member": request["guest_id"]})
                    handle_request.assert_called_once_with(request["guest_id"], action)
                    self.assertEqual([call.args for call in rejoin.call_args_list], [(LOBBY,)] * 3)
                self.assertIs(guest.transport._guest, original_relay)
                self.assertEqual(guest.transport._guest.get_extra_info("sockname"), (route.host, route.port))
                guest_game.sendto(b"after", wire.address)
                self.assertEqual(await host_packets.receive(), (b"after", original_game_endpoint))
                host_game.sendto(b"still admitted", original_game_endpoint)
                self.assertEqual((await guest_packets.receive())[0], b"still admitted")
                self.assertIs(wire._protocol, original_protocol)
                admit.assert_called_once()

                # The SDK can retain the owner and report a populated roster
                # without the guest, without delivering a chat departure callback.
                with (patch.object(guest_api, "lobby_owner", return_value=HOST),
                      patch.object(guest_api, "join_lobby", wraps=guest_api.join_lobby) as rejoin):
                    self.platform.members.remove(GUEST)
                    guest.transport._refresh_roster()
                    self.assertFalse(guest.transport._allowed(HOST))
                    self.assertIs(guest.transport._guest, original_relay)
                    self.platform.members.add(GUEST)
                    guest.transport._refresh_roster()
                    rejoin.assert_not_called()
                    self.assertTrue(guest.transport._allowed(HOST))

                    self.platform.members.remove(GUEST)
                    guest.transport._refresh_roster()
                    await self.ready(lambda: rejoin.called and guest.transport._allowed(HOST)
                                     and host.transport._allowed(GUEST))
                    rejoin.assert_called_once_with(LOBBY)
                self.assertIs(guest.transport._guest, original_relay)
                self.assertIs(wire._protocol, original_protocol)
                admit.assert_called_once()
                action = {"action": "after-silent-roster-loss"}
                self.assertEqual(await wire.request(action), {"member": request["guest_id"]})
                self.assertEqual(handle_request.call_count, 2)
                handle_request.assert_called_with(request["guest_id"], action)
                guest_game.sendto(b"after silent roster loss", wire.address)
                self.assertEqual(await host_packets.receive(), (b"after silent roster loss", original_game_endpoint))

                # The guest SDK can omit only the owner while reporting the same
                # lobby owner and still seeing the local player.
                members, join = guest_api.lobby_members, guest_api.join_lobby
                roster = None

                def read_roster(lobby):
                    return members(lobby) if roster is None else roster

                def restore_roster(lobby):
                    nonlocal roster
                    roster = None
                    return join(lobby)

                with (patch.object(guest_api, "lobby_members", side_effect=read_roster),
                      patch.object(guest_api, "join_lobby", side_effect=restore_roster) as rejoin):
                    roster = {GUEST}
                    guest.transport._refresh_roster()
                    self.assertFalse(guest.transport._allowed(HOST))
                    self.assertIs(guest.transport._guest, original_relay)
                    roster = set()
                    guest.transport._refresh_roster()
                    await asyncio.sleep(.8)
                    rejoin.assert_not_called()
                    self.assertFalse(guest.guest_relay_closed(route))

                    roster = {GUEST}
                    guest.transport._refresh_roster()
                    await self.ready(lambda: rejoin.called and guest.transport._allowed(HOST)
                                     and host.transport._allowed(GUEST))
                    rejoin.assert_called_once_with(LOBBY)
                self.assertIs(guest.transport._guest, original_relay)
                self.assertIs(wire._protocol, original_protocol)
                self.assertFalse(guest.guest_relay_closed(route))
                admit.assert_called_once()
                action = {"action": "after-owner-roster-omission"}
                self.assertEqual(await wire.request(action), {"member": request["guest_id"]})
                self.assertEqual(handle_request.call_count, 3)
                handle_request.assert_called_with(request["guest_id"], action)
                host_game.sendto(b"same game endpoint", original_game_endpoint)
                self.assertEqual((await guest_packets.receive())[0], b"same game endpoint")

                # A longer interruption can hide the owner lookup or return
                # only another player's membership. Recover either on the
                # running endpoint.
                owner = guest_api.lobby_owner
                for missing_owner in (True, False):
                    with self.subTest(missing_owner=missing_owner):
                        interrupted = True

                        def read_owner(lobby):
                            return 0 if interrupted and missing_owner else owner(lobby)

                        def read_members(lobby):
                            return (OUTSIDER,) if interrupted and not missing_owner else members(lobby)

                        def restore_roster(lobby):
                            nonlocal interrupted
                            interrupted = False
                            return join(lobby)

                        with (patch.object(guest_api, "lobby_owner", side_effect=read_owner),
                              patch.object(guest_api, "lobby_members", side_effect=read_members),
                              patch.object(guest_api, "join_lobby", side_effect=restore_roster) as rejoin,
                              patch("tools.silverfish.steam_transport._GUEST_ROSTER_READ_GRACE", .25)):
                            guest.transport._refresh_roster()
                            self.assertFalse(guest.transport._allowed(HOST))
                            self.assertIs(guest.transport._guest, original_relay)
                            rejoin.assert_not_called()
                            await self.ready(lambda: rejoin.called and guest.transport._allowed(HOST))
                            rejoin.assert_called_once_with(LOBBY)
                        self.assertIs(guest.transport._guest, original_relay)
                        self.assertIs(wire._protocol, original_protocol)
                        action = {"action": "after-unreadable-roster"}
                        self.assertEqual(await wire.request(action), {"member": request["guest_id"]})
                        admit.assert_called_once()

                newer = LOBBY + 1
                guest.transport.queue_invite(newer)
                self.platform.metadata[_METADATA_KEY] = f"1:{HOST}:{'f' * 64}"
                membership_lost()
                await self.ready(lambda: guest.guest_relay_closed(route))
                self.assertIsNone(guest.transport._guest)
                stop_reason = native_session_exit.HOST_UNREACHABLE
        self.assertTrue(guest.title_join.poll_invite())
        self.assertEqual(guest.title_join._invite[0], newer)

    async def test_running_guest_retries_unready_lobby_and_stops_if_removed_by_steam(self):
        _, host, _ = await self.start(HOST, native_title=True)
        guest_api, guest, _ = await self.start(GUEST, native_title=True)
        await host.transport.host(32124, fingerprint="e" * 64, access="public")
        await guest.title_join.public_lobbies()
        route = await guest.title_join.open_lobby(LOBBY)
        original = guest.transport._guest
        metadata = guest_api.lobby_data

        def incomplete(lobby, key):
            return "" if key == _METADATA_KEY else metadata(lobby, key)

        async with guest.playing(route.host, route.port, role="guest"):
            with (patch.object(guest_api, "lobby_data", side_effect=incomplete),
                  patch.object(guest_api, "join_lobby", wraps=guest_api.join_lobby) as rejoin,
                  patch("tools.silverfish.steam_transport._LOBBY_TIMEOUT", .35),
                  patch("tools.silverfish.steam_transport._LOBBY_RETRY_INTERVAL", .1)):
                self.platform.members.remove(GUEST)
                guest_api.callbacks.append(
                    (steamworks.LOBBY_CHAT_UPDATE, struct.pack("<QQQI4x", LOBBY, GUEST, GUEST, 4), 0),
                )
                await self.ready(lambda: rejoin.call_count == 2 and guest.transport.lobby == LOBBY)
                self.assertEqual(guest_api.left, [LOBBY, LOBBY])
                self.assertFalse(guest.guest_relay_closed(route))
                self.assertIs(guest.transport._guest, original)
                self.assertFalse(guest.transport._allowed(HOST))
                # A denial during the incomplete sample is terminal.
                guest_api.callbacks.append(
                    (steamworks.LOBBY_CHAT_UPDATE, struct.pack("<QQQI4x", LOBBY, GUEST, HOST, 8), 0),
                )
                await self.ready(lambda: guest.guest_relay_closed(route))
                self.assertIsNone(guest.transport._guest)
                self.assertIsNone(guest.transport.lobby)
                self.assertEqual(rejoin.call_count, 2)
                self.assertEqual(host.transport.lobby, LOBBY)

    async def test_host_departure_during_guest_retry_backoff_releases_only_the_verified_route(self):
        _, host, _ = await self.start(HOST, native_title=True)
        guest_api, guest, _ = await self.start(GUEST, native_title=True)
        await host.transport.host(32124, fingerprint="e" * 64, access="public")
        await guest.title_join.public_lobbies()
        route = await guest.title_join.open_lobby(LOBBY)
        original = guest.transport._guest
        replacement = LOBBY + 1
        roster = ()
        stock_join = guest_api.join_lobby

        def join_after_backoff(lobby):
            return 0 if join.call_count == 1 else stock_join(lobby)

        async with guest.playing(route.host, route.port, role="guest"):
            with (patch.object(guest_api, "join_lobby", side_effect=join_after_backoff) as join,
                  patch("tools.silverfish.steam_transport._LOBBY_RETRY_INTERVAL", .35),
                  patch("tools.silverfish.steam_transport._LOBBY_TIMEOUT", 1.0)):
                self.platform.members.remove(GUEST)
                guest_api.callbacks.append(
                    (steamworks.LOBBY_CHAT_UPDATE, struct.pack("<QQQI4x", LOBBY, GUEST, GUEST, 4), 0),
                )
                await self.ready(lambda: join.call_count == 1 and guest.transport.lobby is None)
                self.assertIs(guest.transport._guest, original)
                # Empty and malformed rosters cannot confirm a closure.
                with (patch.object(guest_api, "lobby_owner",
                                   side_effect=lambda _: 0 if roster == (GUEST, OUTSIDER) else HOST),
                      patch.object(guest_api, "lobby_members", side_effect=lambda _: roster)):
                    guest_api.callbacks.extend([
                        (steamworks.LOBBY_CHAT_UPDATE, struct.pack("<QQQI4x", LOBBY, HOST, HOST, 2), 0),
                        (steamworks.LOBBY_CHAT_UPDATE, struct.pack("<QQQI4x", replacement, HOST, HOST, 1), 0),
                        (_CALLBACK_INVITE, struct.pack("<QQ", replacement, HOST), 0),
                    ])
                    await self.ready(lambda: not guest.transport.pending_invites.empty())
                    self.assertEqual(join.call_count, 1)
                    await self.ready(lambda: join.call_count == 2 and guest.transport.lobby == LOBBY)
                    await self.ready(lambda: guest_api.lobby_members.call_count >= 1)
                    self.assertFalse(guest.guest_relay_closed(route))
                    self.assertIs(guest.transport._guest, original)
                    reads = guest_api.lobby_members.call_count
                    roster = (GUEST, 0)
                    await self.ready(lambda: guest_api.lobby_members.call_count > reads)
                    self.assertFalse(guest.guest_relay_closed(route))
                    # The owner lookup has gone away, but membership now confirms the host left.
                    roster = (GUEST, OUTSIDER)
                    await self.ready(lambda: guest.guest_relay_closed(route), timeout=.8)
                    self.assertIsNone(guest.transport._guest)
                    self.assertEqual(join.call_count, 2)

        self.assertTrue(guest.title_join.poll_invite())
        self.assertEqual(guest.title_join._invite[0], replacement)

    async def test_confirmed_steam_lobby_closure_releases_the_running_guest(self):
        await self._verify_steam_lobby_closure(first_arrival=False)

    async def test_confirmed_steam_lobby_closure_releases_a_guest_waiting_for_first_arrival(self):
        await self._verify_steam_lobby_closure(first_arrival=True)

    async def test_first_arrival_releases_the_route_after_the_host_leaves_and_owner_lookup_disappears(self):
        await self._verify_steam_lobby_closure(first_arrival=True, owner_lookup_missing=True)

    async def _verify_steam_lobby_closure(self, *, first_arrival, owner_lookup_missing=False):
        _, host, _ = await self.start(HOST, native_title=True)
        guest_api, guest, _ = await self.start(GUEST, native_title=True)
        fingerprint = "e" * 64
        await host.transport.host(32124, fingerprint=fingerprint, access="invite")
        guest_api.callbacks.append((_CALLBACK_INVITE, struct.pack("<QQ", LOBBY, HOST), 0))
        await self.ready(guest.title_join.poll_invite)
        route = await guest.title_join.take_invite()
        gameplay = SimpleNamespace(address=("127.0.0.1", 31000), game_access=True, connected=True, session_end=None)
        bridge = Mock(resident_guest_native_status=True, snapshot=Mock(return_value=None))
        bridge.process.poll.return_value = None
        character = "c" * 32
        player = service.Client(Mock(), gameplay, {"character_id": character}, bridge,
                                host_route_closed=lambda: guest.guest_relay_closed(route))
        visit = ("a" * 32, "b" * 32, OBSERVATORY)
        player.host_session, player.zone_epoch, player.expected_zone = visit
        if first_arrival:
            player.pending_game_join = visit, 41, None
            player.refresh_gameplay = AsyncMock()
            bridge.snapshot.return_value = {
                "mode": "client", "state": "joining", "map": runtime.MENU, "sequence": 42,
                "save_scope": character, "server_connection": False, "remote_clients": 0,
                runtime.NATIVE_RESIDENT_GUEST_STATUS: True,
            }
            async def wait_for(condition, *, timeout):
                return await runtime.Bridge.wait_for(bridge, condition, timeout=timeout, interval=.01)
            bridge.wait_for = AsyncMock(side_effect=wait_for)
        else:
            player.game_visit = visit
        player.service_requests = AsyncMock()
        async with guest.playing(route.host, route.port, role="guest",
                                 guest_stop_reason=lambda: player.session_stop_reason):
            self.platform.members.remove(HOST)
            guest.transport._refresh_roster()
            self.assertEqual(guest.transport.lobby, LOBBY)
            self.assertFalse(player.check_host_unreachable())
            self.platform.members.add(HOST)
            guest.transport._refresh_roster()

            replacement = LOBBY + 1
            guest_api.callbacks.append((_CALLBACK_INVITE, struct.pack("<QQ", replacement, HOST), 0))
            await self.ready(lambda: not guest.transport.pending_invites.empty())
            departure = (steamworks.LOBBY_CHAT_UPDATE, struct.pack("<QQQI4x", LOBBY, HOST, HOST, 2), 0)
            if owner_lookup_missing:
                # Callback first, then the roster confirms the departure even
                # though Steam can no longer provide the owner lookup.
                with patch.object(guest_api, "lobby_owner", return_value=0):
                    guest.transport._callback(*departure)
                    self.assertEqual(guest.transport.lobby, LOBBY)
                    self.assertFalse(guest.transport._allowed(HOST))
                    host.transport.leave()
                    for provisional in ((), (GUEST, 0)):
                        with patch.object(guest_api, "lobby_members", return_value=provisional):
                            guest.transport._refresh_roster()
                            self.assertEqual(guest.transport.lobby, LOBBY)
                            self.assertFalse(player.check_host_unreachable())
                    guest.transport._refresh_roster()
                    self.assertIsNone(guest.transport.lobby)
            else:
                host.transport.leave()
                guest_api.callbacks.append(departure)
                await self.ready(lambda: guest.transport.lobby is None)
            self.assertTrue(gameplay.connected, "QUIC has not timed out yet")
            if first_arrival:
                await asyncio.wait_for(player.wait_game_link(18, visit=visit, after_sequence=41), 1)
                self.assertIsNone(player.game_visit)
            else:
                await asyncio.wait_for(player.run_session(), 1)
            self.assertEqual(player.session_stop_reason, native_session_exit.HOST_UNREACHABLE)
            player.control.event.assert_called_once_with(native_session_exit.HOST_UNREACHABLE,
                                                        disconnected_seconds=0.0, host_route_closed=True)
        self.assertTrue(guest.title_join.poll_invite())
        self.assertEqual(guest.title_join._invite[0], replacement)

    async def test_native_recovery_keeps_same_lobby_invite_after_the_guest_loses_membership(self):
        _, host, _ = await self.start(HOST, native_title=True)
        guest_api, guest, _ = await self.start(GUEST, native_title=True)
        fingerprint = "e" * 64
        await host.transport.host(32124, fingerprint=fingerprint, access="invite")
        callback = (_CALLBACK_INVITE, struct.pack("<QQ", LOBBY, HOST), 0)
        original_marker = self.platform.metadata[_METADATA_KEY]
        unreachable = native_session_exit.HOST_UNREACHABLE
        departures = ((2, "before", False, unreachable), (2, "after", False, unreachable),
                      (2, "stale-roster", False, unreachable),
                      (2, "title", False, unreachable), (2, "title", True, unreachable),
                      (8, "before", False, unreachable), (16, "after", False, unreachable),
                      (2, "before", False, native_session_exit.GUEST_INITIAL_ATTACHMENT_FAILED))
        for change, timing, new_fingerprint, reason in departures:
            with self.subTest(change=change, timing=timing, new_fingerprint=new_fingerprint, reason=reason):
                guest_api.callbacks.append(callback)
                await self.ready(guest.title_join.poll_invite)
                route = await guest.title_join.take_invite()
                # Keep membership unavailable until the gameplay reconnect window ends.
                with patch.object(guest_api, "join_lobby", return_value=0):
                    async with guest.playing(route.host, route.port, role="guest",
                                             guest_stop_reason=lambda: reason):
                        if timing == "before":
                            guest_api.callbacks.append(callback)
                            await self.ready(lambda: not guest.transport.pending_invites.empty())
                        # Steam's owner lookup can already be unavailable to the ejected guest.
                        departure = struct.pack("<QQQI4x", LOBBY, GUEST, GUEST, change)
                        event = (steamworks.LOBBY_CHAT_UPDATE, departure, 0)
                        if timing == "stale-roster":
                            guest_api.callbacks.append(event)
                            await self.ready(lambda: not guest_api.callbacks)
                            self.assertEqual(guest.transport.lobby, LOBBY)
                        self.platform.members.remove(GUEST)
                        if timing != "stale-roster":
                            guest_api.callbacks.append(event)
                        await self.ready(lambda: guest.transport.lobby is None)
                        if timing in ("after", "stale-roster"):
                            guest_api.callbacks.append(callback)
                            await self.ready(lambda: not guest.transport.pending_invites.empty())
                        self.assertFalse(guest.title_join.poll_invite())
                self.assertEqual(host.transport.lobby, LOBBY)
                if change != 2:
                    self.assertFalse(guest.title_join.poll_invite())
                    continue
                if timing == "title":
                    guest_api.callbacks.append(callback)
                    await self.ready(guest.title_join.poll_invite)
                self.assertTrue(guest.title_join.poll_invite())
                if new_fingerprint:
                    self.platform.metadata[_METADATA_KEY] = f"1:{HOST}:{'f' * 64}"
                    try:
                        with self.assertRaises(SteamLobbyChanged):
                            await guest.title_join.take_invite()
                        self.assertIsNone(guest.transport.lobby)
                    finally:
                        self.platform.metadata[_METADATA_KEY] = original_marker
                        if guest._route is not None:
                            await guest.title_join.cancel_title_route(guest._route)
                    continue
                retry = await guest.title_join.take_invite()
                self.assertEqual((retry.lobby, retry.peer_id, retry.fingerprint), (LOBBY, HOST, fingerprint))
                await guest.title_join.cancel_title_route(retry)

    async def test_saved_character_handoff_rebinds_an_authenticated_steam_relay(self):
        _, host, _ = await self.start(HOST, native_title=True)
        guest_api, guest, mailbox = await self.start(GUEST, native_title=True)
        identity = link.make_server_identity()
        fingerprint = sha256(identity.certificate_pem.encode("utf-8")).hexdigest()
        store = self.enterContext(CampaignStore(self.directory / "join-campaign"))
        control = self.enterContext(Control(self.directory / "join-host", resident=True))
        authority = service.Host(store, control, BUILD, identity, "127.0.0.1", 0, False, None,
                                 native_backend=None, native_events=False, native_guest=False)
        enrollment = direct_ip.Enrollment(store, identity, BUILD, service.PROTOCOL, {"native_zones": True},
                                          "fixture password", steam_profile=host.transport.peer_profile)
        server = await link.start_host("127.0.0.1", 0, "127.0.0.1", 32123, identity, authority.admit,
                                       authority.disconnected, on_request=authority.guest_request, enroll=enrollment)
        self.addAsyncCleanup(server.close)
        profile = self.directory / "selected-character"
        profile.mkdir()
        saved = profile / "Saved"
        saved.mkdir()
        generation = "a" * 32
        with patch.object(runtime, "private_native_stage", return_value=False):
            join, settings = embedded_startup._resident_direct_join_plan(
                self.directory, profile, mailbox, saved, False, available={}, steam=guest, native_title=True,
            )
        self.addAsyncCleanup(settings.close)
        forms = JoinForms(settings, lambda: generation, steam=guest.title_join)
        self.addAsyncCleanup(forms.close)

        def lose_membership():
            self.platform.members.remove(GUEST)
            guest.transport._callback(
                steamworks.LOBBY_CHAT_UPDATE, struct.pack("<QQQI4x", LOBBY, GUEST, GUEST, 2), 0,
            )
            self.assertIsNone(guest.transport.lobby)
            self.assertTrue(guest.transport.guest_can_retry(LOBBY))

        async with host.playing(role="host"):
            await host.transport.host(server.address[1], fingerprint=fingerprint, access="public")
            with (patch.object(service, "staged_build", return_value=BUILD),
                  patch.object(service, "guest_engine_options", return_value={})):
                guest_api.callbacks.append((_CALLBACK_INVITE, struct.pack("<QQ", LOBBY, HOST), 0))
                await self.ready(guest.title_join.poll_invite)
                self.assertEqual((await forms.open("steam-invite")).name, "join-password")
                password_relay = guest._route
                lose_membership()
                build = self.platform.metadata.pop(_BUILD_KEY)
                try:
                    with (patch("tools.silverfish.steam_transport._LOBBY_TIMEOUT", .2),
                          patch.object(settings, "connect_native", wraps=settings.connect_native) as enroll):
                        retry = await forms.handle("connect", {"password": "fixture password"})
                    self.assertEqual((retry.name, retry.focus), ("join-password", "password"))
                    self.assertIn("Steam is still reconnecting", retry.note)
                    field, = retry.fields
                    self.assertTrue(field.password)
                    self.assertEqual(field.value, "")
                    enroll.assert_not_awaited()
                finally:
                    self.platform.metadata[_BUILD_KEY] = build
                catalogue = await forms.handle("connect", {"password": "fixture password"})
                self.assertEqual(catalogue.name, "join-catalogue", catalogue.note)
                self.assertIsNot(guest._route, password_relay)
                await forms.handle("new-character", {})
                created = GuestCharacter("Returning scout", "-|-|-|-|-|-|0.12500,0.50000,0.25000,1.00000|-|-|3",
                                         "kit0|-|1.0000|-|-|-||-")
                catalogue = await forms.resume_creator(generation, "b" * 32, created)
                choice, = (row for row in catalogue.choices if row.label == created.name)
                initial = guest._route
                lose_membership()
                confirmation = await forms.handle(choice.key, {})
                self.assertEqual(confirmation.name, "join-confirm")
                selected_relay = guest._route
                self.assertIsNot(selected_relay, initial)
                selection = await forms.handle("confirm", {})
                character = selection.join_settings[-1]
                claim = Claim("join", "c" * 32, generation, join, join_settings=selection.join_settings)
                resolved = join.resolve_claim(claim)
                await forms.close()
                settings.disarm_native()
                lose_membership()
                engine = Mock(observe_title=AsyncMock())

                async def start_game(work, directory, connection, headless, character_id, *, resident_engine,
                                     host_route_closed):
                    self.assertEqual((work, directory, headless, character_id, resident_engine),
                                     (self.directory, profile, False, character, engine))
                    route = guest._route
                    self.assertIsNot(route, selected_relay)
                    self.assertEqual((route.lobby, route.peer_id, route.fingerprint), (LOBBY, HOST, fingerprint))
                    self.assertEqual(connection.details["port"], route.port)
                    self.assertFalse(host_route_closed())
                    self.assertIs(guest.transport._running_guest_route, route)
                    verified = await service._character_catalog(connection.session(), None, None)
                    self.assertEqual(verified["characters"], [{"character_id": character, "name": created.name}])
                    return "guest_left"

                steam_join = guest_api.join_lobby

                def briefly_unavailable(lobby):
                    if rejoin.call_count == 1:
                        return 0
                    return steam_join(lobby)

                with (patch.object(embedded_startup, "EmbeddedEngine", return_value=engine),
                      patch.object(service, "join_game", side_effect=start_game) as start,
                      patch.object(direct_ip, "connect", wraps=direct_ip.connect) as enroll_again,
                      patch.object(guest_api, "join_lobby", side_effect=briefly_unavailable) as rejoin):
                    await resolved.start()
                self.assertEqual(rejoin.call_args_list, [call(LOBBY), call(LOBBY)])
                start.assert_awaited_once()
                engine.observe_title.assert_awaited_once()
                enroll_again.assert_not_awaited()
        self.assertIsNone(guest.transport._running_guest_route)
        self.assertIsNone(guest.transport.lobby)

    async def test_failed_saved_character_recovery_keeps_a_newer_steam_invite(self):
        _, host, _ = await self.start(HOST, native_title=True)
        guest_api, guest, _ = await self.start(GUEST, native_title=True)
        await host.transport.host(32124, fingerprint="e" * 64, access="invite")
        guest_api.callbacks.append((_CALLBACK_INVITE, struct.pack("<QQ", LOBBY, HOST), 0))
        await self.ready(guest.title_join.poll_invite)
        original = await guest.title_join.take_invite()
        self.platform.members.remove(GUEST)
        guest.transport._callback(
            steamworks.LOBBY_CHAT_UPDATE, struct.pack("<QQQI4x", LOBBY, GUEST, GUEST, 2), 0,
        )
        self.assertTrue(guest.transport.guest_can_retry(LOBBY))
        newer = LOBBY + 1
        guest_api.callbacks.append((_CALLBACK_INVITE, struct.pack("<QQ", newer, HOST), 0))
        await self.ready(lambda: not guest.transport.pending_invites.empty())
        with patch.object(guest_api, "join_lobby", return_value=0) as join:
            with self.assertRaises(SteamLobbyChanged):
                async with guest.playing(original.host, original.port, role="guest"):
                    self.fail("A failed Steam reconnect must not start the game")
            self.assertEqual(join.call_args_list, [call(LOBBY), call(LOBBY)])
        self.assertTrue(guest.title_join.poll_invite())
        self.assertEqual(guest.title_join._invite[0], newer)
        self.assertIsNone(guest.transport.lobby)
        self.assertEqual(host.transport.lobby, LOBBY)

    async def test_closed_lobby_between_character_confirmation_and_start_keeps_the_replacement_invite(self):
        host_api, host, _ = await self.start(HOST, native_title=True)
        guest_api, guest, mailbox = await self.start(GUEST, native_title=True)
        fingerprint = "e" * 64
        await host.transport.host(32124, fingerprint=fingerprint, access="public")
        settings = Mock(spec=TitleJoinSettings)
        character = "b" * 32
        settings.connect_native = AsyncMock(
            return_value=NativeJoinCatalog("c" * 32, ((character, "Public Scout"),), None, "")
        )
        generation = "a" * 32
        forms = JoinForms(settings, lambda: generation, steam=guest.title_join)
        self.addAsyncCleanup(forms.close)
        listing = await forms.open("steam-public")
        await forms.handle(listing.focus, {})
        await forms.handle(f"character-{character}", {})
        selection = await forms.handle("confirm", {})
        self.assertEqual(selection.join_settings[-1], character)
        old_route = guest._route

        reopened = LOBBY + 1
        guest_api.callbacks.append((_CALLBACK_INVITE, struct.pack("<QQ", reopened, HOST), 0))
        await self.ready(lambda: not guest.transport.pending_invites.empty())
        self.assertEqual(guest.transport.lobby, LOBBY)
        host.transport.leave()
        guest_api.callbacks.append((steamworks.LOBBY_CHAT_UPDATE, struct.pack("<QQQI4x", LOBBY, HOST, HOST, 2), 0))
        await self.ready(lambda: guest.transport.lobby is None)
        guest_api.callbacks.append((_CALLBACK_INVITE, struct.pack("<QQ", LOBBY, HOST), 0))
        await self.ready(lambda: guest.transport.pending_invites.qsize() == 2)

        def create_replacement(*, access):
            self.platform.members.add(HOST)
            host_api.callbacks.append((_CALLBACK_CREATED, struct.pack("<i4xQ", 1, reopened), 25))
            return 25

        with patch.object(host_api, "create_lobby", side_effect=create_replacement):
            await host.transport.host(32124, fingerprint=fingerprint, access="public")
        entered_game = Mock()

        async def start():
            async with guest.playing(old_route.host, old_route.port, role="guest"):
                entered_game()

        plan = SessionPlan(start, lambda: {}, lambda _: False)
        wire = Mock(lease=7)
        wire.action.return_value = None
        title_forms = NativeTitleForms(wire, Mock(), mailbox, settings=settings, steam=guest.title_join)
        self.addAsyncCleanup(title_forms.close)
        bridge = Mock(directory=mailbox)
        bridge.process.poll.return_value = None
        bridge.snapshot.return_value = None
        supervisor = TitleSession(bridge, {"join": plan}, resident=True, native_forms=title_forms,
                                  title_saved_directory=mailbox, on_title_ready=Mock(), poll_interval=.005)
        claim = Claim("join", "d" * 32, generation, plan)
        self.assertFalse(await supervisor._launch(claim, (1, "title")))
        entered_game.assert_not_called()
        self.assertEqual(supervisor._notice, "steam-closed-join")
        self.assertEqual(runtime.read_json(mailbox / STATUS_FILE)["last_failure"]["code"], "steam_lobby_closed")
        await title_forms.offer(generation, ("join",), {}, notice=supervisor._notice)
        self.assertTrue(title_forms._show_notice())
        page = wire.reply.call_args.args[-1]
        self.assertEqual((page.focus, page.note), (
            "join", "The Steam lobby closed before the game could start. Rejoin when the host is ready.",
        ))
        self.assertTrue(guest.title_join.poll_invite())
        handoff = Mock()
        await title_forms.service(handoff)
        await title_forms._task
        await title_forms.service(handoff)
        page = wire.reply.call_args.args[-1]
        self.assertEqual((page.name, page.fields), ("join-catalogue", ()))
        replacement = guest._route
        self.assertEqual((replacement.lobby, replacement.fingerprint), (reopened, fingerprint))
        async with guest.playing(replacement.host, replacement.port, role="guest"):
            self.assertEqual(guest.transport.lobby, reopened)

    async def test_long_guest_creator_waits_for_capture_and_retries_title_presentation(self):
        settings = Mock(spec=TitleJoinSettings)
        import_id, character_id = "c" * 32, "d" * 32
        settings.connect_native = AsyncMock(return_value=NativeJoinCatalog(import_id, (), None, ""))
        settings.create_native = AsyncMock(
            return_value=NativeJoinCatalog(import_id, ((character_id, "Scout"),), None, "")
        )
        saved = self.directory / "private-profile" / "Saved"
        saved.mkdir(parents=True)
        wire = Mock(lease=7)
        controller = NativeTitleForms(wire, Mock(), saved, settings=settings)
        self.addAsyncCleanup(controller.close)
        handoff = Mock()
        now = 100.0
        clock = SimpleNamespace(monotonic=lambda: now)
        with patch("tools.silverfish.native_title_forms.time", clock):
            await controller.offer("a" * 32, ("join",), {})
            await controller._handle(Action(1, "multiplayer", "join", {}), handoff)
            await controller._handle(Action(2, "join-address", "connect",
                                            {"address": "127.0.0.1", "port": "32123"}), handoff)
            await controller._handle(Action(3, "join-catalogue", "new-character", {}), handoff)
            attempt = controller.creator_attempt
            self.assertIsNotNone(attempt)

            # A long editor visit can be followed by a temporary gap in the receipt.
            now += 180
            wire.lease = 8
            await controller.offer("b" * 32, ("join",), {})
            wire.creator_status.return_value = None
            await controller.service(handoff)
            self.assertIsNone(controller._task)
            self.assertEqual(controller.creator_attempt, attempt)

            capture = GuestCharacter("Scout", "appearance", "profile")
            wire.creator_status.return_value = GuestCreatorStatus(attempt, "captured", "", "", 1, capture)
            wire.reply.return_value = False
            await controller.service(handoff)
            await controller._task
            self.assertEqual(controller.creator_attempt, attempt)
            settings.create_native.assert_awaited_once_with("b" * 32, import_id, attempt, capture)

            # The game can replace its returned title during the network request.
            # Keep the saved character selection bound to the generation that displays it.
            wire.lease = 9
            await controller.offer("e" * 32, ("join",), {})
            wire.reply.return_value = True
            await controller.service(handoff)
            self.assertIsNone(controller.creator_attempt)
            lease, serial, page = wire.reply.call_args.args
            self.assertEqual((lease, serial, page.name), (9, 0, "join-catalogue"))
            self.assertIn("Scout", {choice.label for choice in page.choices})
            settings.create_native.assert_awaited_once()
            self.assertEqual(settings.rebind_native.call_args_list, [
                call("a" * 32, "b" * 32, import_id), call("b" * 32, "e" * 32, import_id),
            ])
            await controller._handle(Action(4, "join-catalogue", f"character-{character_id}", {}), handoff)
            self.assertEqual(wire.reply.call_args.args[-1].name, "join-confirm")

    async def test_native_character_creator_reports_closed_host_and_accepts_a_fresh_invite(self):
        _, host, _ = await self.start(HOST, native_title=True)
        guest_api, guest, _ = await self.start(GUEST, native_title=True)
        await host.transport.host(32124, fingerprint="e" * 64, access="invite")
        settings = Mock(spec=TitleJoinSettings)
        settings.connect_native = AsyncMock(return_value=NativeJoinCatalog("c" * 32, (), None, "Fixture Guest"))
        settings.create_native = AsyncMock()
        saved = self.directory / "private-profile" / "Saved"
        saved.mkdir(parents=True)
        wire = Mock(lease=7)
        wire.action.return_value = None
        controller = NativeTitleForms(wire, Mock(), saved, settings=settings, steam=guest.title_join)
        self.addAsyncCleanup(controller.close)
        handoff = Mock()
        await controller.offer("a" * 32, ("host", "join"), {})

        async def receive_invite():
            guest_api.callbacks.append((_CALLBACK_INVITE, struct.pack("<QQ", LOBBY, HOST), 0))
            await self.ready(guest.title_join.poll_invite)
            await controller.service(handoff)
            await controller._task
            await controller.service(handoff)
            return wire.reply.call_args.args[-1]

        async def finish_editor(serial, new_generation, before_return=None):
            await controller._handle(Action(serial, "join-catalogue", "new-character", {}), handoff)
            attempt = controller.creator_attempt
            self.assertIsNotNone(attempt)
            if before_return is not None:
                before_return()
            await controller.offer(new_generation, ("host", "join"), {})
            wire.creator_status.return_value = GuestCreatorStatus(attempt, "failed", "", "", 1)
            await controller.service(handoff)
            await controller._task
            await controller.service(handoff)
            return wire.reply.call_args.args[-1]

        catalogue = await receive_invite()
        self.assertEqual(catalogue.name, "join-catalogue")
        rejected = await finish_editor(1, "b" * 32)
        self.assertEqual((rejected.name, rejected.focus, rejected.note),
                         ("join-catalogue", "new-character", "Character creation could not be completed."))
        def close_host():
            # A stale exit callback still reporting the host in the roster must preserve the route.
            departure = struct.pack("<QQQI4x", LOBBY, HOST, HOST, 2)
            guest.transport._callback(steamworks.LOBBY_CHAT_UPDATE, departure, 0)
            self.assertEqual(guest.transport.lobby, LOBBY)
            host.transport.leave()
            self.assertEqual(guest_api.lobby_owner(LOBBY), HOST)
            # The member list catches up without a second departure callback.
            guest.transport._refresh_roster()
            self.assertIsNone(guest.transport.lobby)

        closed = await finish_editor(2, "d" * 32, close_host)
        self.assertEqual((closed.name, closed.focus, closed.note),
                         ("join-steam-unavailable", "back", "This Steam lobby is no longer available."))
        self.assertIsNone(guest._route)
        settings.create_native.assert_not_awaited()
        handoff.queue_form.assert_not_called()

        await host.transport.host(32125, fingerprint="f" * 64, access="invite")
        reopened = await receive_invite()
        self.assertEqual((reopened.name, reopened.fields), ("join-catalogue", ()))
        self.assertEqual(settings.connect_native.await_args.args[-2:], ("", "f" * 64))

    async def test_steam_creator_keeps_capture_for_the_same_campaign_in_a_replacement_lobby(self):
        self.enterContext(patch.object(link, "PEER_IDLE_TIMEOUT", 2.0))
        self.enterContext(patch.object(service, "staged_build", return_value=BUILD))
        self.enterContext(patch("tools.silverfish.title_join_forms.MAX_CHARACTERS", 2))
        self.enterContext(patch("tools.silverfish.title_join_settings.MAX_CHARACTERS", 2))
        _, host, _ = await self.start(HOST, native_title=True)
        guest_api, guest, mailbox = await self.start(GUEST, native_title=True)
        identity = link.make_server_identity()
        fingerprint = sha256(identity.certificate_pem.encode("utf-8")).hexdigest()
        settings = TitleJoinSettings(self.directory, mailbox, direct_profile=mailbox, native_title=True,
                                     endpoint_fingerprint=guest.fingerprint_for, timeout=3)
        self.addAsyncCleanup(settings.close)
        generation = "a" * 32
        forms = JoinForms(settings, lambda: generation, steam=guest.title_join)
        self.addAsyncCleanup(forms.close)
        attempts = []

        def close_lobby():
            lobby = guest.transport.lobby
            host.transport.leave()
            departure = struct.pack("<QQQI4x", lobby, HOST, HOST, 2)
            guest.transport._callback(steamworks.LOBBY_CHAT_UPDATE, departure, 0)
            self.assertIsNone(guest.transport.lobby)

        async def serve(name):
            store = self.enterContext(CampaignStore(self.directory / name))
            control = self.enterContext(Control(self.directory / (name + "-worker"), resident=True))
            authority = service.Host(store, control, BUILD, identity, "127.0.0.1", 0, False, None,
                                     native_backend=None, native_events=False, native_guest=False)
            enrollment = direct_ip.Enrollment(store, identity, BUILD, service.PROTOCOL, {"native_zones": True},
                                              "", steam_profile=host.transport.peer_profile)

            async def handle(guest_id, request):
                result = authority.guest_request(guest_id, request)
                if request["action"] != "create-character":
                    return result
                reply = await result
                self.assertTrue(reply["ok"])
                attempts.append((name, guest_id, request["operation_id"], reply["character"]["character_id"]))
                if len(attempts) == 2:
                    close_lobby()
                    raise TimeoutError("The old lobby closed after saving")
                return reply

            server = await link.start_host("127.0.0.1", 0, "127.0.0.1", 32123, identity, authority.admit,
                                           authority.disconnected, on_request=handle, enroll=enrollment)
            self.addAsyncCleanup(server.close)
            return server

        async def invite(server, lobby):
            with patch("tests.test_steam_transport.LOBBY", lobby):
                await host.transport.host(server.address[1], fingerprint=fingerprint, access="invite")
            guest_api.callbacks.append((_CALLBACK_INVITE, struct.pack("<QQ", lobby, HOST), 0))
            await self.ready(guest.title_join.poll_invite)
            page = await forms.open("steam-invite")
            self.assertEqual(page.name, "join-catalogue")
            self.assertEqual(guest.transport.lobby, lobby)
            return page

        appearance = "-|-|-|-|-|-|0.12500,0.50000,0.25000,1.00000|-|-|3"
        profile = "kit0|-|1.0000|-|-|-||-"
        original, other = await serve("original"), await serve("other")
        await invite(original, LOBBY)
        await forms.handle("new-character", {})
        close_lobby()
        generation = "b" * 32
        first_attempt = "c" * 32
        closed = await forms.resume_creator(generation, first_attempt, GuestCharacter("Finished", appearance, profile))
        self.assertEqual(closed.name, "join-steam-unavailable")
        self.assertFalse(attempts)

        # A different save on the same Steam host and certificate must not see the draft.
        different = await invite(other, LOBBY + 1)
        self.assertNotIn("retry-create", {choice.key for choice in different.choices})
        close_lobby()

        matching = await invite(original, LOBBY + 2)
        self.assertEqual(matching.focus, "retry-create")
        self.assertIn("Your character draft is available", closed.note)
        self.assertFalse(attempts)
        created = await forms.handle("retry-create", {})
        self.assertIn("Finished", {choice.label for choice in created.choices})
        self.assertEqual([attempt[2] for attempt in attempts], [first_attempt])
        self.assertNotIn("retry-create", {choice.key for choice in created.choices})

        await forms.handle("new-character", {})
        generation = "d" * 32
        second_attempt = "e" * 32
        closed = await forms.resume_creator(generation, second_attempt, GuestCharacter("Saved", appearance, profile))
        self.assertEqual(closed.name, "join-steam-unavailable")
        matching = await invite(original, LOBBY + 3)
        self.assertEqual(matching.focus, "retry-create")
        self.assertNotIn("new-character", {choice.key for choice in matching.choices})
        self.assertEqual([attempt[2] for attempt in attempts], [first_attempt, second_attempt])
        replay = await forms.handle("retry-create", {})
        self.assertEqual(attempts[1], attempts[2])
        self.assertEqual(replay.focus, "character-" + attempts[1][3])
        self.assertEqual([choice.label for choice in replay.choices].count("Saved"), 1)

    async def test_finished_steam_capture_survives_host_shutdown_before_the_lobby_closes(self):
        self.enterContext(patch.object(service, "staged_build", return_value=BUILD))
        _, host, _ = await self.start(HOST, native_title=True)
        guest_api, guest, mailbox = await self.start(GUEST, native_title=True)
        identity = link.make_server_identity()
        fingerprint = sha256(identity.certificate_pem.encode("utf-8")).hexdigest()
        campaign = self.directory / "closing-campaign"
        store = self.enterContext(CampaignStore(campaign))
        control = self.enterContext(Control(self.directory / "closing-worker", resident=True))
        authority = service.Host(store, control, BUILD, identity, "127.0.0.1", 0, False, None,
                                 native_backend=None, native_events=False, native_guest=False)
        enrollment = direct_ip.Enrollment(store, identity, BUILD, service.PROTOCOL, {"native_zones": True},
                                          "", steam_profile=host.transport.peer_profile)
        requests = []
        reject_creation = False

        def handle(guest_id, request):
            if request["action"] == "create-character":
                requests.append((guest_id, request.copy()))
                if reject_creation:
                    authority.stopping = authority.native_checkpoint_unsafe = True
                    try:
                        return authority.guest_request(guest_id, request)
                    finally:
                        authority.stopping = authority.native_checkpoint_unsafe = False
            return authority.guest_request(guest_id, request)

        generation, attempt = "a" * 32, "b" * 32
        settings = TitleJoinSettings(self.directory, mailbox, direct_profile=mailbox, native_title=True,
                                     endpoint_fingerprint=guest.fingerprint_for, timeout=5)
        self.addAsyncCleanup(settings.close)
        forms = JoinForms(settings, lambda: generation, steam=guest.title_join)
        self.addAsyncCleanup(forms.close)

        async def invite(lobby):
            server = await link.start_host("127.0.0.1", 0, "127.0.0.1", 32123, identity, authority.admit,
                                           authority.disconnected, on_request=handle, enroll=enrollment)
            self.addAsyncCleanup(server.close)
            with patch("tests.test_steam_transport.LOBBY", lobby):
                await host.transport.host(server.address[1], fingerprint=fingerprint, access="invite")
            guest_api.callbacks.append((_CALLBACK_INVITE, struct.pack("<QQ", lobby, HOST), 0))
            await self.ready(guest.title_join.poll_invite)
            return server, await forms.open("steam-invite")

        server, catalogue = await invite(LOBBY)
        self.assertEqual(catalogue.name, "join-catalogue")
        await forms.handle("new-character", {})
        capture = GuestCharacter("Mara", "-|-|-|-|-|-|0.12500,0.50000,0.25000,1.00000|-|-|3",
                                 "kit0|-|1.0000|-|-|-||-")
        authority.stopping = True
        refused = await forms.resume_creator(generation, attempt, capture)
        self.assertEqual(guest.transport.lobby, LOBBY)
        self.assertEqual((refused.name, refused.focus), ("join-catalogue", "retry-create"))
        self.assertFalse(requests)

        authority.stopping = False
        reject_creation = True
        interrupted = await forms.handle("retry-create", {})
        self.assertEqual((interrupted.name, interrupted.focus), ("join-catalogue", "retry-create"))
        self.assertEqual(len(requests), 1)
        self.assertFalse(store.status()["characters"])

        host.transport.leave()
        await server.close()
        departure = struct.pack("<QQQI4x", LOBBY, HOST, HOST, 2)
        guest.transport._callback(steamworks.LOBBY_CHAT_UPDATE, departure, 0)
        self.assertIsNone(guest.transport.lobby)
        reject_creation = False
        _, resumed = await invite(LOBBY + 1)
        self.assertEqual(resumed.focus, "retry-create")
        created = await forms.handle("retry-create", {})
        self.assertEqual([choice.label for choice in created.choices].count(capture.name), 1)
        self.assertEqual(requests, [requests[0], requests[0]])
        self.assertEqual(requests[0][1]["operation_id"], attempt)
        character_id, = CampaignStore.read_existing(campaign)["characters"]
        self.assertEqual(created.focus, f"character-{character_id}")

    async def test_pause_invite_runs_real_password_and_pinned_quic_enrollment_over_the_tunnel(self):
        host_api, host, host_bridge = await self.start(HOST)
        guest_api, guest, guest_bridge = await self.start(GUEST)
        identity = link.make_server_identity()
        fingerprint = sha256(identity.certificate_pem.encode("utf-8")).hexdigest()
        store = self.enterContext(CampaignStore(self.directory / "campaign"))
        enrollment = direct_ip.Enrollment(store, identity, "fixture-build", 2, {"native_zones": True}, "test only")
        server = await link.start_host("127.0.0.1", 0, "127.0.0.1", 32123, identity,
                                       lambda _: {"accepted": False}, lambda _: None, enroll=enrollment)
        self.addAsyncCleanup(server.close)
        pause_token = "a" * 32
        host_api.overlay = False
        async with host.playing(role="host"), host.host_panel(
            host_bridge, "127.0.0.1", server.address[1], identity.certificate_pem, Mock(), access="friends",
            pause_token=lambda: pause_token,
        ):
            offer = host_bridge / steam_session.HOST_OFFER
            await self.ready(offer.exists)
            self.assertEqual(offer.read_text(), f"1\t{pause_token}\tready\n")
            runtime.write_text(host_bridge / steam_session.HOST_INVITE, f"1\t{'b' * 32}\tinvite\n", newline="\n")
            await self.ready(lambda: not (host_bridge / steam_session.HOST_INVITE).exists())
            self.assertEqual(host.transport.lobby, LOBBY)
            self.assertIsNone(host_api.invited)
            self.assertEqual(host_api.lobby_access, "friends")
            self.assertEqual(host_api.presence, LOBBY)
            runtime.write_text(host_bridge / steam_session.HOST_INVITE, f"1\t{pause_token}\tinvite\n", newline="\n")
            await self.ready(lambda: offer.exists() and offer.read_text().endswith("\tfriends\n"))
            self.assertEqual(host_api.presence, LOBBY)
            connect = f"+connect_lobby {LOBBY}".encode("ascii").ljust(256, b"\x00")
            guest_api.callbacks.append((_CALLBACK_FRIEND_JOIN, struct.pack("<Q", HOST) + connect, 0))
            join = guest_bridge / steam_session.JOIN_OFFER
            await self.ready(join.exists)
            _, nonce, port, _ = join.read_text().strip().split("\t")
            port = int(port)
            self.assertEqual(guest.fingerprint_for("127.0.0.1", port), fingerprint)
            self.assertIsNone(guest.fingerprint_for("127.0.0.1", port + 1))
            runtime.write_text(guest_bridge / steam_session.JOIN_OPENED, f"1\t{nonce}\topened\n", newline="\n")
            await self.ready(lambda: not join.exists())

            async def connect(password, pin=fingerprint):
                return await direct_ip.connect(guest_bridge, "127.0.0.1", port, password, "fixture-build", 2,
                                               verified_fingerprint=pin, require_trust=True)

            with self.assertRaisesRegex(direct_ip.Refused, "fingerprint"):
                await connect("test only", "0" * 64)
            with self.assertRaises(direct_ip.Refused) as refusal:
                await connect("")
            self.assertEqual(refusal.exception.reason, "direct_password_required")
            with self.assertRaises(direct_ip.Refused) as refusal:
                await direct_ip.connect(guest_bridge, "127.0.0.1", port, "test only", "other-build", 2,
                                        verified_fingerprint=fingerprint, require_trust=True)
            self.assertEqual(refusal.exception.reason, "incompatible_game_or_protocol")
            connection = await connect("test only")
            self.assertTrue(enrollment.authorized(connection.session()["guest_id"]))
            async with guest.playing("127.0.0.1", port, role="guest"):
                self.assertEqual(guest.transport.lobby, LOBBY)
            self.assertIsNone(guest.transport.lobby)
        self.assertFalse(offer.exists())
        self.assertIsNone(host_api.presence)

    async def test_pause_invite_explains_when_friends_can_join_after_presence_recovers(self):
        api, host, bridge = await self.start(HOST)
        identity = link.make_server_identity()
        token = "b" * 32
        api.overlay = False
        active = False
        original = api.set_join_presence

        def presence(lobby):
            return original(lobby) if lobby is None or active else False

        with patch.object(api, "set_join_presence", side_effect=presence):
            async with host.playing(role="host"), host.host_panel(
                bridge, "127.0.0.1", 9123, identity.certificate_pem, Mock(), access="friends",
                pause_token=lambda: token,
            ):
                offer = bridge / steam_session.HOST_OFFER
                await self.ready(offer.exists)
                runtime.write_text(bridge / steam_session.HOST_INVITE, f"1\t{token}\tinvite\n", newline="\n")
                await self.ready(lambda: offer.read_text().endswith("\toverlay\n"))
                active = True
                await self.ready(lambda: offer.read_text().endswith("\tfriends\n"), timeout=3)
                self.assertEqual(api.presence, LOBBY)

    async def test_confirmed_host_lobby_loss_republishes_the_running_campaign(self):
        await self.check_host_lobby_republish(departure_callback=True)

    async def test_silent_host_lobby_loss_republishes_the_running_campaign(self):
        await self.check_host_lobby_republish(departure_callback=False)

    async def check_host_lobby_republish(self, *, departure_callback):
        self.enterContext(patch.object(steam_session, "_HOST_LOBBY_RETRY_DELAY", .1))
        host_api, host, mailbox = await self.start(HOST, native_title=True)
        guest_api, guest, _ = await self.start(GUEST, native_title=True)
        identity = link.make_server_identity()
        fingerprint = sha256(identity.certificate_pem.encode("utf-8")).hexdigest()
        replacement_lobby = LOBBY + 1
        store = self.enterContext(CampaignStore(self.directory / "campaign"))
        control = self.enterContext(Control(self.directory / "host-run", resident=True))
        authority = service.Host(store, control, BUILD, identity, "127.0.0.1", 0, False, None,
                                 native_backend=None, native_events=False, native_guest=False)
        authority.last_game = {"state": "hosting", "map": OBSERVATORY}
        authority.last_seen = time.monotonic()
        enrollment = direct_ip.Enrollment(store, identity, BUILD, service.PROTOCOL, {"native_zones": True}, "",
                                          steam_profile=host.transport.peer_profile)
        server = await link.start_host("127.0.0.1", 0, "127.0.0.1", 32123, identity,
                                       authority.admit, authority.disconnected,
                                       on_request=authority.guest_request, enroll=enrollment)
        self.addAsyncCleanup(server.close)
        port = server.address[1]
        profile = self.directory / "guest-profile"
        profile.mkdir()
        panel = Mock()
        panel.take_pause_steam_invite.return_value = False

        async def join(lobby):
            row, = await guest.title_join.public_lobbies()
            self.assertEqual((row.lobby, row.compatible), (lobby, True))
            route = await guest.title_join.open_lobby(row.lobby)
            self.assertEqual(route.fingerprint, fingerprint)
            connection = await direct_ip.connect(profile, route.host, route.port, "", BUILD, service.PROTOCOL,
                                                 verified_fingerprint=route.fingerprint, require_trust=True)
            return route, connection

        async with host.playing(role="host"), host.host_panel(
            mailbox, "127.0.0.1", port, identity.certificate_pem, control, access="public",
            pause_token=lambda: "open-pause", native_invite=panel,
        ):
            await self.ready(lambda: host_api.presence == LOBBY)
            first_route, connection = await join(LOBBY)
            created = await service._character_catalog(connection.session(), "Returning Scout", "d" * 32)
            self.assertTrue(created["ok"], created)
            guest_id = connection.details["guest_id"]
            revision = store.status()["revision"]
            await guest.title_join.cancel_title_route(first_route)
            host_api.callbacks.append((steamworks.LOBBY_CHAT_UPDATE,
                                       struct.pack("<QQQI4x", LOBBY, GUEST, GUEST, 2), 0))
            await self.ready(lambda: not host_api.callbacks)
            self.assertEqual(host.transport.lobby, LOBBY)

            def create_lobby(*, access):
                if attempts.call_count == 1:
                    return 0
                self.assertEqual(access, "public")
                self.platform.members.add(HOST)
                host_api.callbacks.append((_CALLBACK_CREATED, struct.pack("<i4xQ", 1, replacement_lobby), 25))
                return 25

            with patch.object(host_api, "create_lobby", side_effect=create_lobby) as attempts:
                if departure_callback:
                    host_api.callbacks.append((steamworks.LOBBY_CHAT_UPDATE,
                                               struct.pack("<QQQI4x", LOBBY, HOST, HOST, 2), 0))
                    await self.ready(lambda: not host_api.callbacks)
                    self.assertEqual(host.transport.lobby, LOBBY)
                    self.assertEqual(attempts.call_count, 0)
                else:
                    # The SDK still reports the old owner, but the populated
                    # roster consistently omits that account.
                    self.enterContext(patch.object(host_api, "lobby_owner", return_value=HOST))
                    self.platform.members.add(OUTSIDER)
                self.platform.members.remove(HOST)
                await self.ready(lambda: host_api.presence == replacement_lobby, timeout=3)

            self.assertEqual(attempts.call_count, 2)
            self.assertEqual(host._role, "host")
            self.assertEqual(host.transport._host, ("127.0.0.1", port))
            self.assertEqual(host_api.left, [LOBBY])
            with patch.object(guest_api, "list_lobbies", return_value=(replacement_lobby,)):
                _, returning = await join(replacement_lobby)
            self.assertEqual(returning.details["guest_id"], guest_id)
            catalogue = await service._character_catalog(returning.session(), None, None)
            self.assertEqual(catalogue["characters"], [created["character"]])
            self.assertEqual(store.status()["revision"], revision)
            self.assertFalse(authority.stopping)

    async def test_native_pause_invites_friends_without_lua_files(self):
        api, session, mailbox = await self.start(HOST, native_title=True)
        token = "a" * 32
        presses = {"b" * 32}
        panel = Mock()
        accepted_offers = []

        def offer(current, state):
            if panel.offer_pause_steam_invite.call_count == 1:
                return False  # The native pause lease changed just before publishing.
            accepted_offers.append((current, state))
            return True

        def take_press(current):
            if current not in presses:
                return False
            presses.remove(current)
            return True

        panel.take_pause_steam_invite.side_effect = take_press
        panel.offer_pause_steam_invite.side_effect = offer
        async with session.playing(role="host"), session.host_panel(
            mailbox, "127.0.0.1", 32123, "fixture certificate", Mock(), access="invite",
            pause_token=lambda: token, native_invite=panel,
        ):
            await self.ready(lambda: accepted_offers == [(token, "ready")])
            self.assertEqual(panel.offer_pause_steam_invite.call_count, 2)
            self.assertIsNone(api.invited)
            self.assertIsNone(api.presence)
            api.overlay = False
            presses.add(token)
            await self.ready(lambda: (token, "overlay") in accepted_offers)
            self.assertNotIn((token, "friends"), accepted_offers)
            self.assertIsNone(api.presence)
            api.invited = None
            api.overlay = True
            presses.add(token)
            await self.ready(lambda: api.invited == LOBBY)
            panel.offer_pause_steam_invite.assert_any_call(token, "opening")
            self.assertEqual(presses, {"b" * 32})
            self.assertFalse((mailbox / steam_session.HOST_OFFER).exists())
            self.assertFalse((mailbox / steam_session.HOST_INVITE).exists())
        panel.offer_pause_steam_invite.assert_called_with(None, "ready")

    async def test_invite_only_character_admission_reaches_resident_ready_and_resumes_on_same_route(self):
        self.enterContext(patch.object(link, "PEER_IDLE_TIMEOUT", 1.5))
        host_api, host, host_mailbox = await self.start(HOST)
        guest_api, guest, guest_mailbox = await self.start(GUEST)
        build = "fixture-build"
        identity = link.make_server_identity()
        store = self.enterContext(CampaignStore(self.directory / "campaign"))
        host_control = self.enterContext(Control(self.directory / "host-run", resident=True))
        authority = service.Host(store, host_control, build, identity, "127.0.0.1", 0, False, None,
                                 native_backend=None, native_events=False, native_guest=False)
        authority.last_game = dict(state="hosting", map=OBSERVATORY)
        authority.last_seen = time.monotonic()
        enrollment = direct_ip.Enrollment(store, identity, build, service.PROTOCOL, {"native_zones": True}, "",
                                          steam_profile=host.transport.peer_profile)

        def admit(request):
            if not enrollment.authorized(request["guest_id"]):
                return {"accepted": False, "reason": "guest_unavailable"}
            return authority.admit(request)

        server = await link.start_host("127.0.0.1", 0, "127.0.0.1", 32123, identity,
                                       admit, authority.disconnected, on_request=authority.guest_request, enroll=enrollment)
        self.addAsyncCleanup(server.close)
        token = "a" * 32
        async with host.playing(role="host"), host.host_panel(
            host_mailbox, "127.0.0.1", server.address[1], identity.certificate_pem, host_control, access="invite",
            pause_token=lambda: token,
        ):
            await self.ready((host_mailbox / steam_session.HOST_OFFER).exists)
            runtime.write_text(host_mailbox / steam_session.HOST_INVITE, f"1\t{token}\tinvite\n", newline="\n")
            await self.ready(lambda: host_api.invited == LOBBY)
            self.assertEqual(host_api.lobby_access, "invite")
            self.assertIsNone(host_api.presence)
            guest_api.callbacks.append((_CALLBACK_INVITE, struct.pack("<QQ", LOBBY, HOST), 0))
            offer = guest_mailbox / steam_session.JOIN_OFFER
            await self.ready(offer.exists)
            _, nonce, port_text, _ = offer.read_text().split()
            address, port = "127.0.0.1", int(port_text)
            runtime.write_text(guest_mailbox / steam_session.JOIN_OPENED, f"1\t{nonce}\topened\n", newline="\n")
            await self.ready(lambda: not offer.exists())
            pin = guest.fingerprint_for(address, port)
            self.assertEqual(pin, sha256(identity.certificate_pem.encode("utf-8")).hexdigest())

            connection = await direct_ip.connect(guest_mailbox, address, port, "", build, service.PROTOCOL,
                                                 verified_fingerprint=pin, require_trust=True)
            catalog = await service._character_catalog(connection.session(), None, None)
            creator = {"name": "Fixture Guest", "steam_account": str(GUEST)}
            self.assertEqual(catalog, {"ok": True, "characters": [], "creator": creator})
            created = await service._character_catalog(connection.session(), "Invite Scout", "b" * 32)
            self.assertTrue(created["ok"], created)
            character = created["character"]["character_id"]
            self.assertEqual(await service._character_catalog(connection.session(), None, None),
                             {"ok": True, "characters": [created["character"]], "creator": creator})
            self.assertEqual(CampaignStore.read_existing(self.directory / "campaign")["guests"][connection.details["guest_id"]]
                             ["steam_account"], str(GUEST))
            avatar, = (await host.profile_avatars({str(GUEST)})).values()
            self.assertTrue(avatar.startswith("89504e470d0a1a0a0000000d494844520000002000000020"))
            invite = connection.session(character)
            guest_id = invite["guest_id"]

            # The installed title's file stays at the solo menu while its child has the resident game frame.
            saved = guest_mailbox / "Saved"
            saved.mkdir()
            bridge = runtime.Bridge(guest_mailbox, Mock(poll=Mock(return_value=None)))
            sequence = 1
            live_game = None
            finish = asyncio.Event()
            guest_run = self.directory / "guest-run"
            transport = await link.start_client()
            self.addAsyncCleanup(transport.close)
            client = None

            def file_snapshot():
                nonlocal sequence
                if live_game is None:
                    sequence += 1
                data = stock_title(sequence)
                data["save_scope"] = None
                data[native_title_entry.PANEL_KEY] = dict(state="ready", mounted=True, actions=["join"])
                data[native_title_entry.STARTUP_KEY] = dict(map=data["map"], sequence=sequence, saved_directory=str(saved))
                return data

            async def join():
                nonlocal client, live_game
                async with guest.playing(address, port, role="guest"):
                    with Control(guest_run, resident=True) as control:
                        client = service.Client(control, transport, invite, bridge, allowed_maps=frozenset({OBSERVATORY}))
                        result = await client.connect()
                        self.assertEqual((result["character_id"], result["resumed"]), (character, False))
                        live_game = dict(mode="client", state="connected", map=OBSERVATORY, sequence=sequence + 1,
                                         save_scope=character, server_connection=True)
                        control.status(role="client", active=True, state="connected", character_id=character,
                                       gameplay_fresh=True, link_connected=transport.connected, game=live_game)
                        try:
                            await finish.wait()
                        finally:
                            live_game = None
                            control.status(role="client", active=False, state="stopped")

            bridge.snapshot = file_snapshot
            read_game = Mock(return_value=None)
            plan = SessionPlan(join, lambda: control_status(guest_run), lambda frame: frame.get("character_id") == character
                               and frame.get("gameplay_fresh") is True, read_game=read_game)
            title = TitleSession(bridge, {"join": plan}, resident=True, title_saved_directory=saved,
                                 on_title_ready=Mock(), poll_interval=.01)
            task = asyncio.create_task(title.run())
            self.addAsyncCleanup(self.stop_browser, task)

            def title_state():
                path = guest_mailbox / STATUS_FILE
                return runtime.read_json(path) if path.exists() else {}

            await self.ready(lambda: title_state().get("state") == "offered")
            generation = (guest_mailbox / DESCRIPTOR_FILE).read_text().split("\t")[1]
            runtime.write_text(guest_mailbox / REQUEST_FILE, f"1\t{generation}\t{'c' * 32}\tjoin\n", newline="\n")
            await self.ready(lambda: read_game.called or title_state().get("last_failure"))
            self.assertTrue(read_game.called, title_state())
            self.assertEqual(title_state()["state"], "starting")
            read_game.return_value = live_game
            await self.ready(lambda: title_state().get("state") == "ready" or title_state().get("last_failure"))
            status = title_state()
            self.assertEqual((status["state"], status.get("progress")), ("ready", "connected"), status)
            self.assertEqual(bridge.snapshot()["map"], native_title_entry.MAP)
            self.assertTrue(server.connected(guest_id))
            lease_id = authority.guest["lease_id"]
            host_endpoint, guest_endpoint = server.guest_endpoint(guest_id), transport.address

            self.platform.owner = 0
            host.transport._refresh_roster()
            guest.transport._refresh_roster()
            await self.ready(lambda: authority.guest["disconnected"] is not None and not transport.connected)
            reserved, = store.status()["leases"]
            self.assertEqual((reserved["state"], reserved["character_id"]), ("reserved", character))
            self.assertEqual((host.transport.lobby, guest.transport.lobby), (LOBBY, LOBBY))
            self.assertEqual(title_state()["state"], "ready")

            self.platform.owner = HOST
            host.transport._refresh_roster()
            guest.transport._refresh_roster()
            resumed = await client.connect()
            self.assertEqual((resumed["resumed"], resumed["character_id"]), (True, character))
            self.assertEqual(authority.guest["lease_id"], lease_id)
            self.assertEqual((server.guest_endpoint(guest_id), transport.address), (host_endpoint, guest_endpoint))
            self.assertEqual(guest.fingerprint_for(address, port), pin)
            self.assertTrue(server.connected(guest_id))
            self.assertIsNone(title_state()["last_failure"])
            finish.set()
            await self.ready(lambda: title_state().get("state") == "offered")
            self.assertIsNone(title_state()["last_failure"])

    async def test_public_lobby_browser_search_and_selection_use_the_steam_join_route(self):
        _, host, _ = await self.start(HOST)
        guest_api, guest, bridge = await self.start(GUEST)
        fingerprint = "e" * 64
        await host.transport.host(32124, fingerprint=fingerprint, access="public")
        self.assertEqual(guest_api.lobby_owner(LOBBY), 0)
        browser = asyncio.create_task(steam_browser.serve(bridge, guest.transport, guest.open_lobby, guest.pump))
        self.addAsyncCleanup(self.stop_browser, browser)
        await asyncio.sleep(0)
        generation, token = "a" * 32, "b" * 32
        runtime.write_text(bridge / DESCRIPTOR_FILE, f"1\t{generation}\thost,join\t{int(time.time()) + 8}\n")
        request, result = bridge / steam_browser.REQUEST, bridge / steam_browser.RESPONSE
        prefix, response = f"1\t{generation}\t{token}\t", f"3\t{generation}\t{token}\t"
        selection = str(LOBBY)

        async def exchange(action, expected):
            runtime.write_text(request, prefix + action + "\n", newline="\n")
            await self.ready(lambda: result.exists() and result.read_text() == response + expected)

        del self.platform.metadata[_BUILD_KEY]
        await exchange("search", f"ready\t1\n{LOBBY}\tFixture Host\t-\t0\n")
        await exchange(selection, "incompatible\t0\n")
        self.platform.metadata[_BUILD_KEY] = f"rc-abc1234:{'2' * 64}"
        await exchange("search", f"ready\t1\n{LOBBY}\tFixture Host\trc-abc1234\t0\n")
        await exchange(selection, "incompatible\t0\n")
        self.platform.metadata[_BUILD_KEY] = f"{VERSION}:{BUILD}"
        await exchange("search", f"ready\t1\n{LOBBY}\tFixture Host\t{VERSION}\t1\n")
        with patch.object(guest_api, "join_lobby", wraps=guest_api.join_lobby) as join:
            await exchange(str(LOBBY + 1), "unavailable\t0\n")
            join.assert_not_called()
        self.assertEqual(guest_api.lobby_owner(LOBBY), 0)
        offer = bridge / steam_session.JOIN_OFFER
        self.platform.metadata[_BUILD_KEY] = f"rc-abc1234:{'2' * 64}"
        # A previously returned error frame can have the same contents.
        result.unlink()
        await exchange(selection, "unavailable\t0\n")
        notice, nonce, local, remote, expiry, source = offer.read_text().split()
        self.assertEqual((notice, nonce, local, remote, source), ("2", token, VERSION, "rc-abc1234", "browser"))
        self.assertGreater(int(expiry), time.time())
        self.assertIsNone(guest.transport.lobby)

        mismatch_notice = offer.read_bytes()
        self.platform.metadata[_BUILD_KEY] = f"{VERSION}:{BUILD}"
        discovery_time = [time.monotonic()]
        with patch.object(steam_browser, "time", SimpleNamespace(time=time.time, monotonic=lambda: discovery_time[0])):
            await exchange("search", f"ready\t1\n{LOBBY}\tFixture Host\t{VERSION}\t1\n")
            discovery_time[0] += steam_browser._LIST_LIFETIME
            with patch.object(guest_api, "join_lobby", wraps=guest_api.join_lobby) as join:
                await exchange(selection, "expired\t0\n")
                join.assert_not_called()
            self.assertEqual(offer.read_bytes(), mismatch_notice)

        fresh = "d" * 32
        prefix, response = f"1\t{generation}\t{fresh}\t", f"3\t{generation}\t{fresh}\t"
        await exchange("search", f"ready\t1\n{LOBBY}\tFixture Host\t{VERSION}\t1\n")
        await exchange(selection, "joined\t0\n")
        await self.ready(offer.exists)
        self.assertEqual(guest_api.lobby_owner(LOBBY), HOST)
        _, nonce, port, _, source = offer.read_text().split()
        self.assertEqual((nonce, source), (fresh, "browser"))
        self.assertEqual(guest.fingerprint_for("127.0.0.1", int(port)), fingerprint)

        cancel = bridge / steam_session.BROWSER_CANCEL
        runtime.write_text(cancel, f"1\t{'c' * 32}\tcancel\n", newline="\n")
        await self.ready(lambda: not cancel.exists())
        self.assertEqual(guest.transport.lobby, LOBBY)
        self.assertTrue(offer.exists())
        runtime.write_text(cancel, f"1\t{fresh}\tcancel\n", newline="\n")
        await self.ready(lambda: guest.transport.lobby is None)
        self.assertFalse(offer.exists())
        self.assertEqual(host.transport.lobby, LOBBY)

    @staticmethod
    async def stop_browser(browser):
        browser.cancel()
        await asyncio.gather(browser, return_exceptions=True)

    async def test_reopened_public_browser_supersedes_unanswered_search_and_uses_fresh_selection(self):
        _, host, _ = await self.start(HOST)
        guest_api, guest, bridge = await self.start(GUEST)
        await host.transport.host(32124, fingerprint="e" * 64, access="public")
        browser = asyncio.create_task(steam_browser.serve(bridge, guest.transport, guest.open_lobby, guest.pump))
        self.addAsyncCleanup(self.stop_browser, browser)
        await asyncio.sleep(0)

        generation, previous, latest = "a" * 32, "b" * 32, "c" * 32
        runtime.write_text(bridge / DESCRIPTOR_FILE, f"1\t{generation}\thost,join\t{int(time.time()) + 8}\n")
        request, result = bridge / steam_browser.REQUEST, bridge / steam_browser.RESPONSE

        def submit(token, action):
            runtime.write_text(request, f"1\t{generation}\t{token}\t{action}\n", newline="\n")

        with patch.object(guest_api, "request_lobbies", side_effect=(81, 82)) as searches:
            submit(previous, "search")
            await self.ready(lambda: searches.call_count == 1)
            submit(latest, "search")
            await self.ready(lambda: searches.call_count == 2)
            self.assertEqual(guest_api.discarded_searches, [81])
            self.assertFalse(result.exists())

            # A late old callback must have no effect on the new view or its selection.
            guest_api.callbacks.extend([
                (_CALLBACK_MATCH_LIST, struct.pack("<I", 0), 81),
                (_CALLBACK_MATCH_LIST, struct.pack("<I", 1), 82),
            ])
            listing = f"3\t{generation}\t{latest}\tready\t1\n{LOBBY}\tFixture Host\t{VERSION}\t1\n"
            await self.ready(lambda: result.exists() and result.read_text() == listing)
            submit(previous, str(LOBBY))
            await self.ready(lambda: not request.exists())
            self.assertEqual(result.read_text(), listing)
            self.assertIsNone(guest.transport.lobby)

            submit(latest, str(LOBBY))
            await self.ready(lambda: result.read_text() == f"3\t{generation}\t{latest}\tjoined\t0\n")
            self.assertEqual(guest.transport.lobby, LOBBY)

    async def test_public_join_back_discards_a_delayed_steam_callback_without_cancelling_invites(self):
        _, host, _ = await self.start(HOST)
        guest_api, guest, bridge = await self.start(GUEST)
        await host.transport.host(32124, fingerprint="e" * 64, access="public")
        browser = asyncio.create_task(steam_browser.serve(bridge, guest.transport, guest.open_lobby, guest.pump))
        self.addAsyncCleanup(self.stop_browser, browser)
        await asyncio.sleep(0)
        generation, token, wrong_token = "a" * 32, "b" * 32, "c" * 32
        runtime.write_text(bridge / DESCRIPTOR_FILE, f"1\t{generation}\thost,join\t{int(time.time()) + 8}\n")
        request, response = bridge / steam_browser.REQUEST, bridge / steam_browser.RESPONSE
        cancel, offer = bridge / steam_session.BROWSER_CANCEL, bridge / steam_session.JOIN_OFFER
        command, result = f"1\t{generation}\t{token}\t", f"3\t{generation}\t{token}\t"
        runtime.write_text(request, command + "search\n", newline="\n")
        await self.ready(lambda: response.exists() and response.read_text().startswith(result + "ready\t1\n"))

        handle = 81
        with patch.object(guest_api, "join_lobby", return_value=handle) as join:
            runtime.write_text(request, command + f"{LOBBY}\n", newline="\n")
            await self.ready(lambda: join.call_count == 1)

            runtime.write_text(cancel, f"1\t{wrong_token}\tcancel\n", newline="\n")
            await self.ready(lambda: not cancel.exists())
            self.assertFalse(guest.transport._calls[handle].result.done())
            self.assertFalse(offer.exists())

            runtime.write_text(cancel, f"1\t{token}\tcancel\n", newline="\n")
            await self.ready(lambda: response.read_text() == result + "unavailable\t0\n")
            self.assertFalse(offer.exists())
            self.assertIsNone(guest.transport.lobby)
            self.assertEqual(runtime.read_json(bridge / steam_session.STATUS)["state"], "ready")

        fresh_lobby = LOBBY + 1
        guest_api.callbacks.append((_CALLBACK_INVITE, struct.pack("<QQ", fresh_lobby, HOST), 0))
        await self.ready(lambda: not guest_api.callbacks and guest.transport.pending_invites.empty())
        self.assertFalse(offer.exists())
        self.assertEqual(runtime.read_json(bridge / steam_session.STATUS)["state"], "ready")

        self.platform.members.add(GUEST)
        guest_api.callbacks.append((_CALLBACK_ENTER, struct.pack("<QIB3xI4x", LOBBY, 0, 0, 1), handle))
        await self.ready(offer.exists)
        kind, invite_nonce, _, _ = offer.read_text().split()
        self.assertEqual(kind, "1")
        self.assertNotIn(invite_nonce, {token, wrong_token})
        self.assertEqual(guest_api.left, [LOBBY])
        self.assertEqual(guest.transport.lobby, fresh_lobby)
        self.assertEqual(host.transport.lobby, LOBBY)

    async def test_cancel_releases_only_the_current_join_offer_and_allows_a_fresh_invite(self):
        _, host, _ = await self.start(HOST)
        guest_api, guest, bridge = await self.start(GUEST)
        await host.transport.host(32124, fingerprint="d" * 64)
        guest_api.callbacks.append((_CALLBACK_INVITE, struct.pack("<QQ", LOBBY, HOST), 0))
        offer = bridge / steam_session.JOIN_OFFER
        await self.ready(offer.exists)
        nonce = offer.read_text().split("\t")[1]
        runtime.write_text(bridge / steam_session.JOIN_OPENED, f"1\t{nonce}\topened\n", newline="\n")
        await self.ready(lambda: not offer.exists())
        cancel = bridge / steam_session.JOIN_CANCEL
        runtime.write_text(cancel, f"1\t{'c' * 32}\tcancel\n", newline="\n")
        await self.ready(lambda: not cancel.exists())
        self.assertEqual(guest.transport.lobby, LOBBY)
        runtime.write_text(cancel, f"1\t{nonce}\tcancel\n", newline="\n")
        await self.ready(lambda: guest.transport.lobby is None)
        self.assertFalse(offer.exists())
        self.assertEqual(host.transport.lobby, LOBBY)
        guest_api.callbacks.append((_CALLBACK_INVITE, struct.pack("<QQ", LOBBY, HOST), 0))
        await self.ready(offer.exists)
        _, replacement, port, _ = offer.read_text().split()
        self.assertNotEqual(replacement, nonce)
        self.assertEqual(guest.fingerprint_for("127.0.0.1", int(port)), "d" * 64)
        runtime.write_text(cancel, f"1\t{nonce}\tcancel\n", newline="\n")
        await self.ready(lambda: not cancel.exists())
        self.assertTrue(offer.exists())
        self.assertEqual(guest.transport.lobby, LOBBY)

    async def test_failed_resident_title_observation_releases_the_claimed_steam_route(self):
        _, host, _ = await self.start(HOST)
        _, guest, bridge = await self.start(GUEST)
        await host.transport.host(32124, fingerprint="d" * 64)
        self.assertTrue(await guest.open_lobby(LOBBY))
        offer = bridge / steam_session.JOIN_OFFER
        _, _, port, _ = offer.read_text().split()
        connection = direct_ip.Connection({"host": "127.0.0.1", "port": int(port)})
        settings = Mock()
        settings.resolve.return_value = connection
        engine = Mock(observe_title=AsyncMock(side_effect=RuntimeError("Title changed before startup")))
        claim = SimpleNamespace(join_settings=("b" * 32, bridge.name, "character"), generation="c" * 32)
        with (patch("tools.silverfish.title_join_settings.TitleJoinSettings", return_value=settings),
              patch.object(embedded_startup, "EmbeddedEngine", return_value=engine)):
            plan, _ = embedded_startup._resident_direct_join_plan(self.directory, bridge, bridge, bridge, True, steam=guest)
            with self.assertRaisesRegex(RuntimeError, "Title changed"):
                await plan.resolve_claim(claim).start()
        self.assertFalse(offer.exists())
        self.assertIsNone(guest.transport.lobby)
        self.assertIsNone(guest.fingerprint_for("127.0.0.1", int(port)))
        self.assertEqual(host.transport.lobby, LOBBY)

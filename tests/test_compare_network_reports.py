import csv
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest

from tools import compare_network_reports as reports


class DisplayPacingTests(unittest.TestCase):
    def test_bandwidth_peaks_use_full_windows_and_the_selected_adapter_type(self):
        wifi, ethernet = reports.METRICS["wifi"], reports.METRICS["ethernet"]
        common = {"map": "Depot", "lobby_members": 3}
        wifi_peak = {**common, reports.START: 1000, reports.END: 2000, wifi: 500_000, ethernet: 100}
        ethernet_peak = {**common, reports.START: 2000, reports.END: 3000, wifi: 10_000, ethernet: 900_000}
        loading = {reports.START: 3000, reports.END: 4000, "map": None, "lobby_members": None, wifi: 50_000}
        shutdown = {**common, reports.START: 4000, reports.END: 4020, wifi: 100_000}
        self.assertIs(reports.peak_window([wifi_peak, ethernet_peak, loading, shutdown], wifi), wifi_peak)
        self.assertIs(reports.peak_window([wifi_peak, ethernet_peak, loading, shutdown], ethernet), ethernet_peak)
        self.assertIs(reports.peak_window([loading, shutdown], wifi), loading)
        self.assertIs(reports.peak_window([shutdown], wifi), shutdown)
        self.assertIsNone(reports.peak_window([{**common, reports.START: 1, reports.END: 2}], wifi))

        report = {"sample_timeline": {"omitted_intervals": 0}}
        seats = [(Path("host.json"), report, [wifi_peak, ethernet_peak, loading, shutdown]),
                 (Path("guest.json"), report, [{**wifi_peak, wifi: 120_000}])]
        compared = reports.comparison(seats, None, "wifi")
        self.assertEqual(compared["reports"][0]["receive_bps"]["adapter_wifi_peak_received"], 4_000_000)
        self.assertEqual(compared["reports"][1]["receive_bps"]["adapter_wifi_peak_received"], 960_000)
        self.assertEqual(reports.comparison(seats, 4001, "wifi")["reports"][0]["window"], shutdown)

    def test_presentation_uses_the_selected_windows_and_keeps_swapchains_separate(self):
        folder = Path(self.enterContext(TemporaryDirectory()))
        host, guest = folder / "host.json", folder / "guest.json"
        presentmon = folder / "guest-present.csv"
        with presentmon.open("w", newline="", encoding="utf-8") as file:
            rows = csv.writer(file)
            rows.writerow(("Application", "ProcessID", "SwapChainAddress", "CPUStartQPCTime",
                           "FrameTime", "GPUBusy", "DisplayLatency", "DisplayedTime"))
            game = "SilverFish-Win64-Shipping.exe"
            rows.writerows([
                (game, 14, "0x1", 40, 7, 2, 10, 15),
                (game, 14, "0x1", 110, 16, 4, 5, 16),
                (game, 14, "0x1", 125, 18, 6, 5, 16),
                (game, 14, "0x1", 130, 12, 3, "NA", "NA"),
                (game, 14, "0x2", 450, 8, 2, 3, 10),
                (game, 14, "0x1", 999, 8, 2, 150, 12),
                (game, 14, "0x1", 1100, 900, 800, 10, 1000),
                ("Other.exe", 42, "0x3", 114, 500, 400, 5, 500),
            ])
        host_window = {reports.START: 1100, reports.END: 1980, "map": "Depot", "lobby_members": 3}
        guest_window = {**host_window, reports.START: 1060, reports.END: 2010}
        metadata = {"sample_timeline": {"omitted_intervals": 0}}
        data = [(host, metadata, [host_window]),
                (guest, {**metadata, "qpc_unix_offset_ms": 1000}, [guest_window])]
        result = reports.comparison(data, 1200, "adapter", {guest.resolve(): presentmon})
        first, second = result["reports"]
        self.assertNotIn("presentation", first)
        self.assertEqual(second["overlap_ms"], 880)
        chain, small_chain = second["presentation"]["swapchains"]
        self.assertEqual(chain, {
            "pid": 14, "swapchain": "0x1", "cpu_frame": {"samples": 4, "p95_us": 18000, "max_us": 18000},
            "gpu_busy": {"samples": 4, "p95_us": 6000, "max_us": 6000},
            "displayed_frame": {"samples": 3, "p95_us": 16000, "max_us": 16000},
        })
        self.assertEqual((small_chain["swapchain"], small_chain["displayed_frame"]["samples"]), ("0x2", 1))

    def test_presentation_requires_a_matching_clock_and_the_required_columns(self):
        folder = Path(self.enterContext(TemporaryDirectory()))
        capture = folder / "partial.csv"
        capture.write_text("Application,ProcessID,CPUStartDateTime\n", encoding="utf-8")
        window = {reports.START: 0, reports.END: 1000}
        with self.assertRaisesRegex(ValueError, "Windows QPC clock offset"):
            reports.presentation_window(capture, {}, window)
        with self.assertRaisesRegex(ValueError, "--qpc_time_ms"):
            reports.presentation_window(capture, {"qpc_unix_offset_ms": 1000}, window)

    def test_display_peak_matches_the_on_screen_start_across_seats(self):
        folder = Path(self.enterContext(TemporaryDirectory()))
        host, guest = folder / "host.json", folder / "guest.json"
        capture = folder / "host-present.csv"
        game = "SilverFish-Win64-Shipping.exe"
        with capture.open("w", newline="", encoding="utf-8") as file:
            rows = csv.writer(file)
            rows.writerow(("Application", "ProcessID", "SwapChainAddress", "CPUStartQPCTime",
                           "FrameTime", "GPUBusy", "DisplayLatency", "DisplayedTime"))
            rows.writerows([
                (game, 14, "0x1", 40, 7, 2, 10, 200),     # Outside qualified gameplay.
                (game, 14, "0x1", 90, 16, 4, 20, 75),     # CPU started before the selected sample.
                (game, 14, "0x1", 125, 21, 4, "NA", "NA"),
                ("Other.exe", 42, "0x3", 125, 21, 4, 10, 300),
                (game, 14, "0x2", 225, 8, 2, 10, 40),
            ])
        metadata = {"sample_timeline": {"omitted_intervals": 0}, "qpc_unix_offset_ms": 1000}
        depot = {"map": "Depot", "lobby_members": 3}
        title = {reports.START: 1000, reports.END: 1100, "map": None, "lobby_members": None}
        hitch = {**depot, reports.START: 1100, reports.END: 1200}
        later = {**depot, reports.START: 1200, reports.END: 1300}
        peer_at_start = {**depot, reports.START: 1080, reports.END: 1130}
        peer_after_start = {**depot, reports.START: 1130, reports.END: 1230}
        data = [(host, metadata, [title, hitch, later]),
                (guest, metadata, [peer_at_start, peer_after_start])]
        result = reports.comparison(data, None, "display", {host.resolve(): capture})
        self.assertEqual(result["selected_by"], "display")
        self.assertEqual(result["reference_display"], {
            "pid": 14, "swapchain": "0x1", "start_utc": reports.utc_display(1110),
            "end_utc": reports.utc_display(1185), "displayed_us": 75000,
        })
        self.assertEqual(result["reports"][0]["window"], hitch)
        self.assertEqual(result["reports"][1]["window"], peer_at_start)
        self.assertEqual(result["reports"][1]["overlap_ms"], 30)
        with self.assertRaisesRegex(ValueError, "for the first report"):
            reports.comparison(data, None, "display", {guest.resolve(): capture})
        with self.assertRaisesRegex(ValueError, "no displayed frames starting during gameplay"):
            reports.comparison([(host, metadata, [title])], None, "display", {host.resolve(): capture})

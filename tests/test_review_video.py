import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from tests import review_video as video


class ReviewVideoTests(unittest.TestCase):
    def setUp(self):
        root = tempfile.TemporaryDirectory()
        self.addCleanup(root.cleanup)
        self.root = Path(root.name).resolve()
        self.case = self.root / "take"
        self.case.mkdir()

    def test_disabled_is_inert(self):
        recorder = video.Review(self.case, False)
        with patch.object(video, "maintain", side_effect=AssertionError):
            recorder.start()
            recorder.mark("Invisible")
        self.assertEqual(recorder.markers, [])
        self.assertEqual(list(self.case.iterdir()), [])

    def test_interrupted_last_write_is_retained_and_cannot_extend_coverage(self):
        complete = self.case / "ScreenShot00000.png"
        complete.write_bytes(b"\x89PNG\r\n\x1a\n\0\0\0\0IEND\xaeB\x60\x82")
        last = self.case / "ScreenShot00001.png"
        for data in (b"", b"\x89PNG" + b"x" * 30):
            last.write_bytes(data)
            stop = 12 * video.PERIOD
            streams = {"guest": [(1, complete), (stop, last)], "host": [(stop, complete)]}
            self.assertEqual(video._trim_interrupted(streams), {"guest": {"file": last.name, "time_ns": stop}})
            self.assertEqual(streams["guest"], [(1, complete)])
            self.assertIn("guest", video.coverage_error(streams, dict(passed=True, markers=[(stop, "Stop")])))
            self.assertEqual(last.read_bytes(), data)

    def test_shared_clock_blanks_missing_views_without_looking_ahead(self):
        origin = 1700000000000000000
        stamps = [origin + 1, origin + 7 * video.PERIOD]
        self.assertEqual(video.sequence(stamps, origin, 8), [None, 0, 0, 0, 0, 0, None, 1])

    def test_failed_recording_is_protected_until_explicitly_resolved(self):
        movie = self.case / video.MOVIE
        movie.write_bytes(b"review")
        row = dict(case=self.case.name, sha256=video._hash(movie), disposition="protected",
                   passed=False, markers=[], views={}, duration=2)
        (self.case / video.INDEX).write_text(json.dumps(row))
        cutoff = movie.stat().st_mtime + video.WEEK
        with self.assertRaises(ValueError):
            video.disposition(self.case, "reviewed", "An open bug")
        self.assertEqual(video.maintain(self.root, now=cutoff), 6)
        video.disposition(self.case, "resolved", "<fixed>")
        page = self.case / "review.html"
        self.assertIn("&lt;fixed&gt;", page.read_text(encoding="utf-8"))
        self.assertEqual(video.maintain(self.root, now=cutoff - 1), 6)
        self.assertEqual(video.maintain(self.root, now=cutoff), 0)
        self.assertFalse(page.exists())
        self.assertTrue((self.case / video.INDEX).exists())

    def test_changed_or_unregistered_clip_is_never_evicted(self):
        movie = self.case / video.MOVIE
        movie.write_bytes(b"changed")
        cutoff = movie.stat().st_mtime + video.WEEK
        self.assertEqual(video.maintain(self.root, now=cutoff), 7)
        (self.case / video.INDEX).write_text(json.dumps(
            dict(case=self.case.name, sha256="0"*64, disposition="reviewed")))
        self.assertEqual(video.maintain(self.root, now=cutoff), 7)

    def test_quota_refuses_take_before_launch(self):
        with patch.object(video.shutil, "which", return_value="ffmpeg"), \
                patch.object(video, "maintain", return_value=video.LIMIT):
            with self.assertRaisesRegex(RuntimeError, "Insufficient"):
                video.Review(self.case, True).start()

    def test_short_or_one_sided_take_cannot_substitute_for_final_step(self):
        timing = dict(passed=True, markers=[(10 * video.PERIOD, "Stop")])
        views = {"guest": [(0, None)]}
        self.assertIn("Incomplete", video.coverage_error(views, timing))
        views["host"] = [(9 * video.PERIOD, None)]
        self.assertIn("guest", video.coverage_error(views, timing))
        views["guest"] = [(10 * video.PERIOD, None)]
        self.assertIsNone(video.coverage_error(views, timing))

    def test_missing_view_does_not_manufacture_success(self):
        (self.case / video.TIMING).write_text(json.dumps(dict(case="take", start=1, stop=10)))
        with self.assertRaisesRegex(RuntimeError, "No isolated screenshots"):
            video.encode(self.case)
        self.assertFalse((self.case / video.MOVIE).exists())

"""Offline checks for the repository's download index."""

from io import BytesIO
import json
from pathlib import Path
import runpy
import unittest
from unittest.mock import patch
from urllib.parse import parse_qs, urlsplit


# The packaged worker supplies tools.silverfish but not this maintainer script.
SCRIPT = Path(__file__).resolve().parents[1] / "tools" / "release_index.py"
RELEASES = "https://github.com/hypnotoadtrance/silverfish-coop/releases"
RC_TAG = "v20270102.45518.0-rc.ga30bbd9"
RC_ZIP = "Silverfish-Coop-RC-a30bbd9.zip"


def release(tag, archive, *, prerelease=False, day=1, number=1):
    return {
        "id": number, "draft": False, "prerelease": prerelease, "tag_name": tag,
        "published_at": f"2027-01-{day:02d}T04:56:38Z",
        "assets": [{"name": archive, "state": "uploaded", "size": 1024,
                    "browser_download_url": f"{RELEASES}/download/{tag}/{archive}"}],
    }


class ReleaseIndexTests(unittest.TestCase):
    def test_latest_downloads_are_separate_and_history_spans_pages_in_publication_order(self):
        candidate = release(RC_TAG, RC_ZIP, prerelease=True, day=3, number=4)
        older = release("v1.0.0", "Silverfish-Coop-v1.0.0.zip", day=2, number=2)
        stable = release("v1.1.0", "Silverfish-Coop-v1.1.0.zip", day=2, number=3)
        legacy = release("rc-c088f44", "Silverfish-Coop-RC-c088f44.zip", prerelease=True)
        pages = [[legacy, older, dict(stable, published_at=None)] + [dict(candidate, draft=True)] * 97,
                 [stable, candidate]]
        responses = [BytesIO(json.dumps(page).encode()) for page in pages]
        with patch("urllib.request.urlopen", side_effect=responses) as fetch:
            index = runpy.run_path(str(SCRIPT))
            rows = index["published_releases"]()
        self.assertEqual([parse_qs(urlsplit(call.args[0].full_url).query)["page"][0]
                          for call in fetch.call_args_list], ["1", "2"])
        self.assertEqual(rows, [candidate, stable, older, legacy])
        latest, history = index["render"](rows).split("## Download history")
        official, test = latest.split("## Latest test build")
        self.assertIn("## Latest stable release", official)
        self.assertIn(stable["assets"][0]["browser_download_url"], official)
        self.assertIn(candidate["assets"][0]["browser_download_url"], test)
        self.assertEqual(latest.count("/download/"), 2)
        downloads = [line for line in history.splitlines() if "/download/" in line]
        for row, line in zip(rows, downloads, strict=True):
            self.assertIn(f"({RELEASES}/tag/{row['tag_name']})", line)
            self.assertIn(row["assets"][0]["browser_download_url"], line)

    def test_unavailable_build_keeps_notes_and_falls_back_within_its_channel(self):
        render = runpy.run_path(str(SCRIPT))["render"]
        for current, previous, heading, absent in (
            (release(RC_TAG, RC_ZIP, prerelease=True),
             release("rc-c088f44", "Silverfish-Coop-RC-c088f44.zip", prerelease=True),
             "Latest test build", "Latest stable release"),
            (release("v1.1.0", "Silverfish-Coop-v1.1.0.zip"), release("v1.0.0", "Silverfish-Coop-v1.0.0.zip"),
             "Latest stable release", "Latest test build"),
        ):
            asset = current["assets"][0]
            url = asset["browser_download_url"]
            for assets in ([], [dict(asset, state="new")], [dict(asset, size=0)],
                           [dict(asset, name="other.zip")], [dict(asset, browser_download_url=url + "?other")]):
                with self.subTest(tag=current["tag_name"], assets=assets):
                    latest, history = render([dict(current, assets=assets), previous]).split("## Download history")
                    self.assertIn("## " + heading, latest)
                    self.assertNotIn("## " + absent, latest)
                    self.assertIn(previous["assets"][0]["browser_download_url"], latest)
                    self.assertIn(f"({RELEASES}/tag/{current['tag_name']}) | ZIP unavailable", history)
                    self.assertNotIn(url, latest + history)

    def test_malformed_or_misclassified_tags_cannot_supply_a_download(self):
        render = runpy.run_path(str(SCRIPT))["render"]
        for row in (release(RC_TAG, RC_ZIP), release("v1.0.0", "Silverfish-Coop-v1.0.0.zip", prerelease=True),
                    release("v1.0.0", RC_ZIP), release(RC_TAG, "Silverfish-Coop-RC-bbbbbbb.zip", prerelease=True),
                    release("v1.01.0", "Silverfish-Coop-v1.01.0.zip"),
                    release("v1.0.0-beta", "Silverfish-Coop-v1.0.0-beta.zip"),
                    release("rc-a30bbd9-extra", RC_ZIP, prerelease=True)):
            with self.subTest(tag=row["tag_name"]), self.assertRaisesRegex(RuntimeError, "matching uploaded ZIP"):
                render([row])

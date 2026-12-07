import asyncio
import threading
import unittest
from unittest.mock import AsyncMock, Mock, patch

from tools.silverfish import native_title_entry, release_update
from tools.silverfish.native_title_forms import Action, NativeTitleForms
from tools.silverfish.title_form_model import Choice, Page


INSTALLED = "a" * 40
NEW = "b" * 40


def release(revision=NEW, published="2026-12-05T23:30:20Z"):
    short = revision[:7]
    tag = f"v20261205.233000.0-rc.g{short}"
    archive = f"Silverfish-Coop-RC-{short}.zip"
    return {
        "draft": False, "tag_name": tag, "target_commitish": revision, "published_at": published,
        "assets": [{
            "name": archive, "state": "uploaded",
            "browser_download_url": f"https://github.com/hypnotoadtrance/silverfish-coop/releases/download/{tag}/{archive}",
        }],
    }


class ReleaseCheckTests(unittest.TestCase):
    def test_orders_by_publication_and_requires_an_ahead_revision(self):
        candidate = release()
        fake = release("c" * 40, "2026-12-05T23:40:20Z")
        fake["assets"][0]["browser_download_url"] = "https://example.com/download.zip"
        rows = [release(INSTALLED, "2026-12-05T23:00:00Z"), fake, candidate, {**release("d" * 40), "draft": True}]
        with patch.object(release_update, "_read", side_effect=[rows, {"status": "ahead"}]) as fetch:
            update = release_update.check(INSTALLED)
        self.assertEqual(update.version, "rc-bbbbbbb")
        self.assertEqual(fetch.call_args.args, (f"/compare/{INSTALLED}...{NEW}?per_page=1&page=2",))
        with patch.object(release_update.os, "startfile", create=True) as launch:
            update.open()
        launch.assert_called_once_with("https://github.com/hypnotoadtrance/silverfish-coop/releases/tag/" + candidate["tag_name"])
        for status in ("behind", "diverged", "identical"):
            with self.subTest(status=status), patch.object(release_update, "_read", side_effect=[rows, {"status": status}]):
                self.assertIsNone(release_update.check(INSTALLED))

    def test_current_offline_and_invalid_builds_are_quiet(self):
        with patch.object(release_update, "_read", return_value=[release(INSTALLED)]) as fetch:
            self.assertIsNone(release_update.check(INSTALLED))
            self.assertIsNone(release_update.check("developer"))
        fetch.assert_called_once_with("/releases?per_page=30")
        with patch.object(release_update, "_read", side_effect=TimeoutError):
            self.assertIsNone(release_update.check(INSTALLED))


class ReleaseNoticeTests(unittest.IsolatedAsyncioTestCase):
    async def test_failed_update_lookup_leaves_multiplayer_controls_available(self):
        wire = Mock(lease=7)
        host = Mock(open=AsyncMock(return_value=Page("host-menu", "Host", (Choice("back", "Back"),))),
                    close=AsyncMock())
        lookup = Mock(side_effect=RecursionError("invalid release reply"))
        forms = NativeTitleForms(wire, Mock(), None, host=host, release_check=lookup)
        frame = {native_title_entry.MENU_KEY: {"page": "multiplayer"}}
        with self.assertLogs("tools.silverfish.native_title_forms", level="WARNING") as logs:
            await forms.offer("title-1", ("host", "join"), frame)
            await asyncio.wait((forms._release_task,))
            await forms.offer("title-1", ("host", "join"), frame)
            await forms._handle(Action(1, "multiplayer", "host", {}), Mock())
            await forms.close()
        self.assertEqual(len(logs.output), 1)
        await forms.offer("title-2", ("host", "join"), frame)
        wire.offer.assert_called_with(7, 3)
        host.open.assert_awaited_once()
        lookup.assert_called_once_with()

    async def test_check_starts_in_multiplayer_and_does_not_delay_hosting(self):
        done = threading.Event()
        result = Mock(version="rc-bbbbbbb")

        def lookup():
            if not done.wait(timeout=4):
                raise TimeoutError("Release check was not allowed to finish")
            return result

        check = Mock(side_effect=lookup)
        wire = Mock(lease=7)
        host = Mock(open=AsyncMock(return_value=Page("host-menu", "Host", (Choice("back", "Back"),))),
                    close=AsyncMock())
        forms = NativeTitleForms(wire, Mock(), None, host=host, release_check=check)
        title = native_title_entry.MENU_KEY
        try:
            await forms.offer("title-1", ("host", "join"), {title: {"page": "modes"}})
            check.assert_not_called()
            await forms.offer("title-1", ("host", "join"), {title: {"page": "multiplayer"}})
            wire.offer.assert_called_with(7, 3)
            await forms._handle(Action(1, "multiplayer", "host", {}), Mock())
            host.open.assert_awaited_once()
            self.assertEqual(wire.reply.call_args.args[2].name, "host-menu")
        finally:
            done.set()
        await forms._release_task
        await forms.close()
        await forms.offer("title-2", ("host", "join"), {title: {"page": "multiplayer"}})
        wire.offer.assert_called_with(7, 11)
        check.assert_called_once_with()
        result.open.assert_not_called()
        await forms._handle(Action(2, "multiplayer", "release-update", {}), Mock())
        self.assertIn("rc-bbbbbbb", wire.reply.call_args.args[2].note)
        await forms._handle(Action(3, "release-update", "open-release", {}), Mock())
        result.open.assert_called_once_with()

import asyncio
from dataclasses import replace
import threading
import unittest

from tools.silverfish.title_handoff import HostDefaults
from tools.silverfish.title_host_campaigns import CampaignEntry
from tools.silverfish.title_host_forms import HostForms


ENTRY = CampaignEntry("FieldTrip", "Observatory", "2026-11-28 09:00:00", 2, "1" * 32, 7)
CHARACTER = ("aaaaaaaa-aaaa-4aaa-aaaa-aaaaaaaaaaaa", "Scout", "Steam Friend", "42")


def action(page, prefix):
    return next(choice.key for choice in page.choices if choice.key.startswith(prefix))


class HostFormsTests(unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        self.entry = ENTRY
        self.character = CHARACTER
        self.operations = []
        self.event_loop_thread = threading.get_ident()
        self.forms = HostForms(HostDefaults("StartingSave", "0.0.0.0", 7777), self.scan,
                               self.manage, steam_available=True)

    def scan(self):
        return (self.entry,) if self.entry else ()

    def manage(self, entry, operation, character):
        self.assertEqual(entry, self.entry)
        self.assertNotEqual(threading.get_ident(), self.event_loop_thread)
        self.operations.append((operation, character))
        if operation == "characters":
            return (self.character,) if self.character else ()
        if operation == "delete-character":
            self.character = None
            self.entry = replace(self.entry, revision=self.entry.revision + 1)
        if operation == "delete-save":
            self.entry = None
        return ()

    async def test_confirmation_is_single_use_and_carries_exact_target(self):
        await self.forms.open()
        page = await self.forms.handle("manage", {})
        await self.forms.handle(action(page, "save-"), {})
        page = await self.forms.handle("characters", {})
        await self.forms.handle(action(page, "character-"), {})
        confirmation = await self.forms.handle("delete-character", {})
        stale = action(confirmation, "confirm-")
        self.assertEqual(confirmation.focus, "back")
        self.assertIn("This cannot be undone.", confirmation.note)
        await self.forms.handle("back", {})
        confirmation = await self.forms.handle("delete-character", {})
        self.assertEqual(await self.forms.handle(stale, {}), confirmation)
        self.assertEqual(self.operations, [("characters", None)])
        await self.forms.handle(action(confirmation, "confirm-"), {})
        self.assertEqual(self.operations[1:], [("delete-character", CHARACTER[0]), ("characters", None)])
        await self.forms.handle("back", {})
        confirmation = await self.forms.handle("delete-save", {})
        self.assertIn("FieldTrip and all its characters", confirmation.note)
        await self.forms.handle(action(confirmation, "confirm-"), {})
        await self.forms.handle(action(confirmation, "confirm-"), {})
        self.assertEqual(self.operations.count(("delete-save", None)), 1)
        self.assertIsNone(self.forms.selected_campaign(ENTRY.name))

    async def test_manage_characters_stays_usable_while_steam_portraits_load(self):
        account = "76561198000000002"
        self.character = (*CHARACTER[:3], account)
        started = asyncio.Event()
        release = asyncio.Event()
        image_cancelled = asyncio.Event()

        async def stalled_image(accounts):
            self.assertEqual(accounts, {account})
            started.set()
            try:
                await release.wait()
            except asyncio.CancelledError:
                image_cancelled.set()
                raise
            return {account: "portrait"}

        forms = HostForms(HostDefaults("StartingSave", "0.0.0.0", 7777), self.scan, self.manage,
                          steam_available=True, profile_avatars=stalled_image)
        self.addAsyncCleanup(forms.close)
        await forms.open()
        saves = await forms.handle("manage", {})
        await forms.handle(action(saves, "save-"), {})
        roster = await asyncio.wait_for(forms.handle("characters", {}), .5)
        await asyncio.wait_for(started.wait(), .5)
        self.assertFalse(image_cancelled.is_set())
        self.assertEqual(roster.name, "host-characters")
        character = next(choice for choice in roster.choices if choice.key.startswith("character-"))
        self.assertEqual((character.label, character.detail, character.avatar), ("Scout", "Created by Steam Friend", ""))
        selected = await forms.handle(character.key, {})
        self.assertEqual(selected.note, "Created by Steam Friend")
        await asyncio.wait_for(image_cancelled.wait(), .5)
        self.assertIsNone(forms.portrait_refresh(roster))

        roster = await forms.handle("back", {})
        release.set()
        async with asyncio.timeout(.5):
            while (updated := forms.portrait_refresh(roster)) is None:
                await asyncio.sleep(0)
        self.assertEqual((updated.focus, updated.choices[0].avatar), (character.key, "portrait"))
        self.assertIsNone(forms.portrait_refresh(updated))

    async def test_focus_survives_back_and_deletion_on_later_pages(self):
        entries = tuple(replace(ENTRY, name=f"FieldTrip{index}", campaign_id=f"{index:032x}")
                        for index in range(1, 7))
        characters = [(f"{index:08x}-aaaa-4aaa-aaaa-aaaaaaaaaaaa", "Scout", "Steam Friend", "-")
                      for index in range(1, 7)]

        def manage(entry, operation, character):
            self.assertEqual(entry.campaign_id, entries[-1].campaign_id)
            if operation == "delete-character":
                characters[:] = [row for row in characters if row[0] != character]
                return ()
            return tuple(characters)

        forms = HostForms(HostDefaults("FieldTrip", "0.0.0.0", 7777), lambda: entries, manage)
        await forms.open()
        await forms.handle("manage", {})
        page = await forms.handle("next", {})
        selected = [choice for choice in page.choices if choice.key.startswith("save-")][-1]
        self.assertEqual(selected.detail, "Observatory · 2026-11-28 09:00:00")
        await forms.handle(selected.key, {})
        self.assertEqual((await forms.handle("back", {})).focus, selected.key)
        await forms.handle(selected.key, {})
        await forms.handle("characters", {})
        page = await forms.handle("next", {})
        target = "character-" + characters[-1][0]
        await forms.handle(target, {})
        self.assertEqual((await forms.handle("back", {})).focus, target)
        await forms.handle(target, {})
        confirmation = await forms.handle("delete-character", {})
        refreshed = await forms.handle(action(confirmation, "confirm-"), {})
        self.assertEqual((refreshed.note, refreshed.focus), ("Character deleted.", "character-" + characters[-1][0]))
        self.assertNotIn(target, {choice.key for choice in refreshed.choices})

    async def test_steam_new_game_keeps_secrets_out_of_pages_and_resume_revalidates(self):
        await self.forms.open()
        await self.forms.handle("new", {})
        await self.forms.handle("password-mode", {"campaign": "Fresh"})
        page = await self.forms.handle("friendly-fire", {"password": "safe phrase"})
        password_field = next(field for field in page.fields if field.password)
        self.assertEqual(password_field.value, "")
        self.assertNotIn("safe phrase", str(page))
        await self.forms.handle("network", {})
        await self.forms.handle("steam", {})
        await self.forms.handle("friends", {})
        selected = await self.forms.handle("submit", {"password": ""})
        self.assertEqual(selected.host_settings, ("Fresh", "", ""))
        self.assertEqual((selected.action, selected.steam_access, selected.direct_password), ("host", "friends", "safe phrase"))
        self.assertTrue(selected.stock_creator and selected.friendly_fire)

        await self.forms.open()
        page = await self.forms.handle("browse", {})
        await self.forms.handle(action(page, "load-"), {})
        self.entry = replace(self.entry, revision=8)
        stale = await self.forms.handle("submit", {})
        self.assertEqual(stale.name, "host-browse")
        await self.forms.handle(action(stale, "load-"), {})
        selected = await self.forms.handle("submit", {})
        self.assertEqual(selected.host_settings, (ENTRY.name, "0.0.0.0", "7777"))
        self.assertTrue(selected.stock_resume)
        self.assertEqual(self.forms.selected_campaign(ENTRY.name), self.entry)

    async def test_load_reselects_updated_campaign_and_does_not_focus_a_replacement(self):
        await self.forms.open()
        page = await self.forms.handle("browse", {})
        choice = action(page, "load-")
        await self.forms.handle(choice, {})
        self.assertEqual((await self.forms.handle("back", {})).focus, choice)
        await self.forms.handle(choice, {})
        self.entry = replace(ENTRY, revision=ENTRY.revision + 1)
        self.assertEqual((await self.forms.handle("submit", {})).focus, choice)
        await self.forms.handle(choice, {})
        self.entry = replace(self.entry, campaign_id="2" * 32)
        page = await self.forms.handle("submit", {})
        self.assertEqual((page.name, page.focus), ("host-browse", "back"))
        self.assertIsNone(self.forms.selected_campaign(ENTRY.name))

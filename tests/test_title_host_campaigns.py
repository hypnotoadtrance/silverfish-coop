import asyncio
from datetime import datetime
import errno
import os
from pathlib import Path
import threading
from tempfile import TemporaryDirectory
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch
import uuid

from tools.silverfish import embedded_startup, native_host_save
from tools.silverfish.campaign import (
    CampaignError, CampaignFormatError, CampaignReadBusyError, CampaignStore, CharacterError, StoreBusyError,
)
from tools.silverfish.title_handoff import Claim, HostDefaults, TitleHandoff
from tools.silverfish.title_host_campaigns import (
    FILE, MAX_CHARACTERS, CampaignEntry, TitleHostCampaigns, campaign_entries, manage_campaign, saved_campaign,
)
from tools.silverfish.title_host_forms import HostForms
from tools.silverfish.travel import CROSSROADS, OBSERVATORY
from test_title_handoff import ready


class SavedCampaignTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(self.enterContext(TemporaryDirectory())).resolve()
        self.campaign = self.root / "campaigns" / "Default"
        self.campaign.parent.mkdir()
        self.profile = self.root / "title-profile"
        self.saved = self.profile / "Saved"
        self.saved.mkdir(parents=True)

    def checkpoint(self, name, *, profile=None, scoped=True, native=True, area=CROSSROADS):
        directory = self.campaign.parent / name
        with CampaignStore(directory / "save") as store:
            scope = uuid.UUID(store.status()["campaign_id"]).hex
            world = {"map": area}
            storage = profile or self.profile
            if scoped:
                world[native_host_save.SCOPE_FIELD] = scope
                storage = native_host_save.SaveScope(storage, scope)
            slot = None
            if native:
                native_host_save.directory(storage).mkdir(parents=True, exist_ok=True)
                slot = native_host_save.slot_path(storage, native_host_save.new_slot())
                slot.write_bytes(b"GVAS" + bytes(40))
                world["native_host_save"] = native_host_save.record(storage, slot.stem, area)
            store.save_world(world)
        return directory, slot

    def test_only_current_profile_and_readable_exact_native_checkpoints(self):
        _, latest = self.checkpoint("Zulu", area=OBSERVATORY)
        first, older = self.checkpoint("alpha")
        old_time, new_time = 1_700_000_000, 1_701_000_000
        os.utime(older, (old_time, old_time))
        os.utime(latest, (new_time, new_time))
        self.checkpoint("OtherProfile", profile=self.root / "other-profile")
        self.checkpoint("Unscoped", scoped=False)
        self.checkpoint("NoSlot", native=False)
        self.checkpoint("UnqualifiedMap", area="/Game/Classes/Maps/MainMenu_P")
        _, bad_slot = self.checkpoint("BadSlot")
        bad_slot.write_bytes(b"GVAS" + bytes([1]) * 40)
        bad_name, _ = self.checkpoint("_bad")
        objects = first / "save" / "campaign.json", bad_name / "save" / "campaign.json"
        before = [(path.stat().st_mtime_ns, path.read_bytes()) for path in objects]
        entries = campaign_entries(self.campaign, self.saved)
        self.assertEqual([(entry.name, entry.map_label) for entry in entries],
                         [("Zulu", "Observatory"), ("alpha", "Crossroads")])
        self.assertEqual([entry.saved_at for entry in entries], [
            datetime.fromtimestamp(stamp).strftime("%Y-%m-%d %H:%M:%S") for stamp in (new_time, old_time)
        ])
        self.assertEqual(saved_campaign(self.campaign, self.saved, "alpha"), (first, CROSSROADS))
        self.assertEqual(before, [(path.stat().st_mtime_ns, path.read_bytes()) for path in objects])

    def test_unlisted_map_is_visible_and_selectable_from_a_verified_scoped_save(self):
        area = "/CustomCampaign/Maps/ModOutpost"
        directory, slot = self.checkpoint("Outpost", area=area)
        before = slot.read_bytes()
        self.assertEqual([row.name for row in campaign_entries(self.campaign, self.saved)], ["Outpost"])
        self.assertEqual(saved_campaign(self.campaign, self.saved, "Outpost"), (directory, area))
        self.assertEqual(slot.read_bytes(), before)

    def test_recovery_refuses_a_replaced_campaign_or_an_older_checkpoint(self):
        directory, slot = self.checkpoint("Recovery")
        saved = CampaignStore.read_existing(directory / "save")
        expected = saved["campaign_id"], saved["revision"]
        before = slot.read_bytes()
        self.assertEqual(saved_campaign(self.campaign, self.saved, "Recovery", expected_checkpoint=expected),
                         (directory, CROSSROADS))
        for different in ((str(uuid.uuid4()), expected[1]), (expected[0], expected[1] + 1)):
            with self.assertRaisesRegex(ValueError, "interrupted campaign checkpoint has changed"):
                saved_campaign(self.campaign, self.saved, "Recovery", expected_checkpoint=different)
        self.assertEqual(slot.read_bytes(), before)
        self.assertEqual(CampaignStore.read_existing(directory / "save"), saved)

    def test_a_busy_checkpoint_or_generation_cannot_roll_back_to_the_previous_save(self):
        directory, previous = self.checkpoint("Recovery", area=OBSERVATORY)
        with CampaignStore(directory / "save") as store:
            checkpoint = store.status()
            area = CROSSROADS
            storage = native_host_save.checkpoint_profile(self.profile, checkpoint)
            current = native_host_save.slot_path(storage, native_host_save.new_slot())
            current.write_bytes(b"GVAS" + bytes([1]) * 40)
            world = {**checkpoint["world"], "map": area,
                     "native_host_save": native_host_save.record(storage, current.stem, area)}
            store.save_world(world)
        index = directory / "save" / "campaign.json"
        saved = CampaignStore.read_existing(directory / "save")
        expected = saved["campaign_id"], saved["revision"]
        files = (current, previous, index, index.with_name("campaign.previous.json"))
        baseline = [file.read_bytes() for file in files]
        original = Path.open

        for blocked in (index, current):
            for winerror in ((None, 32, 33) if os.name == "nt" else (32, 33)):
                with self.subTest(file=blocked.name, winerror=winerror):
                    def open_file(file, *args, **kwargs):
                        if file == blocked:
                            failure = PermissionError(errno.EACCES, "simulated Windows file lock")
                            if winerror is not None:
                                failure.winerror = winerror
                            raise failure
                        return original(file, *args, **kwargs)

                    with patch.object(Path, "open", open_file):
                        with self.assertRaises(CampaignReadBusyError):
                            saved_campaign(self.campaign, self.saved, "Recovery")
                        with self.assertRaises(CampaignReadBusyError):
                            saved_campaign(self.campaign, self.saved, "Recovery", expected_checkpoint=expected)
                    self.assertEqual(saved_campaign(self.campaign, self.saved, "Recovery", expected_checkpoint=expected),
                                     (directory, CROSSROADS))
                    self.assertEqual([file.read_bytes() for file in files], baseline)

        current.write_bytes(b"GVAS" + bytes([2]) * 40)
        self.assertEqual(saved_campaign(self.campaign, self.saved, "Recovery"), (directory, OBSERVATORY))
        with self.assertRaisesRegex(ValueError, "interrupted campaign checkpoint has changed"):
            saved_campaign(self.campaign, self.saved, "Recovery", expected_checkpoint=expected)

    def test_manage_save_and_character_only_changes_the_selected_coop_checkpoint(self):
        directory, slot = self.checkpoint("Expedition")
        other, other_slot = self.checkpoint("Other")
        solo = self.saved / "SaveGames" / "Singleplayer.sav"
        solo.write_bytes(b"solo")
        native_before = {file: file.read_bytes() for file in (other_slot, solo, other / "save" / "campaign.json")}
        with CampaignStore(directory / "save") as store:
            guest = store.issue_guest("Scout")
            character = store.create_character(guest["guest_id"], guest["credential"], "Courier")["character_id"]
            storage = native_host_save.checkpoint_profile(self.profile, store.status())
            guest_slot = native_host_save.slot_path(storage, native_host_save.new_slot())
            guest_slot.write_bytes(b"GVAS" + bytes(40))
            frame = dict(native_host_save.record(storage, guest_slot.stem, CROSSROADS), character_id=character)
            store.checkpoint(store.status()["world"], {}, unleased_states={character: {"native_guest_save": frame}})
            live = next(row for row in campaign_entries(self.campaign, self.saved) if row.name == "Expedition")
            with self.assertRaises(StoreBusyError):
                manage_campaign(self.campaign, self.saved, live, "delete-save", None)

        def entry():
            return next(row for row in campaign_entries(self.campaign, self.saved) if row.name == "Expedition")

        original = entry()
        self.assertEqual(manage_campaign(self.campaign, self.saved, original, "characters", None),
                         ((character, "Courier", "Scout", "-"),))
        manage_campaign(self.campaign, self.saved, original, "delete-character", character)
        hidden = entry()
        self.assertGreater(hidden.revision, original.revision)
        self.assertEqual(manage_campaign(self.campaign, self.saved, hidden, "characters", None), ())
        self.assertTrue(slot.exists())
        self.assertFalse(guest_slot.exists())
        for name in ("campaign.json", "campaign.previous.json"):
            self.assertNotIn(b"Courier", (directory / "save" / name).read_bytes())
        with CampaignStore(directory / "save") as store:
            self.assertEqual(store.linked_character_catalog(guest["guest_id"]), [])
            with self.assertRaises(CharacterError):
                store.activate(guest["guest_id"], guest["credential"], character)
        with self.assertRaises(CampaignError):
            manage_campaign(self.campaign, self.saved, original, "delete-save", None)
        manage_campaign(self.campaign, self.saved, entry(), "delete-save", None)
        self.assertNotIn("Expedition", [row.name for row in campaign_entries(self.campaign, self.saved)])
        self.assertFalse(slot.exists())
        self.assertFalse((directory / "save" / "campaign.json").exists())
        self.assertFalse((directory / "save" / "campaign.previous.json").exists())
        with self.assertRaises(ValueError):
            saved_campaign(self.campaign, self.saved, "Expedition")
        self.assertEqual({file: file.read_bytes() for file in native_before}, native_before)

    def test_only_matching_profile_for_campaign_owned_game_user(self):
        own_profile = self.campaign / "game-user"
        self.checkpoint("Default", profile=own_profile)
        self.checkpoint("Sibling", profile=own_profile)
        self.assertEqual([entry.name for entry in campaign_entries(self.campaign, own_profile / "Saved")],
                         ["Default"])
        with self.assertRaisesRegex(ValueError, "different campaign profile"):
            saved_campaign(self.campaign, own_profile / "Saved", "Sibling")

    def test_failed_character_file_cleanup_preserves_deletion_and_publishes_cloud_backup(self):
        directory, host_slot = self.checkpoint("Expedition")
        save = directory / "save"
        with CampaignStore(save) as store:
            identity = store.issue_guest("Guest")
            character = store.create_character(name="Courier", **identity)["character_id"]
            status = store.status()
            storage = native_host_save.checkpoint_profile(self.profile, status)
            slot = native_host_save.slot_path(storage, native_host_save.new_slot())
            slot.write_bytes(b"GVAS" + bytes(40))
            frame = dict(native_host_save.record(storage, slot.stem, CROSSROADS), character_id=character)
            store.checkpoint(status["world"], {}, unleased_states={character: {"native_guest_save": frame}})
        entry, = campaign_entries(self.campaign, self.saved)
        unlink = Path.unlink
        cloud = Mock()

        def unlink_except_locked_character(path, *args, **kwargs):
            if path == slot:
                raise PermissionError(errno.EACCES, "Sharing violation", path)
            return unlink(path, *args, **kwargs)

        with (patch.object(Path, "unlink", unlink_except_locked_character),
              self.assertLogs("tools.silverfish.title_host_campaigns", level="WARNING")):
            self.assertEqual(manage_campaign(self.campaign, self.saved, entry, "delete-character", character, cloud), ())
        cloud.publish.assert_called_once_with(directory)
        updated, = campaign_entries(self.campaign, self.saved)
        self.assertEqual(updated.revision, entry.revision + 1)
        self.assertEqual(manage_campaign(self.campaign, self.saved, updated, "characters", None), ())
        self.assertTrue(slot.is_file())
        self.assertTrue(host_slot.is_file())

    def test_manage_characters_refreshes_the_same_save_after_a_new_character_arrives(self):
        directory, _ = self.checkpoint("Expedition")
        with CampaignStore(directory / "save") as store:
            guest = store.issue_guest("Steam Friend")

        def manage(entry, action, character):
            return manage_campaign(self.campaign, self.saved, entry, action, character)

        async def browse():
            forms = HostForms(HostDefaults("Default", "127.0.0.1", 7777),
                              lambda: campaign_entries(self.campaign, self.saved), manage)
            await forms.open()
            page = await forms.handle("manage", {})
            await forms.handle(page.choices[0].key, {})
            with CampaignStore(directory / "save") as store:
                first = store.create_linked_character(guest["guest_id"], "Mara", "a" * 32)["character_id"]
            page = await forms.handle("characters", {})
            self.assertEqual(page.name, "host-characters", page.note)
            self.assertEqual((page.choices[0].label, page.choices[0].detail), ("Mara", "Created by Steam Friend"))
            await forms.handle(f"character-{first}", {})
            confirmation = await forms.handle("delete-character", {})
            self.assertEqual(confirmation.focus, "back")
            with CampaignStore(directory / "save") as store:
                second = store.create_linked_character(guest["guest_id"], "Émile", "b" * 32)["character_id"]
            page = await forms.handle(confirmation.choices[1].key, {})
            self.assertEqual(page.name, "host-manage")
            self.assertIn("changed", page.note)
            current = CampaignStore.read_existing(directory / "save")
            self.assertEqual({key: row["name"] for key, row in current["characters"].items()},
                             {first: "Mara", second: "Émile"})

        asyncio.run(browse())

    def test_all_saved_characters_are_available_to_the_paginated_native_manager(self):
        directory, _ = self.checkpoint("Expedition")
        with CampaignStore(directory / "save") as store:
            guest = store.issue_guest("Steam Friend")
        checkpoint = CampaignStore.read_existing(directory / "save")
        owner = guest["guest_id"]
        characters = {
            str(uuid.uuid5(uuid.UUID(owner), str(index))): {"guest_id": owner, "name": f"Scout {index:03d}", "state": {}}
            for index in range(MAX_CHARACTERS + 1)
        }
        checkpoint["characters"] = characters
        CampaignStore._validate(checkpoint)
        CampaignStore._write(directory / "save" / "campaign.json", CampaignStore._encode(checkpoint))
        entry, = campaign_entries(self.campaign, self.saved)
        rows = manage_campaign(self.campaign, self.saved, entry, "characters", None)
        self.assertEqual([row[0] for row in rows], list(characters))
        self.assertEqual(rows[-1][1:], (f"Scout {MAX_CHARACTERS:03d}", "Steam Friend", "-"))

    def test_resolve_v5_requalifies_the_selected_saved_campaign(self):
        directory, slot = self.checkpoint("Selected")
        handoff = TitleHandoff(self.root)
        self.assertTrue(handoff.refresh(ready(), {"host": object()}))
        generation = handoff.generation
        prefix = f"5\t{generation}\t{'d' * 32}\thost\t"
        handoff.request_path.write_text(prefix + "\t\t\tpassword\tresume\n", encoding="ascii")
        self.assertIsNone(handoff.poll(ready(2)))
        self.assertEqual(handoff.last_refusal, "malformed_request")
        handoff.request_path.write_text(prefix + "Selected\t\t\tpassword\tresume\n", encoding="ascii")
        self.assertIsNone(handoff.poll(ready(3)))
        claim = handoff.poll(ready(4))
        self.assertTrue(claim.stock_resume)
        self.assertEqual(claim.host_settings, ("Selected", "", ""))
        self.assertNotIn("password", repr(claim))
        plan = embedded_startup._resident_host_plan(self.root, self.campaign, self.root, self.saved, True, "127.0.0.1", 7777)
        chosen = plan.resolve_claim(claim)
        with self.assertRaises(FileNotFoundError) as missing:
            chosen.read_status()
        self.assertEqual(Path(missing.exception.filename), directory / "run" / "status.json")
        slot.unlink()
        with self.assertRaises(CampaignFormatError):
            plan.resolve_claim(claim)
        self.assertTrue((directory / "save" / "campaign.json").exists())

    def test_catalogue_caps_the_number_of_displayed_campaigns(self):
        for number in range(65):
            (self.campaign.parent / f"Campaign{number:02}").mkdir()
        def entry(_campaign, _saved, name):
            return CampaignEntry(name, "Crossroads", "2025-01-01 00:00:00", int(name.removeprefix("Campaign")))

        with patch("tools.silverfish.title_host_campaigns._entry", side_effect=entry):
            entries = campaign_entries(self.campaign, self.saved)
        self.assertEqual([entry.name for entry in entries], [f"Campaign{number:02}" for number in range(64, 0, -1)])

    def test_unified_blank_creator_reserves_unique_games_and_keeps_explicit_names(self):
        directory, _ = self.checkpoint("Default")
        existing = directory / "save" / "campaign.json"
        before = existing.read_bytes()
        handoff = TitleHandoff(self.root)
        self.assertTrue(handoff.refresh(ready(), {"host": object()}))
        generation = handoff.generation
        request_id = "e" * 32
        handoff.request_path.write_bytes(f"4\t{generation}\t{request_id}\thost\t\t\t\t\tcreator\n".encode("ascii"))
        self.assertIsNone(handoff.poll(ready(2)))
        claim = handoff.poll(ready(3))
        self.assertTrue(claim.stock_creator)
        self.assertEqual(claim.host_settings, ("", "", ""))

        plan = embedded_startup._resident_host_plan(
            self.root, self.campaign, self.root, self.saved, True, "127.0.0.1", 7777, automatic_campaigns=True,
        )

        def selected_path(choice):
            with self.assertRaises(FileNotFoundError) as missing:
                plan.resolve_claim(choice).read_status()
            return Path(missing.exception.filename).parents[1]

        first, second = selected_path(claim), selected_path(claim)
        for selected in (first, second):
            self.assertRegex(selected.name, r"^campaign-[0-9a-f]{32}$")
            self.assertEqual(selected.parent, directory.parent)
            self.assertTrue(selected.is_dir())
        self.assertNotEqual(first, second)
        named = Claim("host", request_id, generation, object(), host_settings=("legacy-fixture", "", ""),
                      stock_creator=True)
        self.assertEqual(selected_path(named), directory.parent / "legacy-fixture")
        self.assertEqual(existing.read_bytes(), before)
        self.assertEqual([entry.name for entry in campaign_entries(self.campaign, self.saved)], ["Default"])

    def test_named_new_steam_campaign_can_reuse_a_legacy_display_name(self):
        legacy = self.campaign.parent / "Testing" / "save" / "campaign.json"
        legacy.parent.mkdir(parents=True)
        legacy_data = b'{"schema_version":1}\n'
        legacy.write_bytes(legacy_data)
        occupied, slot = self.checkpoint("Testing-2")
        occupied_data = (occupied / "save" / "campaign.json").read_bytes()
        slot_data = slot.read_bytes()

        handoff = TitleHandoff(self.root)
        steam = SimpleNamespace(pump=SimpleNamespace(done=lambda: False))
        plan = embedded_startup._resident_host_plan(
            self.root, self.campaign, self.root, self.saved, True, "0.0.0.0", 7777,
            automatic_campaigns=True, steam=steam,
        )
        self.assertTrue(handoff.refresh(ready(), {"host": plan}))
        generation = handoff.generation
        handoff.request_path.write_bytes(f"6\t{generation}\t{'e' * 32}\thost\tTesting\tinvite\t\tcreator\n".encode("ascii"))
        self.assertIsNone(handoff.poll(ready(2)))
        claim = handoff.poll(ready(3))
        self.assertTrue(claim.stock_creator)
        self.assertEqual(claim.steam_access, "invite")
        start = plan.resolve_claim(claim)
        with self.assertRaises(FileNotFoundError) as missing:
            start.read_status()
        created = Path(missing.exception.filename).parents[1]
        self.assertEqual(created, self.campaign.parent / "Testing-3")
        self.assertEqual(list(created.iterdir()), [])
        self.assertEqual(legacy.read_bytes(), legacy_data)
        self.assertEqual((occupied / "save" / "campaign.json").read_bytes(), occupied_data)
        self.assertEqual(slot.read_bytes(), slot_data)

    def test_reservation_retries_a_collision_without_touching_the_existing_run(self):
        collision, free = uuid.UUID(int=1), uuid.UUID(int=2)
        existing = self.campaign.parent / f"campaign-{collision.hex}"
        existing.mkdir()
        preserved = existing / "sentinel"
        preserved.write_bytes(b"existing")
        with patch.object(embedded_startup.uuid, "uuid4", side_effect=[collision, free]):
            selected = embedded_startup._reserve_campaign(self.root, self.campaign.parent)
        self.assertEqual(selected, self.campaign.parent / f"campaign-{free.hex}")
        self.assertTrue(selected.is_dir())
        self.assertEqual(preserved.read_bytes(), b"existing")

    def test_require_existing_does_not_create_a_replacement_at_locked_startup(self):
        directory = self.campaign / "save"
        with self.assertRaisesRegex(CampaignFormatError, "checkpoint is missing"):
            CampaignStore(directory, require_existing=True)
        self.assertFalse((directory / "campaign.json").exists())
        with CampaignStore(directory) as store:
            self.assertEqual(store.status()["revision"], 0)


class PublishedCampaignsTests(unittest.IsolatedAsyncioTestCase):
    async def test_new_character_lookup_and_delete_ignore_superseded_results(self):
        bridge = Path(self.enterContext(TemporaryDirectory())).resolve()
        generation = "1" * 32
        campaign, character = str(uuid.uuid4()), str(uuid.uuid4())
        account = "76561198000000001"
        entry = CampaignEntry("Camp", "Observatory", "2025-01-01 00:00:00", 1, campaign, 7)
        started, release = asyncio.Event(), asyncio.Event()
        operations, avatar_reads = [], 0

        def manage(offered, action, target):
            self.assertEqual(offered, entry)
            operations.append((action, target))
            return ((character, "Scout", "Tester", account),) if action == "characters" else ()

        async def avatars(accounts):
            nonlocal avatar_reads
            self.assertEqual(accounts, {account})
            avatar_reads += 1
            if avatar_reads in (1, 3):
                started.set()
                await release.wait()
            return {}

        catalogue = TitleHostCampaigns(bridge, lambda: (entry,), manage, avatars)
        self.addAsyncCleanup(catalogue.close)
        async with asyncio.timeout(2):
            while not catalogue.offered_campaign(generation, "Camp"):
                catalogue.poll(generation)
                await asyncio.sleep(.005)

        async def submit(token, action="characters", target="-"):
            catalogue.request.write_bytes(f"1\t{generation}\t{token * 32}\t{action}\tCamp\t{campaign}\t7\t{target}\n".encode("ascii"))
            await catalogue.service(generation)

        def reply_head(token, count):
            return f"2\t{generation}\t{token * 32}\tok\t{count}\n".encode("ascii")

        async def expect_reply(header):
            async with asyncio.timeout(2):
                while not catalogue.response.is_file() or not catalogue.response.read_bytes().startswith(header):
                    await catalogue.service(generation)
                    await asyncio.sleep(.005)

        await submit("a")
        await asyncio.wait_for(started.wait(), 2)
        await submit("b")
        await submit("c")
        self.assertEqual(operations, [("characters", None)])
        self.assertFalse(catalogue.response.is_file())
        release.set()
        await expect_reply(reply_head("c", 1))
        self.assertEqual(operations, [("characters", None)] * 2)

        started.clear()
        release.clear()
        await submit("d")
        await asyncio.wait_for(started.wait(), 2)
        obsolete = catalogue._character_job[1]
        await submit("e", "delete-character", character)
        self.assertEqual(catalogue.response.read_bytes(), reply_head("e", 0))
        self.assertEqual(operations[-1], ("delete-character", character))
        self.assertFalse(obsolete.done())
        release.set()
        await asyncio.wait_for(obsolete, 2)
        await catalogue.service(generation)
        self.assertEqual(catalogue.response.read_bytes(), reply_head("e", 0))

    async def test_stale_worker_result_does_not_publish_and_new_generation_refreshes(self):
        bridge = Path(self.enterContext(TemporaryDirectory())).resolve()
        blocked = threading.Event()
        self.addCleanup(blocked.set)
        entered = threading.Event()
        values = iter(((CampaignEntry("stale", "Observatory", "2025-01-01 00:00:00", 1),), (
            CampaignEntry("New", "Crossroads", "2025-01-01 00:04:00", 4),
            CampaignEntry("Current", "Dead Bridge", "2025-01-01 00:03:00", 3),
        )))
        old, current = "1" * 32, "2" * 32

        def scan():
            result = next(values)
            if result[0].name == "stale":
                entered.set()
                blocked.wait(timeout=2)
            return result

        (bridge / FILE).write_text(f"1\t{old}\t1\nstale\n", encoding="ascii")
        catalogue = TitleHostCampaigns(bridge, scan)
        self.addAsyncCleanup(catalogue.close)
        self.assertFalse(catalogue.path.exists())
        catalogue.poll(old)
        for _ in range(100):
            if entered.is_set():
                break
            await asyncio.sleep(.005)
        self.assertTrue(entered.is_set())
        catalogue.poll(current)
        self.assertFalse(catalogue.path.exists())
        blocked.set()
        for _ in range(100):
            catalogue.poll(current)
            if catalogue.path.exists():
                break
            await asyncio.sleep(.005)
        self.assertEqual(catalogue.path.read_bytes(), (
            f"2\t{current}\t2\nNew\tCrossroads\t2025-01-01 00:04:00\n"
            "Current\tDead Bridge\t2025-01-01 00:03:00\n"
        ).encode("ascii"))
        self.assertTrue(catalogue.offered_campaign(current, "Current"))
        self.assertIsNone(catalogue.offered_campaign(current, "current"))
        self.assertIsNone(catalogue.offered_campaign(old, "stale"))
        catalogue.poll(None)
        self.assertFalse(catalogue.path.exists())

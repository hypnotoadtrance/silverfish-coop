import tempfile
import uuid
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import AsyncMock, Mock, patch

from tools.silverfish import native_host_save, native_resident_bags, native_resident_scientist, native_wire_quest, party
from tools.silverfish.authored_loot import CRATES
from tools.silverfish.campaign import CampaignFormatError, CampaignStore
from tools.silverfish.service import Host, menu_host_checkpoint
from tools.silverfish.travel import BOROUGH, CROSSROADS, OBSERVATORY, SCIENTIST_SHOP


class NativeHostSaveTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.profile = self.root / "game-user"
        native_host_save.directory(self.profile).mkdir(parents=True)

    def frame(self, map_name):
        slot = native_host_save.new_slot()
        native_host_save.slot_path(self.profile, slot).write_bytes(b"GVAS" + bytes(32))
        return native_host_save.record(self.profile, slot, map_name)

    def test_corrupt_unreal_payload_recovers_the_entire_previous_checkpoint(self):
        previous = self.frame(CROSSROADS)
        current = self.frame(OBSERVATORY)
        with CampaignStore(self.root / "save") as store:
            store.checkpoint({"map": CROSSROADS, "native_host_save": previous, "reward": 1}, {})
            store.checkpoint({"map": OBSERVATORY, "native_host_save": current, "reward": 2}, {})
        native_host_save.slot_path(self.profile, current["slot"]).write_bytes(b"GVAS" + bytes(36))

        with CampaignStore(self.root / "save", verify_world=lambda world: native_host_save.verify(self.profile, world)) as store:
            self.assertTrue(store.recovered)
            self.assertEqual(store.status()["world"], {"map": CROSSROADS, "native_host_save": previous, "reward": 1})

    def test_cleanup_keeps_referenced_generations_and_ignores_other_saves(self):
        previous = self.frame(CROSSROADS)
        current = self.frame(CROSSROADS)
        orphan = self.frame(CROSSROADS)
        user_slot = native_host_save.directory(self.profile) / "Config.sav"
        user_slot.write_text("configuration", encoding="ascii")
        with self.assertRaises(CampaignFormatError):
            native_host_save.slot_path(self.profile, r"..\Config")

        native_host_save.prune(self.profile, {previous["slot"], current["slot"]})
        self.assertFalse(native_host_save.slot_path(self.profile, orphan["slot"]).exists())
        self.assertTrue(native_host_save.slot_path(self.profile, previous["slot"]).is_file())
        self.assertTrue(native_host_save.slot_path(self.profile, current["slot"]).is_file())
        self.assertEqual(user_slot.read_text(encoding="ascii"), "configuration")

    def test_open_dumpster_checkpoints_without_a_cosmetic_lid_angle(self):
        dumpster, = (crate for crate, area in CRATES.items()
                     if area == CROSSROADS and crate.endswith(".Loot_Dumpster_BP_C_3"))
        host, escrow = self.frame(CROSSROADS), self.frame(CROSSROADS)
        roll = {"id": "a" * 32, "map": CROSSROADS, "crate": dumpster, "opener": "host",
                "lucky_looter": False, "trait_source": "none", "trait_calls": 6,
                "items": [], "escrow": escrow}
        checkpoint = {"world": {"map": CROSSROADS, "native_host_save": host,
                                "party": {"native_loot_rolls": {dumpster: roll}}}, "characters": {}}
        native_host_save.verify_checkpoint(self.profile, checkpoint)
        roll["lid_pitch"] = 100.
        native_host_save.verify_checkpoint(self.profile, checkpoint)
        roll["lid_pitch"] = 180.
        with self.assertRaisesRegex(CampaignFormatError, "loot lid pose is invalid"):
            native_host_save.verify_checkpoint(self.profile, checkpoint)

    def test_child_frame_cannot_reference_host_or_a_different_character(self):
        host = self.frame(CROSSROADS)
        guest = self.frame(OBSERVATORY)
        character = "39a5fe21-f076-4112-bc50-d13c917d225b"
        state = {"native_guest_save": dict(guest, character_id=character)}
        checkpoint = {"world": {"map": CROSSROADS, "native_host_save": host},
                      "characters": {character: {"state": state}}}
        native_host_save.verify_checkpoint(self.profile, checkpoint)
        state["native_guest_save"] = dict(host, character_id=character)
        with self.assertRaisesRegex(CampaignFormatError, "same Unreal save generation"):
            native_host_save.verify_checkpoint(self.profile, checkpoint)
        state["native_guest_save"] = dict(guest, character_id="different")
        with self.assertRaisesRegex(CampaignFormatError, "does not belong"):
            native_host_save.verify_checkpoint(self.profile, checkpoint)

    def test_scoped_checkpoint_writer_and_title_share_the_native_size_limit(self):
        save = self.root / "save"
        with CampaignStore(save, verify_checkpoint=lambda value: native_host_save.verify_checkpoint(self.profile, value)) as store:
            scope_id = uuid.UUID(store.status()["campaign_id"]).hex
            scope = native_host_save.SaveScope(self.profile.resolve(), scope_id)
            native_host_save.directory(scope).mkdir(parents=True)

            def scoped_frame():
                slot = native_host_save.new_slot()
                native_host_save.slot_path(scope, slot).write_bytes(b"GVAS" + bytes(32))
                return native_host_save.record(scope, slot, CROSSROADS)

            host, guest = scoped_frame(), scoped_frame()
            world = {"map": CROSSROADS, native_host_save.SCOPE_FIELD: scope_id, "native_host_save": host}
            store.checkpoint(world, {})
            character = store.create_character(name="Courier", **store.issue_guest("Guest"))["character_id"]
            state = {character: {"native_guest_save": dict(guest, character_id=character)}}
            before = store.path.read_bytes(), store.previous_path.read_bytes()
            limit = host["size"] + guest["size"]
            with patch.object(native_host_save, "CHECKPOINT_MAX_BYTES", limit - 1):
                with self.assertRaisesRegex(CampaignFormatError, "total stock save size limit"):
                    store.checkpoint(world, {}, unleased_states=state)
                self.assertEqual((store.path.read_bytes(), store.previous_path.read_bytes()), before)
                current = menu_host_checkpoint(self.root, profile=self.profile, require_scoped=True)
                self.assertEqual(current["revision"], store.revision)
            with patch.object(native_host_save, "CHECKPOINT_MAX_BYTES", limit):
                revision = store.checkpoint(world, {}, unleased_states=state)
                current = menu_host_checkpoint(self.root, profile=self.profile, require_scoped=True)
                self.assertEqual(current["revision"], revision)
                self.assertEqual(current["characters"][character]["state"], state[character])


class PairedCaptureTests(unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.host = object.__new__(Host)
        self.host.zone_epoch = "visit"
        self.host.native_profile = root / "game-user"
        self.host.pending_host_save = None
        self.host.pending_guest_saves = {}
        self.host.party = {}
        self.host.resident_placed_pickups = SimpleNamespace(checkpoint_pending=False)
        self.host.resident_bags = native_resident_bags.HostBags()
        native_host_save.directory(self.host.native_profile).mkdir(parents=True)
        self.host.allowed_maps = {CROSSROADS}
        self.host.last_game = {"state": "hosting", "map": CROSSROADS,
                               "pawns": {"local": {"name": "host-pawn"}}, "native_paired_save_capture": True}
        self.host.guest_capture_targets = Mock(return_value={"first": "first-pawn", "second": "second-pawn"})
        self.host.commit_checkpoint = AsyncMock(return_value=19)
        self.host.control = Mock()
        self.host.store = SimpleNamespace(path=root / "campaign.json", previous_path=root / "previous.json")
        self.missing_proof = self.missing_file = False
        self.bridge = SimpleNamespace(command=AsyncMock(side_effect=self.capture))

    async def capture(self, action, host_slot, dig_token, first, first_slot, second, second_slot, *, timeout):
        typed = self.host.pending_host_save or self.host.pending_guest_saves
        expected = "native-host-save-capture-typed" if typed else "native-host-save-capture"
        self.assertEqual(action, expected)
        self.assertIn(dig_token, ("-", "dig-token"))
        self.assertEqual((first, second), ("first-pawn", "second-pawn"))
        self.assertEqual(len({host_slot, first_slot, second_slot}), 3)

        def frame(pawn, slot):
            if not self.missing_file or pawn != second:
                native_host_save.slot_path(self.host.native_profile, slot).write_bytes(b"GVAS" + bytes(32))
            return {"state": "captured", "map": CROSSROADS, "pawn": pawn, "slot": slot}

        members = {first: frame(first, first_slot), second: frame(second, second_slot)}
        return {**self.host.last_game, "native_host_save": frame("host-pawn", host_slot) | {"eather_remainder": .25},
                "native_guest_save_member_frames": members if not self.missing_proof else {first: members[first]}}

    async def test_checkpoints_exact_members_in_one_bridge_command(self):
        result = await self.host.checkpoint_native(self.bridge, require_guest_frames=frozenset({"second"}), dig_token="dig-token")
        self.assertEqual(result, 19)
        self.bridge.command.assert_awaited_once()
        self.assertEqual(self.bridge.command.await_args.args[2], "dig-token")
        recorded = self.host.commit_checkpoint.await_args.kwargs
        self.assertEqual(recorded["native_record"]["eather_remainder"], .25)
        self.assertEqual(recorded["require_guest_frames"], {"second"})
        self.assertEqual({key: frame["character_id"] for key, frame in recorded["guest_records"].items()},
                         {"first": "first", "second": "second"})

    async def test_paired_checkpoint_uses_stock_cash_from_the_capture_instead_of_the_party_cache(self):
        self.host.party = party.new_party()
        self.host.party["economy"]["wallet"] = 23
        self.host.last_game.update(native_resident_host_status=True, native_wallet=28)
        proposed = party.new_party()
        proposed["economy"].update(wallet=15, stock=1, quest_completed=True)

        async def capture(*args, **kwargs):
            return {**await self.capture(*args, **kwargs), "native_wallet": 32}

        self.bridge.command.side_effect = capture
        self.assertEqual(await self.host.checkpoint_native(self.bridge, proposed), 19)
        saved = self.host.commit_checkpoint.await_args.args[0]
        self.assertEqual(saved["economy"], {
            "wallet": 32, "stock": 1, "quest_completed": True, "native_wallet_active": True,
        })
        self.assertEqual(proposed["economy"]["wallet"], 15)
        self.assertEqual(self.host.party["economy"]["wallet"], 23)
        self.bridge.command.assert_awaited_once()

    async def test_partial_capture_never_publishes_campaign(self):
        self.missing_proof = True
        with self.assertRaisesRegex(RuntimeError, "exact detached guest save"):
            await self.host.checkpoint_native(self.bridge)
        self.host.commit_checkpoint.assert_not_awaited()

    async def test_unresolved_bag_claim_defers_checkpoint_and_map_departure(self):
        seat = ("session", "visit", CROSSROADS, "campaign", "host-pawn", "host")
        self.host.resident_bags.pending["bone-bag"] = seat, "claim"
        with self.assertRaisesRegex(party.RuleError, native_resident_bags.PENDING):
            await self.host.checkpoint_native(self.bridge)
        self.assertEqual(await self.host.switch_zone(self.bridge, None, OBSERVATORY, None, {"host": "host"}),
                         {"ok": False, "error": native_resident_bags.PENDING})
        self.bridge.command.assert_not_awaited()
        self.host.commit_checkpoint.assert_not_awaited()

    async def test_ordinary_party_update_cannot_save_a_half_persisted_pickup(self):
        self.host.pending_host_save = True
        self.host.store.revision = 18
        self.host.store.checkpoint = Mock()
        candidate = {"queued": True}
        self.assertEqual(self.host.checkpoint(candidate), 18)
        self.host.store.checkpoint.assert_not_called()
        self.host.commit_checkpoint.side_effect = OSError("failed write")
        with self.assertRaisesRegex(OSError, "failed write"):
            await self.host.checkpoint_native(self.bridge, candidate)
        self.assertTrue(self.host.pending_host_save)
        self.host.commit_checkpoint.side_effect = None
        self.assertEqual(await self.host.checkpoint_native(self.bridge, candidate), 19)
        self.assertIsNone(self.host.pending_host_save)
        self.assertIs(self.host.commit_checkpoint.await_args.args[0], candidate)

    async def test_missing_generation_never_publishes_campaign(self):
        self.missing_file = True
        with self.assertRaisesRegex(CampaignFormatError, "Cannot read the isolated Unreal save"):
            await self.host.checkpoint_native(self.bridge)
        self.host.commit_checkpoint.assert_not_awaited()

    async def test_failed_checkpoint_does_not_release_an_uncommitted_quest_template(self):
        key = native_wire_quest.REWARD_KEY
        slot = native_host_save.new_slot()
        pending = {"slot": slot, "map": BOROUGH, "pending": True}
        self.host.party[key] = {"escrow": pending}
        self.host.pending_host_save = True
        released = []

        async def command(action, *arguments, **options):
            if action == "native-loot-flush-escrows":
                self.assertEqual(arguments, (slot,))
                native_host_save.slot_path(self.host.native_profile, slot).write_bytes(b"GVAS" + bytes(32))
                return self.host.last_game
            if action == "native-loot-release-escrows":
                released.extend(arguments)
                return self.host.last_game
            return await self.capture(action, *arguments, **options)

        self.bridge.command.side_effect = command
        self.host.commit_checkpoint.side_effect = OSError("uncommitted reward checkpoint")
        with self.assertRaisesRegex(OSError, "uncommitted reward checkpoint"):
            await self.host.checkpoint_native(self.bridge)
        self.assertIs(self.host.party[key]["escrow"], pending)
        self.assertFalse(released)

        self.host.commit_checkpoint.side_effect = None
        self.assertEqual(await self.host.checkpoint_native(self.bridge), 19)
        frame = self.host.party[key]["escrow"]
        self.assertEqual(self.host.commit_checkpoint.await_args.args[0][key]["escrow"], frame)
        native_host_save.verify_record(self.host.native_profile, frame)
        self.assertEqual(released, [slot])

    async def test_explicit_save_keeps_the_observed_owner_when_a_retained_capture_outlives_the_lease(self):
        guest = "departed-character"
        pawn = "departed-pawn"
        lease = "departing-lease"
        self.host.pending_guest_saves[guest] = (pawn, {"map": CROSSROADS, "location": [1, 2, 3], "health": 20})
        self.host.guest_lease_ids = Mock(return_value={guest: lease})

        async def command(action, *arguments, **options):
            if action == "native-guest-save-release-retained":
                self.host.commit_checkpoint.assert_awaited_once()
                self.assertEqual(arguments[0], guest)
                return self.host.last_game
            if action == "native-guest-save-capture-retained":
                character, slot = arguments
                self.assertEqual(character, guest)
                self.host.guest_lease_ids.return_value = {}
                native_host_save.slot_path(self.host.native_profile, slot).write_bytes(b"GVAS" + bytes(32))
                proof = {"map": CROSSROADS, "pawn": pawn, "slot": slot, "health": 19}
                return {**self.host.last_game, "native_guest_save_retained_frames": {guest: proof}}
            return await self.capture(action, *arguments, **options)

        self.bridge.command.side_effect = command
        self.assertEqual(await self.host.checkpoint_native(self.bridge), 19)
        recorded = self.host.commit_checkpoint.await_args.kwargs
        self.assertEqual(recorded["require_guest_frames"], {guest})
        expected, state = recorded["retained_guest_changes"][guest]
        self.assertEqual(expected, lease)
        self.assertIsNone(recorded["unleased_states"])
        self.assertEqual((state["health"], state["native_guest_save"]["character_id"]), (19, guest))
        self.assertFalse(self.host.pending_guest_saves)

    async def test_scientist_arrival_checkpoints_stock_progress(self):
        profile = self.host.native_profile
        slot = native_host_save.new_slot()
        native_host_save.slot_path(profile, slot).write_bytes(b"GVAS" + bytes(32))
        frame = native_host_save.record(profile, slot, SCIENTIST_SHOP)
        key = native_resident_scientist.KEY
        progress = native_resident_scientist.parse_progress(("64", "1", "2"))
        store_path = self.host.store.path.parent / "scientist"

        with CampaignStore(store_path) as store:
            host = Host(store, Mock(), "test", None, "127.0.0.1", 0, False, None,
                        native_backend="cpp", native_events=True, native_guest=True,
                        native_zones=True, authored_zones=True, native_profile=profile)
            host.last_game = {"state": "hosting", "map": SCIENTIST_SHOP, key: progress}
            self.assertEqual(await host.commit_checkpoint(None, native_record=frame), 1)
            self.assertIs(host.last_game[key], progress)

        with CampaignStore(store_path) as reopened:
            world = reopened.status()["world"]
            self.assertEqual(world["map"], SCIENTIST_SHOP)
            self.assertEqual(world["native_observation"][key], [64, 1, 2])

    async def test_checkpoint_pruning_preserves_both_revisions_and_failure_is_deferred(self):
        profile = self.host.native_profile

        def generation():
            slot = native_host_save.new_slot()
            path = native_host_save.slot_path(profile, slot)
            path.write_bytes(b"GVAS" + bytes(32))
            return path, native_host_save.record(profile, slot, CROSSROADS)

        prior_path, prior = generation()
        next_path, next_frame = generation()
        orphan, _ = generation()
        store = self.enterContext(CampaignStore(self.host.store.path.parent / "campaign"))
        store.checkpoint({"native_host_save": prior}, {})
        self.host.store = store
        self.host.checkpoint_contents = Mock(return_value=({"native_host_save": next_frame}, {}))
        self.assertEqual(await Host.commit_checkpoint(self.host, None, native_record=next_frame), 2)
        self.assertTrue(prior_path.is_file())
        self.assertTrue(next_path.is_file())
        self.assertFalse(orphan.exists())

        with patch.object(native_host_save, "prune", side_effect=PermissionError("busy")):
            self.assertEqual(await Host.commit_checkpoint(self.host, None, native_record=next_frame), 3)
        self.assertEqual(store.status()["revision"], 3)
        self.host.control.event.assert_called_once_with("native_host_save_prune_deferred", reason="busy")

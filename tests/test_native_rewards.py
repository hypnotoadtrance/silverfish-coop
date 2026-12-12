import asyncio
import tempfile
import time
import unittest
from copy import deepcopy
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import AsyncMock, Mock, patch

from test_party_members import connection, snapshot
from tools.silverfish import native_rewards, party
from tools.silverfish.campaign import CampaignStore
from tools.silverfish.multi_host import MultiHost
from tools.silverfish.party_members import PartyMembers
from tools.silverfish.travel import CROSSROADS


class GuestRewardRecoveryTests(unittest.IsolatedAsyncioTestCase):
    async def test_same_visit_rejoin_cannot_reuse_a_completed_quest_xp_reply(self):
        owner = "96d75fab-3f2f-5e77-a484-0fa4bbbcc941"
        save = owner.replace("-", "")
        scope = ("1" * 32, "2" * 32, CROSSROADS, "exact pawn")
        client = SimpleNamespace(
            stock_join_generation=1, stock_interaction_scope=lambda: scope,
            invite={"character_id": owner}, last_game={"save_scope": save}, gameplay_seen=time.monotonic(),
            gameplay={native_rewards.FRAME: dict(zip(("session", "visit", "map"), scope[:3]),
                                                 character=owner, earned=40)},
            bridge=SimpleNamespace(command=AsyncMock(return_value=40)), control=Mock(),
        )
        rewards = native_rewards.GuestRewards()
        self.addAsyncCleanup(rewards.close)
        await rewards.sync(client, True)
        await rewards.task

        # The receipt is ready when the worker first sees the new connection.
        client.stock_join_generation += 1
        await rewards.sync(client, True)
        self.assertIsNone(rewards.earned)
        await asyncio.wait_for(rewards.task, .5)
        await rewards.sync(client, True)
        await rewards.sync(client, True)

        commands = client.bridge.command.await_args_list
        self.assertEqual(len(commands), 2)
        self.assertEqual(commands[0], commands[1])
        self.assertEqual(commands[1].args, (native_rewards.PROJECT, *scope[:3], save, scope[-1], "40"))
        self.assertEqual(rewards.earned, 40)


class NativeRewardDurabilityTests(unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.now = 1000.0
        self.store = CampaignStore(Path(scratch.name) / "campaign", clock=lambda: self.now)
        self.addCleanup(self.store.close)
        self.members = PartyMembers(self.store, max_guests=2, clock=lambda: self.now)
        self.invites = [self.store.issue_invitation(name, name) for name in ("Grace", "Active")]
        self.grace, self.active = (row["character_id"] for row in self.invites)
        self.disconnected = self.invites[0]["guest_id"]
        rows = [connection(1), connection(2)]
        self.pawns = {row["pawn"]: invite["character_id"] for row, invite in zip(rows, self.invites)}
        self.base = snapshot(3, *rows)
        self.base["pawns"]["local"] = {"name": "HostPawn", "health": 100, "location": [0, 0, 0]}
        self.base["native_guest_xp_ready"] = True
        self.base["native_guest_save_members"] = {pawn: {"state": "bound"} for pawn in self.pawns}

        host = self.host = object.__new__(MultiHost)
        host.store, host.members, host.last_game = self.store, self.members, self.base
        host.native_profile, host.native_guest, host.native_zones = object(), True, True
        host.native_checkpoint_unsafe = host.stopping = False
        host.zone_epoch = "12" * 16
        host.allowed_maps, host.control = {CROSSROADS}, Mock()
        host.party = party.new_party()
        host.pending_host_save = None
        host.pending_guest_saves = {}
        host.resident_bags = SimpleNamespace(pending=False)
        host.resident_placed_pickups = SimpleNamespace(checkpoint_pending=False)

        self.live_xp = dict.fromkeys(self.pawns.values(), 10)
        self.slots = {}
        self.capture_guest = lambda character: None
        self.bridge = SimpleNamespace(command=self.stock_action)
        for index, invite in enumerate(self.invites):
            member = self.members.admit(game=snapshot(index + 1, *rows[:index]), **invite).member
            binding = self.members.observe(snapshot(index + 2, *rows[:index + 1])).assignment
            self.members.mark_ready(member.guest_id, binding)
            frame = {"character_id": member.character_id, "slot": f"old-{index}", "xp": 10, "map": CROSSROADS}
            self.store.save_character(member.lease_id, {"native_guest_save": frame})
            party.add_player(host.party, member.character_id)
            native_rewards.queue(host.party["players"][member.character_id], 1)
        self.store.save_world({"map": CROSSROADS, "party": host.party})
        self.enterContext(patch("tools.silverfish.native_host_save.record", side_effect=self.stock_record))
        self.enterContext(patch("tools.silverfish.native_host_save.prune"))

    def stock_record(self, profile, slot, area, *, flush):
        return {"slot": slot, "map": area, "xp": self.slots[slot]}

    async def stock_action(self, action, primary, secondary=None, *, timeout):
        state = deepcopy(self.base)
        if action == "native-guest-quest-xp":
            character = self.pawns[primary]
            before = self.live_xp[character]
            self.live_xp[character] += int(secondary)
            state["native_guest_xp"] = {"map": CROSSROADS, "pawn": primary, "before": before, "after": self.live_xp[character]}
        elif action == "native-guest-save-retain":
            self.assertEqual(self.pawns[primary], secondary)
        elif action == "native-host-save-capture":
            self.slots[primary] = None
            state["native_host_save"] = {"state": "captured", "map": CROSSROADS, "pawn": "HostPawn", "slot": primary}
        elif action == "native-guest-save-capture":
            character = self.pawns[primary]
            self.slots[secondary] = self.live_xp[character]
            state["native_guest_save_member_frames"] = {
                primary: {"state": "captured", "map": CROSSROADS, "pawn": primary, "slot": secondary},
            }
            self.capture_guest(character)
        else:
            self.fail(f"Unexpected stock action {action}")
        return state

    def saved_awards(self):
        saved = self.store.status()
        xp = {row["character_id"]: row["state"]["native_guest_save"]["xp"] for row in saved["characters"]}
        pending = {character: player.get(native_rewards.PENDING, 0)
                   for character, player in saved["world"]["party"]["players"].items()}
        return xp, pending

    def test_native_earned_xp_projects_to_its_owner_and_keeps_a_newer_receipt(self):
        rewards = native_rewards.ResidentRewards()
        self.host.control.generation = "session"
        self.host.zone_epoch = "visit"
        self.base[native_rewards.HOST_EARNED] = {self.active: 3}
        self.assertEqual(rewards.frame(self.host, self.active)["earned"], 3)
        self.assertIsNone(rewards.frame(self.host, self.grace))
        rewards.earned[self.active] = 4
        self.assertEqual(rewards.frame(self.host, self.active)["earned"], 4)

    async def test_lost_xp_receipt_can_settle_against_the_retained_save_after_departure(self):
        host, owner = self.host, self.active
        rewards = host.resident_quest_rewards = native_rewards.ResidentRewards()
        host.transitioning = False
        pawn = next(pawn for pawn, character in self.pawns.items() if character == owner)
        host.native_recipients = Mock(return_value={owner: {"connected": True, "pawn": pawn}})
        host.pending_guest_saves[owner] = (pawn, {})
        calls = []

        async def grant(action, area, target, character, operation, amount, *, timeout):
            self.assertEqual((action, area, character, amount), (native_rewards.RESIDENT, CROSSROADS, owner, "1"))
            calls.append((target, operation))
            if len(calls) == 1:
                self.live_xp[owner] += 1
                raise TimeoutError("lost grant confirmation")
            self.assertEqual((target, operation), ("-", calls[0][1]))
            return 10, 11, 1

        bridge = SimpleNamespace(command=AsyncMock(side_effect=grant))
        with patch("tools.silverfish.native_inventory.retain_guest_save", new_callable=AsyncMock, return_value=True):
            await rewards.settle(host, bridge)
            with self.assertRaisesRegex(party.RuleError, "native_quest_xp_settlement_pending"):
                await host.checkpoint_native(bridge)
            host.native_recipients.return_value = {}
            rewards.retry_after.clear()
            await rewards.settle(host, bridge)
            await rewards.settle(host, bridge)

        self.assertEqual(len(calls), 2)
        self.assertEqual(self.live_xp[owner], 11)
        self.assertFalse(rewards.active)
        self.assertNotIn(native_rewards.PENDING, host.party["players"][owner])
        self.assertEqual(host.party["players"][self.grace][native_rewards.PENDING], 1)
        self.assertIn(owner, host.pending_guest_saves)

    async def test_quest_xp_yields_to_new_input_between_native_grants(self):
        host = self.host
        host.transitioning = False
        host.native_recipients = Mock(return_value={
            owner: {"connected": True, "pawn": pawn} for pawn, owner in self.pawns.items()
        })
        rewards = native_rewards.ResidentRewards()
        new_input = asyncio.Event()
        grants = []

        async def grant(action, area, target, owner, operation, amount, *, timeout):
            self.assertEqual((action, area, amount), (native_rewards.RESIDENT, CROSSROADS, "1"))
            self.assertEqual(self.pawns[target], owner)
            grants.append(owner)
            new_input.set()
            return 10, 11, 1

        bridge = SimpleNamespace(command=AsyncMock(side_effect=grant))
        with patch("tools.silverfish.native_inventory.retain_guest_save", new_callable=AsyncMock, return_value=True):
            await rewards.settle(host, bridge, input_pending=new_input.is_set)
            self.assertEqual(grants, [self.grace])
            self.assertEqual(host.party["players"][self.active][native_rewards.PENDING], 1)
            # Another pass still makes progress when guest input stays busy.
            await rewards.settle(host, bridge, input_pending=new_input.is_set)
            await rewards.settle(host, bridge, input_pending=new_input.is_set)

        self.assertEqual(grants, [self.grace, self.active])
        self.assertFalse(rewards.active)
        self.assertEqual(rewards.earned, {self.grace: 1, self.active: 1})

    async def test_grace_keeps_queued_xp_until_the_same_guest_reconnects(self):
        self.members.disconnect(self.disconnected)
        self.now += 89
        await native_rewards.settle(self.host, self.bridge)
        self.assertEqual(self.saved_awards(), ({self.grace: 10, self.active: 11}, {self.grace: 1, self.active: 0}))
        self.assertEqual(self.live_xp, {self.grace: 10, self.active: 11})

        self.assertTrue(self.members.admit(game=self.base, **self.invites[0]).resumed)
        await native_rewards.settle(self.host, self.bridge)
        await native_rewards.settle(self.host, self.bridge)
        self.assertEqual(self.saved_awards(), ({self.grace: 11, self.active: 11}, {self.grace: 0, self.active: 0}))
        self.assertEqual(self.live_xp, {self.grace: 11, self.active: 11})

    async def test_expired_lease_cannot_commit_pending_clear_even_after_its_frame_captured(self):
        def expire_first(character):
            if character == self.grace:
                self.members.disconnect(self.disconnected)
                self.now += 90

        self.capture_guest = expire_first
        revision = self.store.status()["revision"]
        with self.assertRaisesRegex(RuntimeError, "omit a newly modified detached guest save"):
            await native_rewards.settle(self.host, self.bridge)

        self.assertEqual(self.live_xp, {self.grace: 11, self.active: 11})
        self.assertEqual(self.saved_awards(), ({self.grace: 10, self.active: 10}, {self.grace: 1, self.active: 1}))
        self.assertEqual(self.store.status()["revision"], revision)
        self.assertTrue(self.host.native_checkpoint_unsafe)
        self.assertTrue(self.host.stopping)

    async def test_live_rewards_retain_detached_xp_and_leave_the_checkpoint_unchanged(self):
        self.base["native_guest_save_retention"] = True
        revision = self.store.status()["revision"]
        self.members.disconnect(self.disconnected)

        await native_rewards.settle(self.host, self.bridge)
        self.assertEqual(self.live_xp, {self.grace: 10, self.active: 11})
        self.assertEqual(set(self.host.pending_guest_saves), {self.active})
        self.assertEqual(self.host.party["players"][self.grace][native_rewards.PENDING], 1)

        self.assertTrue(self.members.admit(game=self.base, **self.invites[0]).resumed)
        await native_rewards.settle(self.host, self.bridge)
        await native_rewards.settle(self.host, self.bridge)

        self.assertEqual(self.live_xp, {self.grace: 11, self.active: 11})
        self.assertEqual(set(self.host.pending_guest_saves), {self.grace, self.active})
        self.assertEqual(self.saved_awards(), ({self.grace: 10, self.active: 10}, {self.grace: 1, self.active: 1}))
        self.assertEqual(self.store.status()["revision"], revision)

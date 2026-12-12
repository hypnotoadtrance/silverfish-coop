import asyncio
from functools import partial
from types import SimpleNamespace
from unittest import IsolatedAsyncioTestCase
from unittest.mock import AsyncMock, Mock, patch

from tools.silverfish import native_loot, native_resident_bags, native_rest, party
from tools.silverfish.service import Host
from tools.silverfish.local_bridge import LocalCommandNotSubmitted, LocalCommandReplyUnavailable
from tools.silverfish.travel import OBSERVATORY


class NativeRestTests(IsolatedAsyncioTestCase):
    def setUp(self):
        level, bed, actor = native_rest.site(OBSERVATORY)
        campaign = party.new_party()
        party.add_player(campaign, "host")
        self.host = SimpleNamespace(
            party=campaign, last_game={"map": OBSERVATORY, "state": "hosting", "pawns": {"local": {"name": "host-pawn"}}},
            last_seen=1.0, native_zones=True, native_profile=object(), allowed_maps={OBSERVATORY},
            resident_native_host=True, stopping=False, transitioning=False, native_checkpoint_unsafe=False,
            item_travel_pending=lambda: False, world_flush_supported=False, checkpoint_native=AsyncMock(return_value=8),
            control=SimpleNamespace(event=Mock(), generation="session"), zone_epoch="visit",
            resident_bags=native_resident_bags.HostBags(),
        )
        self.proof = {"map": OBSERVATORY, "pawn": "host-pawn", "actor": actor, "bed": bed, "level": level,
                      "location": [1, 2, 3], "eligible": True, "hours": 2, "before": 14400, "after": 21600}
        self.operation = "a" * 32
        self.enterContext(patch.object(native_rest.native_host_dig_live, "checkpoint_pending", return_value=False))

    async def test_lost_rest_reply_reuses_stock_selection_and_saves_once(self):
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[self.proof, TimeoutError(), self.proof]))
        first = await native_rest.perform(self.host, bridge, self.operation, 2, sequence=9)
        replay = await native_rest.perform(self.host, bridge, self.operation, 2, sequence=9)
        self.assertEqual(first, replay)
        _, apply, retry = bridge.command.await_args_list
        self.assertEqual(apply.args, retry.args)
        self.assertEqual(retry.args[-3:], ("9", "2", "0"))
        self.host.checkpoint_native.assert_awaited_once()
        self.assertFalse(self.host.native_checkpoint_unsafe)

    async def test_unreadable_rest_reply_recovers_the_same_selection(self):
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[
            self.proof, LocalCommandReplyUnavailable("The local co-op command receipt is unreadable"), self.proof,
        ]))
        result = await native_rest.perform(self.host, bridge, self.operation, 2, sequence=9)

        self.assertEqual(result["native_rest"], self.proof)
        _, apply, retry = bridge.command.await_args_list
        self.assertEqual(apply.args, retry.args)
        self.host.checkpoint_native.assert_awaited_once()
        self.assertFalse(self.host.native_checkpoint_unsafe)
        self.assertFalse(self.host.stopping)

    async def test_unreadable_rest_reply_after_a_busy_lane_still_recovers(self):
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[
            self.proof, LocalCommandNotSubmitted(), LocalCommandReplyUnavailable(), self.proof,
        ]))
        result = await native_rest.perform(self.host, bridge, self.operation, 2, sequence=9)

        self.assertEqual(result["native_rest"], self.proof)
        _, first, apply, retry = bridge.command.await_args_list
        self.assertEqual(first.args, apply.args)
        self.assertEqual(apply.args, retry.args)
        self.host.checkpoint_native.assert_awaited_once()
        self.assertFalse(self.host.native_checkpoint_unsafe)
        self.assertFalse(self.host.stopping)

    async def test_mounted_stock_bed_uses_its_interaction_receipt_for_the_checkpoint(self):
        area = "/CustomCamp/Maps/Shelter-West"
        actor = f"Custom-SavePoint_C {area}.Shelter-West:PersistentLevel.Camp-Bed_2"
        self.host.last_game["map"] = area
        self.host.allowed_maps.add(area)
        proof = {**self.proof, "map": area, "actor": actor, "bed": "Camp-Bed_2-Shelter-West-", "level": "Shelter-West"}
        bridge = SimpleNamespace(command=AsyncMock(return_value=proof))
        result = await native_rest.perform(self.host, bridge, self.operation, 2, sequence=9, actor=actor)
        self.assertEqual(result["native_rest"], proof)
        self.assertEqual([call.args[1:4] for call in bridge.command.await_args_list],
                         [(area, "host-pawn", actor), (area, "host-pawn", actor)])
        self.assertEqual(self.host.party["checkpoint"], {"map": area, "location": proof["location"]})

    async def test_mounted_stock_rest_preserves_a_hyphenated_streaming_level(self):
        area = "/CustomCamp/Maps/Shelter-West"
        bed = "/CustomCamp/Maps/Bunk-House.Bunk-House:PersistentLevel.Camp-Bed_2"
        actor = f"Custom-SavePoint_C {bed}"
        self.host.last_game["map"] = area
        self.host.allowed_maps.add(area)
        proof = {**self.proof, "map": area, "actor": actor, "bed": bed, "level": "Shelter-West"}
        bridge = SimpleNamespace(command=AsyncMock(return_value=proof))

        result = await native_rest.perform(self.host, bridge, self.operation, 2, sequence=9, actor=actor)

        self.assertEqual(result["native_rest"], proof)
        self.assertEqual([call.args[1:4] for call in bridge.command.await_args_list],
                         [(area, "host-pawn", actor), (area, "host-pawn", actor)])
        self.host.checkpoint_native.assert_awaited_once()

    async def test_stock_rest_waits_for_guest_reports_before_reading_or_saving(self):
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[self.proof, self.proof]))
        relay = object()
        roles = {"host": "host", "guest": "player"}
        self.host.roles = Mock(return_value=roles)
        settle = self.host.settle_checkpoint_reports = AsyncMock(side_effect=[False, True])
        with self.assertRaisesRegex(native_rest.RestRefused, "native_rest_reports_pending"):
            await native_rest.perform(self.host, bridge, self.operation, 2, sequence=9, transport=relay)
        bridge.command.assert_not_awaited()
        self.host.checkpoint_native.assert_not_awaited()
        self.assertFalse(self.host.native_checkpoint_unsafe)

        await native_rest.perform(self.host, bridge, self.operation, 2, sequence=9, transport=relay)
        settle.assert_awaited_with(bridge, relay, roles, kind="rest")
        self.assertEqual(settle.await_count, 2)
        self.host.checkpoint_native.assert_awaited_once()

    async def test_spawned_bed_persists_verified_fallback_start(self):
        actor = self.proof["actor"].replace("SavePoint_BP_C_3", "SavePoint_BP_C_2147482500")
        inspected = {**self.proof, "actor": actor, "bed": "start:PlayerStart_4"}
        bridge = SimpleNamespace(command=AsyncMock(return_value=inspected))
        result = await native_rest.perform(self.host, bridge, self.operation, 2, sequence=9, actor=actor)
        self.assertEqual(result["native_rest"]["bed"], "start:PlayerStart_4")
        self.host.checkpoint_native.assert_awaited_once()

    async def test_spawned_bed_rejects_a_changed_checkpoint_receipt(self):
        actor = self.proof["actor"].replace("SavePoint_BP_C_3", "SavePoint_BP_C_2147482500")
        inspected = {**self.proof, "actor": actor, "bed": "start:PlayerStart_4"}
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[inspected, {**inspected, "bed": "start:PlayerStart_5"}]))
        with self.assertRaisesRegex(RuntimeError, "exact stock rest was not verified"):
            await native_rest.perform(self.host, bridge, self.operation, 2, sequence=9, actor=actor)
        self.host.checkpoint_native.assert_not_awaited()

    async def test_resident_host_loop_settles_guest_work_before_stock_rest_and_travel(self):
        host = self.host
        host.wire_board_enabled = False
        host.native_loot_input = False
        host.observe = AsyncMock()
        host.stock_doors = SimpleNamespace(settle=Mock())
        host.pending_shop_trade = host.pending_board_contract = None
        host.resident_barter = SimpleNamespace(pending=None)
        host.mindcore_carry = None
        host.sync_native_health_limits = Mock()
        host.project_guest_sprints = AsyncMock()
        host.remember_resident_guest_states = Mock()
        host.guest_inventory_snapshots = SimpleNamespace(transfers={})
        host.resident_quest_rewards = SimpleNamespace(settle=AsyncMock(), active={})
        host.resident_party = SimpleNamespace(visit=None)
        host.resident_wipe = SimpleNamespace(draft=None)
        host.resident_sealed_packages = SimpleNamespace(pending=None, poll_host=AsyncMock())
        host.resident_package_handoff = SimpleNamespace(pending=None, poll=AsyncMock())
        host.resident_placed_pickups = SimpleNamespace(checkpoint_pending=False)
        host.resident_drops = SimpleNamespace(pending={})
        host.service_resident_placed_pickups = AsyncMock()
        host.service_resident_transport = AsyncMock()
        host.service_native_rest_requests = partial(Host.service_native_rest_requests, host)
        host.native_requests = asyncio.Queue()
        for operation in ("guest reload", "guest inventory layout"):
            host.native_requests.put_nowait(operation)
        applied = []
        rewards_after = []

        async def apply_guest_work(_bridge):
            applied.append(host.native_requests.get_nowait())

        async def settle_rewards(_host, _bridge, *, input_pending=None):
            rewards_after.append(tuple(applied))
            if input_pending is not None:
                self.assertEqual(input_pending(), len(applied) == 1)

        host.service_guest_native_batch = AsyncMock(side_effect=apply_guest_work)
        host.resident_quest_rewards.settle.side_effect = settle_rewards
        host.service_requests = AsyncMock()
        host.pickup_audio = Mock()
        host.voice_audio = Mock()
        host.resident_audio = Mock()
        host.avatar_looks = Mock()
        host.resident_avatar_view = SimpleNamespace(sync=AsyncMock())
        host.native_recipients = dict
        host.native_health_readback = None
        host.store = SimpleNamespace(character_names=Mock(return_value={}))
        host.publish_host_status = Mock()
        host.native_request_ready = object()
        host.party[native_loot.STATE_KEY] = {"runtime crate": {}}

        async def travel(_bridge, _transport):
            self.assertEqual(applied, ["guest reload", "guest inventory layout"])
            self.assertEqual(rewards_after, [("guest reload",), tuple(applied)])
            self.assertEqual(retire.await_count, 2)
            perform.assert_awaited_once_with(host, bridge, self.operation, 2, insomnia=False,
                                             sequence=9, transport=transport, actor=self.proof["actor"])

        async def stop(*_args, **_kwargs):
            if len(applied) == 1:
                bridge.resident_rest_requests.assert_not_called()
                host.service_resident_transport.assert_not_awaited()
            else:
                host.stopping = True

        host.service_authored_zone_requests = travel
        bridge = SimpleNamespace(
            process=Mock(poll=Mock(return_value=None)), stock_door_confirmations=Mock(return_value=[]),
            resident_rest_requests=Mock(return_value=[
                (self.operation, OBSERVATORY, "another pawn", self.proof["actor"], 2, False, 8),
                (self.operation, OBSERVATORY, self.proof["pawn"], self.proof["actor"], 2, False, 9),
            ]),
            wait_for_interaction=AsyncMock(side_effect=stop),
        )
        transport = object()
        with (patch.object(native_loot, "retire_runtime_crates", new_callable=AsyncMock) as retire,
              patch.object(native_rest, "perform", new_callable=AsyncMock) as perform):
            await Host.run_resident_host(host, bridge, transport)
        bridge.resident_rest_requests.assert_called_once_with()
        host.service_resident_transport.assert_awaited_once_with(bridge, transport)

    async def test_unsubmitted_rest_clears_save_guard_and_leaves_session_running(self):
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[
            self.proof, LocalCommandNotSubmitted(), LocalCommandNotSubmitted(),
        ]))
        with self.assertRaisesRegex(native_rest.RestRefused, "native_rest_bridge_busy"):
            await native_rest.perform(self.host, bridge, self.operation, 2, sequence=9)
        self.host.checkpoint_native.assert_not_awaited()
        self.assertFalse(self.host.native_checkpoint_unsafe)
        self.assertFalse(self.host.stopping)

    async def test_rest_defers_before_changing_stock_time_during_uncertain_bag_claim(self):
        self.host.resident_bags.pending["bone-bag"] = (("session", "visit", OBSERVATORY), "claim")
        bridge = SimpleNamespace(command=AsyncMock())
        with self.assertRaisesRegex(party.RuleError, native_resident_bags.PENDING):
            await native_rest.perform(self.host, bridge, self.operation, 2, sequence=9)
        bridge.command.assert_not_awaited()
        self.host.checkpoint_native.assert_not_awaited()
        self.assertFalse(self.host.native_checkpoint_unsafe)
        self.assertFalse(self.host.stopping)

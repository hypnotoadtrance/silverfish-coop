import asyncio
from types import SimpleNamespace
import unittest
from unittest.mock import AsyncMock, Mock

from tools.silverfish import native_inventory_grant, native_loose_pickup, native_resident_placed_pickup as pickup, party
from tools.silverfish.local_bridge import LocalCommandNotSubmitted, LocalCommandReplyUnavailable
from tools.silverfish.travel import CROSSROADS, OBSERVATORY


SESSION, EPOCH, SAVE, OPERATION, OTHER_OP, NEXT_EPOCH = (c * 32 for c in "123456")
OWNER = "00000000-0000-0000-0000-000000000001"
FRIEND = "00000000-0000-0000-0000-000000000002"
SOURCE = f"{OBSERVATORY}.Observitory_P:PersistentLevel.Bandage_BP_C_2"
OTHER = f"{OBSERVATORY}.Observitory_P:PersistentLevel.Bandage_BP_C_9"
CLASS = "/Game/Classes/Items/Bandage_BP.Bandage_BP_C"
GUID, TEXT = "A" * 32, "(Ammo=7)"
ITEM = {"status": "claimed", "guid": GUID, "mode": 0, "text": TEXT}


def pawn(index):
    return f"Player_FP_C {OBSERVATORY}.Observitory_P:PersistentLevel.Player_FP_C_{index}"


class ProtocolTests(unittest.TestCase):
    def test_resident_target_refuses_streamed_actor_occurrences(self):
        with self.assertRaisesRegex(party.RuleError, "invalid_target"):
            pickup.target(EPOCH, f"{CROSSROADS}|{SOURCE}", CLASS)

    def test_compact_host_and_guest_receipts_require_ticket_verb_and_exact_merge_math(self):
        request = ("1", pickup.ACTION, SAVE, OBSERVATORY, OWNER, pawn(1), OPERATION, SOURCE, CLASS)
        header = f"{pickup.REPLY}\t1\t1\t{pickup.ACTION}\t"
        row = f"item\t{GUID}\t0\t{TEXT}\n"
        self.assertEqual(pickup.parse_reply(header + "claimed\t-\n" + row, request), ITEM)
        self.assertEqual(pickup.parse_reply(header + "claimed\t-\n" + row.replace("\t0\t", "\t1\t"), request),
                         {**ITEM, "mode": 1})
        merge = ("merged\t-\n" + row + "merge\t4\t3\t7\n")
        self.assertEqual(pickup.parse_reply(header + merge, request)["merge"], {"amount": 4, "before": 3, "after": 7})
        for invalid in (header + merge[:-2] + "8\n", header.replace("\t1\t1\t", "\t1\t2\t") + merge,
                        header + "claimed\t-\n" + row + row, header + "merged\t-\n" + row,
                        header + "claimed\t-\n" + row.replace("\t0\t", "\t3\t")):
            with self.subTest(invalid=invalid), self.assertRaises(pickup.PickupReplyError):
                pickup.parse_reply(invalid, request)
        with self.assertRaisesRegex(pickup.PickupRefused, "source_unavailable"):
            pickup.parse_reply(header + "error\tnative_placed_pickup_source_unavailable\n", request)
        view = ("1", pickup.VIEW, SESSION, EPOCH, SAVE, OBSERVATORY, pawn(1), SOURCE, CLASS, "retire")
        acknowledgment = f"{pickup.REPLY}\t1\t1\t{pickup.VIEW}\tretired\t-\n"
        self.assertEqual(pickup.parse_reply(acknowledgment, view), {"status": "retired"})
        with self.assertRaises(pickup.PickupReplyError):
            pickup.parse_reply(acknowledgment, (*view[:-1], "restore"))

    def test_stock_respawn_census_checks_exact_occurrences_scope_and_revision(self):
        request = ("1", pickup.RESPAWNS, SAVE, OBSERVATORY, pawn(0), "0")
        header = "\t".join((pickup.RESPAWN_REPLY, "1", *request[:5], "accepted", "2")) + "\n"
        row = f"stock\t{SOURCE}\t{CLASS}\thidden\n"
        self.assertEqual(pickup.parse_respawns(header + row, request),
                         {"revision": 2, "rows": {SOURCE: (CLASS, False)}})
        self.assertEqual(pickup.parse_respawns(header, (*request[:-1], "2")), {"revision": 2, "rows": None})
        for bad in (header + row + row, header + row.replace(OBSERVATORY, CROSSROADS),
                    header.replace(SAVE, SESSION) + row):
            with self.assertRaises(pickup.PickupReplyError):
                pickup.parse_respawns(bad, request)


class HostClaimsTests(unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        campaign = party.new_party()
        for player in ("host", OWNER, FRIEND):
            party.add_player(campaign, player)
        self.host = SimpleNamespace(
            resident_native_host=True, stopping=False, transitioning=False, native_checkpoint_unsafe=False,
            zone_epoch=EPOCH, control=SimpleNamespace(generation=SESSION, event=Mock()), party=campaign,
            last_game={"state": "hosting", "map": OBSERVATORY, "save_scope": SAVE,
                       "pawns": {"local": {"name": pawn(0)}, "guest": {"name": pawn(1)}, "guest2": {"name": pawn(2)}}},
            native_recipients=lambda: {OWNER: {"pawn": pawn(1), "connected": True},
                                       FRIEND: {"pawn": pawn(2), "connected": True}},
            pending_host_save=False, queue_guest_save=Mock(), checkpoint_native=AsyncMock(),
        )
        self.bridge = SimpleNamespace(local_bridge=object(), command=AsyncMock(return_value=ITEM))
        self.worker = pickup.HostClaims()
        self.request = pickup.target(EPOCH, SOURCE, CLASS)

    async def test_competing_host_and_guest_claim_only_publish_winner_and_replay_same_revision(self):
        entered = asyncio.Event()
        complete = asyncio.Event()

        async def dispatch(*_args, **_kwargs):
            entered.set()
            await complete.wait()
            return {**ITEM, "status": "merged", "merge": {"amount": 4, "before": 3, "after": 7}}

        self.bridge.command.side_effect = dispatch
        first = asyncio.create_task(self.worker.claim(self.host, self.bridge, OWNER, self.request, OPERATION))
        await entered.wait()
        second = asyncio.create_task(self.worker.claim(self.host, self.bridge, "host", self.request, OTHER_OP))
        complete.set()
        outcome = await first
        with self.assertRaisesRegex(party.RuleError, "already_claimed"):
            await second
        self.host.party["players"][OWNER]["downed"] = True
        self.host.party["players"][OWNER]["health"] = 0
        self.assertEqual(await self.worker.claim(self.host, self.bridge, OWNER, self.request, OPERATION), outcome)
        typed = outcome[native_inventory_grant.PICKUP]
        self.assertEqual((typed["owner"], typed["guid"], typed["revision"], typed["previous_pickup"]), (OWNER, GUID, 1, 0))
        receipt = self.host.party["receipts"][OWNER][0]["result"]
        self.assertNotIn(native_inventory_grant.PICKUP, receipt)
        self.assertEqual(receipt[native_loose_pickup.PROOF]["stack_merge"], {"amount": 4, "before": 3, "after": 7})
        native_loose_pickup.validate_records(self.host.party, (OWNER, FRIEND))
        self.assertEqual(self.worker.frame(self.host)["items"], {SOURCE: CLASS})
        self.host.zone_epoch = NEXT_EPOCH
        self.assertEqual(self.worker.frame(self.host)["items"], {})
        with self.assertRaisesRegex(party.RuleError, "visit_unavailable"):
            await self.worker.claim(self.host, self.bridge, OWNER, self.request, OPERATION)
        self.bridge.command.assert_awaited_once()
        self.host.queue_guest_save.assert_called_once_with(OWNER, pawn(1), game=self.host.last_game)
        self.host.checkpoint_native.assert_not_awaited()

    async def test_persistent_pickup_marks_host_dirty_and_retires_source_on_revisit(self):
        self.bridge.command.return_value = {**ITEM, "mode": 2}
        outcome = await self.worker.claim(self.host, self.bridge, OWNER, self.request, OPERATION)
        self.assertEqual(outcome[native_loose_pickup.PROOF]["mode"], 2)
        self.assertTrue(self.host.pending_host_save)
        self.host.queue_guest_save.assert_called_once_with(OWNER, pawn(1), game=self.host.last_game)
        self.host.checkpoint_native.assert_not_awaited()

        self.host.zone_epoch = NEXT_EPOCH
        self.assertEqual(self.worker.frame(self.host)["items"], {SOURCE: CLASS})
        with self.assertRaisesRegex(party.RuleError, "already_claimed"):
            await self.worker.claim(self.host, self.bridge, FRIEND, pickup.target(NEXT_EPOCH, SOURCE, CLASS), OTHER_OP)
        self.bridge.command.assert_awaited_once()

    async def test_timed_pickup_reappears_on_stock_revisit_without_eager_save_or_stale_hide(self):
        self.bridge.command.return_value = {**ITEM, "mode": 1}
        outcome = await self.worker.claim(self.host, self.bridge, OWNER, self.request, OPERATION)
        self.assertEqual(outcome[native_loose_pickup.PROOF]["mode"], 1)
        self.assertTrue(self.host.pending_host_save)
        self.assertEqual(self.worker.frame(self.host)["items"], {SOURCE: CLASS})
        self.host.checkpoint_native.assert_not_awaited()

        self.host.zone_epoch = NEXT_EPOCH
        new_target = pickup.target(NEXT_EPOCH, SOURCE, CLASS)
        self.assertEqual(self.worker.frame(self.host)["items"], {})
        with self.assertRaisesRegex(party.RuleError, "already_claimed"):
            await self.worker.claim(self.host, self.bridge, FRIEND, new_target, OTHER_OP)
        self.bridge.command.return_value = {"revision": 2, "rows": {SOURCE: (CLASS, False), OTHER: (CLASS, False)}}
        await self.worker.refresh_respawns(self.host, self.bridge)
        self.assertEqual(self.worker.frame(self.host)["items"], {SOURCE: CLASS, OTHER: CLASS})
        with self.assertRaisesRegex(party.RuleError, "already_claimed"):
            await self.worker.claim(self.host, self.bridge, FRIEND, new_target, OTHER_OP)

        # The stock rest/clock expires the activation. A new visit sees the newly loaded source.
        final_epoch = "7" * 32
        self.host.zone_epoch = final_epoch
        self.bridge.command.return_value = {"revision": 2, "rows": {SOURCE: (CLASS, True), OTHER: (CLASS, False)}}
        await self.worker.refresh_respawns(self.host, self.bridge)
        self.assertEqual(self.worker.frame(self.host)["items"], {OTHER: CLASS})
        self.bridge.command.return_value = {**ITEM, "mode": 1}
        await self.worker.claim(self.host, self.bridge, FRIEND, pickup.target(final_epoch, SOURCE, CLASS), OTHER_OP)
        self.assertEqual(self.worker.frame(self.host)["items"], {SOURCE: CLASS, OTHER: CLASS})
        self.host.checkpoint_native.assert_not_awaited()

    async def test_late_join_sees_stock_hidden_source_without_a_coop_claim(self):
        self.bridge.command.return_value = {"revision": 2, "rows": {SOURCE: (CLASS, False)}}
        await self.worker.refresh_respawns(self.host, self.bridge)
        self.assertNotIn(native_loose_pickup.STATE, self.host.party)
        frame = self.worker.frame(self.host)
        self.assertEqual(frame["items"], {SOURCE: CLASS})
        view = pickup.GuestView()
        scope = SESSION, EPOCH, OBSERVATORY, pawn(1)
        self.bridge.command.return_value = {"status": "retired"}
        client = SimpleNamespace(bridge=self.bridge, stock_interaction_scope=lambda: scope, last_game={"save_scope": SAVE})
        await view.project(client, frame)
        self.assertEqual(view.hidden, {SOURCE: CLASS})

    async def test_lost_native_reply_reconciles_exact_operation_before_unblocking_competing_claim(self):
        async def dispatch(*_args, **_kwargs):
            if self.bridge.command.await_count == 1:
                raise LocalCommandReplyUnavailable()
            return ITEM

        self.bridge.command.side_effect = dispatch
        with self.assertRaisesRegex(party.RuleError, pickup.PENDING):
            await self.worker.claim(self.host, self.bridge, OWNER, self.request, OPERATION)
        self.assertEqual(self.worker.pending.operation, OPERATION)
        self.assertEqual(self.worker.frame(self.host)["items"], {})
        with self.assertRaisesRegex(party.RuleError, pickup.PENDING):
            await self.worker.claim(self.host, self.bridge, FRIEND, self.request, OTHER_OP)
        with self.assertRaisesRegex(party.RuleError, "operation_id_conflict"):
            await self.worker.claim(self.host, self.bridge, OWNER, pickup.target(EPOCH, OTHER, CLASS), OPERATION)
        self.worker._retry_at = 0
        await self.worker.reconcile(self.host, self.bridge)
        self.assertIsNone(self.worker.pending)
        self.assertEqual(self.worker.frame(self.host)["items"], {SOURCE: CLASS})
        self.assertEqual(self.bridge.command.await_args_list[0], self.bridge.command.await_args_list[1])
        self.assertEqual(self.host.guest_inventory_view_revision, 1)
        self.assertFalse(self.host.native_checkpoint_unsafe)
        self.host.checkpoint_native.assert_not_awaited()

    async def test_refusals_do_not_change_inventory_or_stick_a_checkpoint_fence(self):
        self.bridge.command.side_effect = [LocalCommandNotSubmitted(),
                                           pickup.PickupRefused("native_placed_pickup_source_unavailable"), ITEM]
        for reason in ("bridge_busy", "source_unavailable"):
            with self.assertRaisesRegex(party.RuleError, reason):
                await self.worker.claim(self.host, self.bridge, OWNER, self.request, OPERATION)
            self.assertIsNone(self.worker.pending)
            self.assertEqual(self.worker.frame(self.host)["items"], {})
        result = await self.worker.claim(self.host, self.bridge, "host", self.request, OTHER_OP)
        self.assertNotIn(native_inventory_grant.PICKUP, result)
        self.assertTrue(self.host.pending_host_save)
        self.assertFalse(self.host.native_checkpoint_unsafe)
        self.host.queue_guest_save.assert_not_called()
        self.host.checkpoint_native.assert_not_awaited()

    async def test_unverified_mutation_keeps_pending_until_exact_receipt_or_visit_loss(self):
        self.bridge.command.side_effect = [
            pickup.PickupRefused("mutation_unverified_placed_pickup_retirement"),
            LocalCommandNotSubmitted(),
        ]
        with self.assertRaisesRegex(party.RuleError, pickup.PENDING):
            await self.worker.claim(self.host, self.bridge, OWNER, self.request, OPERATION)
        self.worker._retry_at = 0
        await self.worker.reconcile(self.host, self.bridge)
        self.assertEqual(self.worker.pending.operation, OPERATION)
        self.assertFalse(self.host.native_checkpoint_unsafe)
        self.assertEqual(self.worker.frame(self.host)["items"], {})
        self.host.zone_epoch = NEXT_EPOCH
        await self.worker.reconcile(self.host, self.bridge)
        self.assertIsNone(self.worker.pending)
        self.assertEqual(self.bridge.command.await_count, 2)
        self.host.queue_guest_save.assert_not_called()


class GuestViewTests(unittest.IsolatedAsyncioTestCase):
    async def test_stale_publication_cannot_restore_confirmed_sources(self):
        scope = SESSION, EPOCH, OBSERVATORY, pawn(1)
        prior = "3"
        frame = {"session": SESSION, "epoch": EPOCH, "map": OBSERVATORY, "items": {OTHER: CLASS}}
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[{"status": "retired"}, {"status": "merged"},
                                                                  {"status": "restored"}]))
        client = SimpleNamespace(bridge=bridge, stock_interaction_scope=lambda: scope, last_game={"save_scope": SAVE},
                                 invite={"character_id": OWNER}, gameplay={pickup.FRAME: frame})
        view = pickup.GuestView()
        await view.project(client, frame)
        claim = {"actor": SOURCE, "class_path": CLASS, "map": OBSERVATORY, "epoch": EPOCH, "owner": OWNER}
        self.assertEqual(await view.present_claim(client, scope, claim, inventory=(GUID, CLASS, TEXT, prior)),
                         {"pickup_inventory_result": "merged"})
        await view.project(client, {**frame, "items": {}})
        self.assertFalse(await view.restore(client, scope, SOURCE, CLASS))
        self.assertFalse(await view.restore(client, scope, OTHER, CLASS))
        scope = SESSION, NEXT_EPOCH, OBSERVATORY, pawn(3)
        self.assertTrue(await view.restore(client, scope, SOURCE, CLASS))
        self.assertEqual([entry.args for entry in bridge.command.await_args_list], [
            (pickup.VIEW, SESSION, EPOCH, SAVE, OBSERVATORY, pawn(1), OTHER, CLASS, "retire"),
            (pickup.VIEW, SESSION, EPOCH, SAVE, OBSERVATORY, pawn(1), SOURCE, CLASS, "apply", GUID, TEXT, prior),
            (pickup.VIEW, SESSION, NEXT_EPOCH, SAVE, OBSERVATORY, pawn(3), SOURCE, CLASS, "restore"),
        ])

    async def test_unavailable_source_is_retried_without_blocking_other_confirmed_items(self):
        scope = SESSION, EPOCH, OBSERVATORY, pawn(1)
        frame = {"session": SESSION, "epoch": EPOCH, "map": OBSERVATORY, "items": {SOURCE: CLASS, OTHER: CLASS}}
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[
            pickup.PickupRefused("native_placed_pickup_source_unavailable"), {"status": "retired"}, {"status": "retired"},
        ]))
        client = SimpleNamespace(bridge=bridge, stock_interaction_scope=lambda: scope, last_game={"save_scope": SAVE})
        view = pickup.GuestView()
        await view.project(client, frame)
        self.assertEqual(view.hidden, {OTHER: CLASS})
        await view.project(client, frame)
        self.assertEqual(bridge.command.await_count, 2)
        view.retry_at[SOURCE] = 0
        await view.project(client, frame)
        self.assertEqual(view.hidden, {SOURCE: CLASS, OTHER: CLASS})
        self.assertEqual([call.args[6] for call in bridge.command.await_args_list], [SOURCE, OTHER, SOURCE])

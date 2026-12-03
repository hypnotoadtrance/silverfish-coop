import time
from types import SimpleNamespace
import unittest
from unittest.mock import AsyncMock, Mock, patch

from tools.silverfish import native_sealed_package as sealed, party
from tools.silverfish.local_bridge import LocalCommandReplyUnavailable
from tools.silverfish.travel import BLACK_MARKET


SAVE, SESSION, VISIT = "a" * 32, "b" * 32, "c" * 32
OPERATION, SOURCE, AWARD = "d" * 32, "A" * 32, "B" * 32
HOST = f"Player_FP_C {BLACK_MARKET}.Shop_BlackMarket_01:PersistentLevel.Player_FP_C_1"
GUEST = HOST[:-1] + "2"
CHARACTER = "652d8d3b-183c-48ef-8727-c94a4be53999"
BODY = f"{SOURCE}|-1|1"
ITEM = {"guid": AWARD, "class_path": "/Game/Classes/Items/Item_Bandage.Item_Bandage_C", "text": "(Stock=1)"}


class SealedPackageTests(unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        self.packages = sealed.HostPackages()
        state = party.new_party()
        party.add_player(state, "host")
        party.add_player(state, CHARACTER)
        self.host = SimpleNamespace(resident_native_host=True, transitioning=False, stopping=False,
            native_checkpoint_unsafe=False, control=SimpleNamespace(generation=SESSION, event=Mock()),
            party=state, zone_epoch=VISIT, last_seen=time.monotonic(), roles=lambda: {"host": "host", "guest": CHARACTER},
            last_game={"state": "hosting", "map": BLACK_MARKET, "save_scope": SAVE, "pawns": {"local": {"name": HOST}}},
            checkpoint_native=AsyncMock(), native_pickup=SimpleNamespace(forget_committed_row=Mock()))
        self.receipt = {"status": "used", "step": -7, "wallet": -15, "reputation": -180, "awards": [ITEM]}
        self.bridge = SimpleNamespace(command=AsyncMock(return_value=self.receipt),
            resident_sealed_host_inputs=lambda: [(SAVE, BLACK_MARKET, HOST, 1, BODY)])

    def test_exact_confirmed_input_and_native_receipt(self):
        guest_row = sealed.INPUT + "\t".join((SESSION, VISIT, SAVE, BLACK_MARKET, GUEST, "1", BODY)).encode()
        host_row = sealed.HOST_INPUT + "\t".join((SAVE, BLACK_MARKET, HOST, "1", BODY)).encode()
        self.assertEqual(sealed.parse_input(guest_row).scope, (SESSION, VISIT, SAVE, BLACK_MARKET, GUEST))
        self.assertEqual(sealed.parse_host_input(host_row), (SAVE, BLACK_MARKET, HOST, 1, BODY))
        self.assertIsNone(sealed.parse_input(guest_row[:-1] + b"2"))

        command = (OPERATION, sealed.ACTION, SAVE, BLACK_MARKET, HOST, "host", OPERATION, SOURCE, "-1", "1")
        header = "\t".join((sealed.ACTION + "-reply", "1", command[0], *command[2:], "used"))
        award = "\t".join(ITEM.values())
        proof = f"{header}\nfailure\t-7\t-15\t-180\n{award}\n"
        self.assertEqual(sealed.parse_reply(proof, command), self.receipt)
        for altered in (proof.replace(HOST, GUEST), proof.replace(AWARD, SOURCE), proof + award + "\n",
                        proof.replace("\t-7\t", "\t1\t")):
            with self.assertRaises((ValueError, RuntimeError)):
                sealed.parse_reply(altered, command)

    async def test_host_commit_retries_same_operation_and_publishes_failure_only_once(self):
        self.bridge.command.side_effect = [TimeoutError(), self.receipt]
        await self.packages.poll_host(self.host, self.bridge)
        self.assertTrue(self.packages.pending)
        self.assertNotIn(sealed.QUEST, self.host.party.get("native_quests", {}))
        self.packages.next_try = 0
        await self.packages.poll_host(self.host, self.bridge)
        await self.packages.poll_host(self.host, self.bridge)
        self.assertEqual(self.bridge.command.await_count, 2)
        self.assertEqual(self.bridge.command.await_args_list[0], self.bridge.command.await_args_list[1])
        self.assertEqual(self.host.party["native_quests"][sealed.QUEST]["step"], -7)
        self.assertEqual(self.host.party["economy"]["wallet"], -15)
        self.assertEqual(self.host.party["players"][CHARACTER]["quest_xp"], 1)
        self.assertEqual(self.host.party["players"][CHARACTER][sealed.native_rewards.PENDING], 1)
        self.assertTrue(self.host.pending_host_save)
        self.host.checkpoint_native.assert_not_called()

    async def test_guest_seat_change_during_retention_cannot_open_the_package(self):
        target = f"{SESSION}@{VISIT}@1@{BODY}"
        visit = SimpleNamespace(pawn=GUEST, area=BLACK_MARKET)
        with (patch.object(sealed.native_guest_inventory.HostSnapshots, "visit", side_effect=[visit, None]),
              patch.object(sealed.native_inventory, "retain_guest_save", new_callable=AsyncMock, return_value=True)):
            with self.assertRaisesRegex(party.RuleError, "owner_unavailable"):
                await self.packages.guest(self.host, self.bridge, "guest", CHARACTER, OPERATION, target)
        self.bridge.command.assert_not_awaited()

    async def test_lost_reply_reads_exact_native_receipt_and_settles_once(self):
        self.bridge.local_bridge = object()
        self.bridge.command.side_effect = [LocalCommandReplyUnavailable(), self.receipt]
        scope = SAVE, BLACK_MARKET, HOST
        result = await self.packages._resolve(self.host, self.bridge, scope, CHARACTER, GUEST, OPERATION, BODY)
        self.assertEqual(result, self.receipt)
        apply, recover = self.bridge.command.await_args_list
        self.assertEqual((apply.args[0], recover.args[0]), (sealed.ACTION, sealed.RECOVER))
        self.assertEqual(apply.args[1:], recover.args[1:])
        self.assertEqual(apply.kwargs["command_id"], recover.kwargs["command_id"])
        self.assertEqual(await self.packages._resolve(
            self.host, self.bridge, scope, CHARACTER, GUEST, OPERATION, BODY), self.receipt)
        self.assertEqual(self.bridge.command.await_count, 2)
        self.assertEqual(self.host.party["players"][CHARACTER]["quest_xp"], 1)
        self.host.checkpoint_native.assert_not_awaited()

    async def test_missing_native_receipt_keeps_open_retryable(self):
        self.bridge.local_bridge = object()
        self.bridge.command.side_effect = [
            TimeoutError(), {"status": "guest_missing_contact_package_refused_receipt_unavailable"}, self.receipt,
        ]
        scope = SAVE, BLACK_MARKET, HOST
        with self.assertRaisesRegex(party.RuleError, "native_sealed_package_reply_unavailable"):
            await self.packages._resolve(self.host, self.bridge, scope, CHARACTER, GUEST, OPERATION, BODY)
        self.assertNotIn(sealed.QUEST, self.host.party.get("native_quests", {}))
        self.assertEqual(await self.packages._resolve(
            self.host, self.bridge, scope, CHARACTER, GUEST, OPERATION, BODY), self.receipt)
        self.assertEqual([call.args[0] for call in self.bridge.command.await_args_list],
                         [sealed.ACTION, sealed.RECOVER, sealed.ACTION])

    async def test_intervening_open_keeps_receipt_and_rejects_changed_replay(self):
        scope = SAVE, BLACK_MARKET, HOST
        await self.packages._resolve(self.host, self.bridge, scope, CHARACTER, GUEST, OPERATION, BODY)
        await self.packages._resolve(self.host, self.bridge, scope, "host", HOST, "e" * 32, f"{'C' * 32}|1|0")
        self.assertEqual(await self.packages._resolve(
            self.host, self.bridge, scope, CHARACTER, GUEST, OPERATION, BODY), self.receipt)
        with self.assertRaisesRegex(party.RuleError, "operation_conflict"):
            await self.packages._resolve(self.host, self.bridge, scope, CHARACTER, GUEST, OPERATION, f"{SOURCE}|1|1")
        self.assertEqual(self.bridge.command.await_count, 2)

    async def test_guest_projection_uses_only_committed_source_and_typed_contents(self):
        scope = (SESSION, VISIT, SAVE, BLACK_MARKET, GUEST)
        record = sealed.SealedInput(scope, 1, BODY)
        client = SimpleNamespace(bridge=self.bridge)
        with patch.object(sealed.native_inventory_layout.GuestPersonalActions, "current_scope", return_value=scope):
            await record.project(client, self.receipt)
        self.assertEqual([call.args for call in self.bridge.command.await_args_list], [
            (sealed.native_shop_view.PROJECT_ITEM, SESSION, VISIT, BLACK_MARKET, SAVE, GUEST, "receive",
                AWARD, ITEM["class_path"], "1", "0", ITEM["text"]),
            (sealed.native_shop_view.PROJECT_ITEM, SESSION, VISIT, BLACK_MARKET, SAVE, GUEST, "remove",
                SOURCE, sealed.CLASS, "1", "-1"),
        ])

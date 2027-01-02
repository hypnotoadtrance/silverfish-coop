import asyncio
import json
from pathlib import Path
import random
import string
import time
import unittest
from types import SimpleNamespace
from unittest.mock import AsyncMock, Mock, patch

from tools.silverfish.local_bridge import LocalCommandReplyUnavailable
from tools.silverfish import native_resident_barter as barter
from tools.silverfish import party, runtime, service
from tools.silverfish.travel import OBSERVATORY


SESSION = "1" * 32
VISIT = "2" * 32
OPERATION = "3" * 32
STOCK = "4" * 32
BRIDGE_ID = "5" * 32
CHARACTER = "1da63cfd-4aac-4611-a7a1-505efa858ffc"
OWNER = "npc:5"
PAWN = f"Player_FP_C {OBSERVATORY}.Observitory_P:PersistentLevel.Player_FP_C_1"
CLASS = "/Game/Classes/Items/Item_CopperWire.Item_CopperWire_C"
GIVE, RECEIVE, PORTION = "A" * 32, "B" * 32, "C" * 32
CATALOG_TARGET = "@".join((SESSION, VISIT, OWNER))
EXCHANGE_TARGET = "@".join((CATALOG_TARGET, STOCK, f"{GIVE}:1", f"{RECEIVE}:2", "15"))


def reply(action, *rows):
    verb = "catalog" if action == barter.CATALOG else "exchange"
    fields = (BRIDGE_ID, action, OBSERVATORY, PAWN, CHARACTER, OWNER)
    if action == barter.EXCHANGE:
        fields += (OPERATION, STOCK, f"{GIVE}:1", f"{RECEIVE}:2", "15")
    header = "\t".join((barter.REPLY, "1", BRIDGE_ID, verb, OBSERVATORY, PAWN, CHARACTER, OWNER, "accepted", "-"))
    return "\n".join((header, *("\t".join(row) for row in rows), "")), fields


def catalog_reply():
    return reply(
        barter.CATALOG,
        ("catalog", STOCK, "100", "1", "-35", "1.25", "1", "1"),
        ("item", RECEIVE, CLASS, "4", "0.75", "12", "0", "15.125", "(StockItem=Wire)"),
        ("pref", CLASS, "0.9"),
    )


def exchange_reply():
    return reply(
        barter.EXCHANGE,
        ("exchange", OPERATION, STOCK, "100", "85", "2"),
        ("moved", "give", GIVE, GIVE, CLASS, "1", "1", "0", "-"),
        ("moved", "receive", RECEIVE, PORTION, CLASS, "2", "4", "4", "(StockItem=WirePortion)"),
    )


class ReceiptTests(unittest.TestCase):
    def test_catalog_uses_exact_identity_and_typed_stock_row(self):
        raw, fields = catalog_reply()
        result = barter.parse_reply(raw, fields)
        self.assertEqual((result["owner"], result["stock_id"], result["cash"], result["preferences"]),
                         (OWNER, STOCK, 100, {CLASS: 0.9}))
        self.assertEqual(result["stock"][0]["text"], "(StockItem=Wire)")
        with self.assertRaises(barter.BarterReplyError):
            barter.parse_reply(raw.replace(OWNER, "npc:6"), fields)
        with self.assertRaises(barter.BarterReplyError):
            barter.parse_reply(raw.replace("(StockItem=Wire)", "(bad\rrow)"), fields)

    def test_catalog_in_mounted_map_allows_a_streamed_trader_and_rejects_a_stale_pawn(self):
        area = "/ShelterPack/Maps/ServiceRoom"
        pawn = f"Player_FP_C {area}.ServiceRoom:PersistentLevel.Player_FP_C_42"
        owner = "/ShelterPack/Maps/MarketWing.MarketWing:PersistentLevel.NPC_Trader_C_1"
        raw, fields = catalog_reply()
        raw = raw.replace(OWNER, owner).replace(PAWN, pawn).replace(OBSERVATORY, area)
        fields = (*fields[:2], area, pawn, CHARACTER, owner)
        proof = barter.parse_reply(raw, fields)
        self.assertEqual((proof["map"], proof["pawn"], proof["owner"]), (area, pawn, owner))
        stale = pawn.replace(".ServiceRoom:", ".OtherRoom:")
        with self.assertRaises(barter.BarterReplyError):
            barter.parse_reply(raw.replace(pawn, stale), (*fields[:3], stale, *fields[4:]))

    def test_exchange_requires_exact_minted_identity_and_remaining_stack(self):
        raw, fields = exchange_reply()
        result = barter.parse_reply(raw, fields)
        self.assertEqual(result["cash"], 85)
        self.assertIsNone(result["transfers"][0]["guest_row"])
        self.assertEqual(result["transfers"][1]["guest_row"]["guid"], PORTION)
        with self.assertRaises(barter.BarterReplyError):
            barter.parse_reply(raw.replace(PORTION, RECEIVE), fields)
        with self.assertRaises(barter.BarterReplyError):
            barter.parse_reply(raw.replace("\t2\t4\t4\t", "\t3\t4\t4\t"), fields)
        with self.assertRaises(barter.BarterReplyError):
            barter.parse_reply(raw.replace("\t100\t85\t", "\t100\t86\t"), fields)

    def test_recovery_receipt_checks_the_current_wallet_separately(self):
        raw, fields = exchange_reply()
        recovery = (*fields, "recover")
        result = barter.parse_reply(raw + "wallet\t92\n", recovery)
        self.assertEqual((result["cash_before"], result["cash"], result["cash_current"]), (100, 85, 92))
        for tail in ("", "wallet\t092\n", "cash\t92\n"):
            with self.assertRaises(barter.BarterReplyError):
                barter.parse_reply(raw + tail, recovery)

    def test_large_catalog_fits_regular_action_frames_and_verifies_each_chunk(self):
        rng = random.Random(27)
        proof = {"owner": OWNER, "status": "accepted", "typed": "".join(rng.choices(string.printable[:94], k=90_000))}
        response = barter._Response.build(proof)
        frames = [response.frame(OPERATION, OWNER, i) for i in range(len(response.chunks))]
        self.assertGreater(len(frames), 1)
        self.assertTrue(all(len(json.dumps({"result": frame}).encode()) < 32 * 1024 for frame in frames))
        self.assertEqual(barter.decode_response(frames, OPERATION, OWNER), proof)
        with self.assertRaises(barter.BarterReplyError):
            barter.decode_response(frames[::-1], OPERATION, OWNER)
        with self.assertRaises(barter.BarterReplyError):
            barter.decode_response(frames, "6" * 32, OWNER)


class HostBarterTests(unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        self.host = SimpleNamespace(
            native_recipients=lambda: {CHARACTER: {"connected": True, "pawn": PAWN}},
            authenticated_guest=lambda payload: ("guest", CHARACTER) if payload == "guest" else None,
            last_game={"map": OBSERVATORY, "state": "hosting"},
            last_seen=time.monotonic(),
            control=Mock(generation=SESSION),
            zone_epoch=VISIT,
            party=party.new_party(),
            native_pickup=Mock(),
            resident_native_host=True,
            transitioning=False,
            stopping=False,
            native_checkpoint_unsafe=False,
            checkpoint_native=AsyncMock(),
        )
        self.host.party["players"][CHARACTER] = {"downed": False, "native_inventory": {GIVE: {"stock": 1}}}
        self.bridge = SimpleNamespace(command=AsyncMock(), local_bridge=True)
        self.adapter = barter.HostBarter()

    async def perform(self, action=barter.EXCHANGE, target=EXCHANGE_TARGET, operation=OPERATION):
        return await self.adapter.perform(self.host, self.bridge, "guest", CHARACTER, action, target, operation)

    async def test_resident_bridge_accepts_catalog_and_exchange_with_a_window_sequence(self):
        bridge = runtime.Bridge(Path("unused"), None)
        for make_reply in (catalog_reply, exchange_reply):
            raw, fields = make_reply()
            with self.subTest(action=fields[1]):
                command = AsyncMock(return_value=raw)
                bridge.local_bridge = SimpleNamespace(command=command)
                result = await bridge.command(*fields[1:], "19", command_id=BRIDGE_ID, timeout=1, update_status=False)
                self.assertEqual(result, barter.parse_reply(raw, fields))
                self.assertEqual(command.await_args.args[0].decode(), "\t".join((*fields, "19")) + "\n")
                for malformed in ("0", "019", "9007199254740992", "invalid"):
                    with self.assertRaises(barter.BarterReplyError):
                        barter.parse_reply(raw, (*fields, malformed))

    async def test_exchange_recovers_after_lost_native_reply_and_preserves_worker_receipt(self):
        report = barter.parse_reply(*exchange_reply())
        self.bridge.command.side_effect = [LocalCommandReplyUnavailable("lost barter reply"),
                                           {**report, "cash_current": 85}]
        with patch.object(barter.native_inventory, "retain_guest_save", AsyncMock(return_value=True)) as retain:
            output = await self.perform()
            self.assertEqual(await self.perform(), output)
            with self.assertRaisesRegex(party.RuleError, "operation_id_conflict"):
                await self.perform(target=EXCHANGE_TARGET[:-2] + "16")
        retain.assert_awaited_once_with(self.host, self.bridge, CHARACTER, PAWN)
        self.host.checkpoint_native.assert_not_awaited()
        self.assertEqual(self.bridge.command.await_count, 2)
        self.assertEqual(self.bridge.command.await_args_list[1].args,
                         (*self.bridge.command.await_args_list[0].args, "recover"))
        self.assertEqual(barter.decode_response([output], OPERATION, OWNER), {**report, "session": SESSION, "visit": VISIT})
        self.assertEqual(self.host.party["economy"]["wallet"], 85)
        self.assertNotIn(GIVE, self.host.party["players"][CHARACTER]["native_inventory"])
        self.assertFalse(self.host.stopping)

    async def test_uncertain_exchange_holds_saves_until_read_only_recovery_after_guest_disconnect(self):
        report = barter.parse_reply(*exchange_reply())
        self.bridge.command.side_effect = [asyncio.TimeoutError(), asyncio.TimeoutError(),
                                           {**report, "cash_current": 92}]
        self.host.resident_barter = self.adapter
        with patch.object(barter.native_inventory, "retain_guest_save", AsyncMock(return_value=True)):
            for operation in (OPERATION, OPERATION, "9" * 32):
                with self.assertRaisesRegex(party.RuleError, barter.PENDING):
                    await self.perform(operation=operation)
            with self.assertRaisesRegex(party.RuleError, barter.PENDING):
                await service.Host.checkpoint_native(self.host, self.bridge)
            recipients = self.host.native_recipients
            self.host.native_recipients = lambda: {}
            self.adapter.pending.next_retry = 0.0
            await self.adapter.reconcile(self.host, self.bridge)
            self.assertIsNone(self.adapter.pending)
            self.assertEqual(self.host.party["economy"]["wallet"], 92)
            self.host.native_recipients = recipients
            output = await self.perform()
        self.assertEqual(self.bridge.command.await_count, 3)
        initial, first_recovery, second_recovery = self.bridge.command.await_args_list
        self.assertEqual(first_recovery.args, (*initial.args, "recover"))
        self.assertEqual(second_recovery.args, first_recovery.args)
        self.assertEqual(barter.decode_response([output], OPERATION, OWNER), {**report, "session": SESSION, "visit": VISIT})
        self.assertFalse(self.host.stopping)
        self.host.checkpoint_native.assert_not_awaited()

    async def test_recovery_of_a_missing_receipt_returns_the_same_refusal_on_replay(self):
        report = barter.parse_reply(*exchange_reply())
        self.bridge.command.side_effect = [asyncio.TimeoutError(),
                                           {**report, "status": "error", "reason": "barter_refused_receipt_unavailable"}]
        with patch.object(barter.native_inventory, "retain_guest_save", AsyncMock(return_value=True)):
            for _ in range(2):
                with self.assertRaisesRegex(party.RuleError, "barter_refused_receipt_unavailable"):
                    await self.perform()
        self.assertIsNone(self.adapter.pending)
        self.assertIn(GIVE, self.host.party["players"][CHARACTER]["native_inventory"])
        self.assertEqual(self.bridge.command.await_count, 2)

    async def test_racing_retries_keep_the_original_refusal_after_the_trader_is_free(self):
        report = barter.parse_reply(*exchange_reply())
        reason = "barter_refused_host_is_trading"
        self.bridge.command.side_effect = [{**report, "status": "error", "reason": reason}, report]
        with patch.object(barter.native_inventory, "retain_guest_save", AsyncMock(return_value=True)) as retain:
            replies = await asyncio.gather(self.perform(), self.perform(), return_exceptions=True)
            self.assertEqual([str(error) for error in replies], [reason, reason])
            with self.assertRaisesRegex(party.RuleError, "operation_id_conflict"):
                await self.perform(target=EXCHANGE_TARGET[:-2] + "16")
        self.assertIn(GIVE, self.host.party["players"][CHARACTER]["native_inventory"])
        self.assertEqual(self.host.party["economy"]["wallet"], 0)
        self.bridge.command.assert_awaited_once()
        retain.assert_awaited_once()

    async def test_full_barter_history_refuses_new_operations_without_evicting_the_receipt(self):
        self.bridge.command.return_value = barter.parse_reply(*exchange_reply())
        with patch.object(barter, "_MAX_OPERATIONS", 1), patch.object(
                barter.native_inventory, "retain_guest_save", AsyncMock(return_value=True)):
            first = await self.perform()
            with self.assertRaisesRegex(party.RuleError, "barter_refused_operation_capacity"):
                await self.perform(operation="8" * 32)
            self.assertEqual(await self.perform(), first)
        self.bridge.command.assert_awaited_once()

    async def test_exchange_checks_host_save_after_retaining_guest_and_before_receipt_recovery(self):
        original, replacement = "7" * 32, "8" * 32
        self.host.last_game["save_scope"] = original
        report = barter.parse_reply(*exchange_reply())
        self.bridge.command.side_effect = [TimeoutError(), TimeoutError(), {**report, "cash_current": 91}]

        async def replace_save(*args):
            self.host.last_game["save_scope"] = replacement
            return True

        with patch.object(barter.native_inventory, "retain_guest_save", side_effect=replace_save):
            with self.assertRaisesRegex(party.RuleError, "guest_scope_changed"):
                await self.perform()
        self.bridge.command.assert_not_awaited()
        self.host.last_game["save_scope"] = original
        with patch.object(barter.native_inventory, "retain_guest_save", AsyncMock(return_value=True)):
            with self.assertRaisesRegex(party.RuleError, barter.PENDING):
                await self.perform()
        self.adapter.pending.next_retry = 0
        self.host.last_game["save_scope"] = replacement
        await self.adapter.reconcile(self.host, self.bridge)
        self.assertEqual(self.bridge.command.await_count, 2)
        self.assertIn(GIVE, self.host.party["players"][CHARACTER]["native_inventory"])
        self.host.last_game["save_scope"] = original
        await self.adapter.reconcile(self.host, self.bridge)
        self.assertEqual(self.host.party["economy"]["wallet"], 91)
        self.host.last_game["save_scope"] = replacement
        with self.assertRaisesRegex(party.RuleError, "operation_id_conflict"):
            await self.perform()

    async def test_concurrent_guests_contesting_the_same_portion_have_independent_receipts(self):
        other = "f" * 32
        other_pawn = PAWN + "2"
        members = {CHARACTER: PAWN, other: other_pawn}
        self.host.native_recipients = lambda: {
            character: {"connected": True, "pawn": pawn} for character, pawn in members.items()}
        self.host.authenticated_guest = lambda guest: (guest, CHARACTER if guest == "guest" else other)
        self.host.party["players"][other] = {"downed": False, "native_inventory": {GIVE: {"stock": 1}}}
        report = barter.parse_reply(*exchange_reply())
        claimed = False

        async def command(action, area, pawn, character, *args, **kwargs):
            nonlocal claimed
            await asyncio.sleep(0)
            if claimed:
                return dict(report, pawn=pawn, character=character, status="error", reason="barter_refused_stock_selection")
            claimed = True
            return dict(report, pawn=pawn, character=character)

        self.bridge.command.side_effect = command
        with patch.object(barter.native_inventory, "retain_guest_save", AsyncMock(return_value=True)):
            for _ in range(2):
                winner, loser = await asyncio.gather(
                    self.perform(),
                    self.adapter.perform(self.host, self.bridge, "other", other, barter.EXCHANGE, EXCHANGE_TARGET, OPERATION),
                    return_exceptions=True)
                self.assertEqual(barter.decode_response([winner], OPERATION, OWNER)["transfers"][1]["guid"], PORTION)
                self.assertEqual(str(loser), "barter_refused_stock_selection")
        self.assertEqual(self.bridge.command.await_count, 2)
        self.assertEqual(self.host.party["economy"]["wallet"], 85)
        self.assertNotIn(GIVE, self.host.party["players"][CHARACTER]["native_inventory"])
        self.assertIn(GIVE, self.host.party["players"][other]["native_inventory"])

    async def test_other_guests_cannot_evict_the_last_exchange_awaiting_reconnect(self):
        other = "f" * 32
        members = self.host.native_recipients()
        self.host.native_recipients = lambda: members
        self.host.authenticated_guest = lambda guest: (guest, CHARACTER if guest == "guest" else other)
        self.host.party["players"][other] = {"downed": False}
        original = barter.parse_reply(*exchange_reply())
        other_pawn = PAWN + "2"
        operations = ["6" * 32, "7" * 32]
        self.bridge.command.side_effect = [original, *(dict(original, character=other, pawn=other_pawn, operation_id=op)
                                                       for op in operations)]
        with patch.object(barter, "_MAX_RECEIPTS", 2), patch.object(
                barter.native_inventory, "retain_guest_save", AsyncMock(return_value=True)):
            first = await self.perform()
            disconnected = members.pop(CHARACTER)
            members[other] = {"connected": True, "pawn": other_pawn}
            for operation in operations:
                await self.adapter.perform(self.host, self.bridge, "other", other, barter.EXCHANGE, EXCHANGE_TARGET, operation)
            members[CHARACTER] = disconnected
            self.assertEqual(await self.perform(), first)
            self.assertEqual(len(self.adapter.receipts), 2)
            self.assertIn((other, operations[-1]), self.adapter.receipts)
            self.assertEqual(self.bridge.command.await_count, 3)

    async def test_downed_guest_can_recover_only_their_settled_barter(self):
        report = barter.parse_reply(*exchange_reply())
        self.bridge.command.return_value = report
        retain = AsyncMock(return_value=True)
        with patch.object(barter.native_inventory, "retain_guest_save", retain), patch.object(barter, "CHUNK_BYTES", 100):
            first = await self.perform()
            self.assertGreater(first[barter.RESULT]["count"], 1)
            self.host.party["players"][CHARACTER]["downed"] = True

            # The original confirmation may have applied while the reply was
            # in flight. The same pawn can recover every page of that receipt.
            self.assertEqual(await self.perform(), first)
            frames = [first]
            for index in range(1, first[barter.RESULT]["count"]):
                frames.append(await self.perform(target=f"{CATALOG_TARGET}@chunk:{index}"))
            self.assertEqual(barter.decode_response(frames, OPERATION, OWNER),
                             {**report, "session": SESSION, "visit": VISIT})

            with self.assertRaisesRegex(party.RuleError, "operation_id_conflict"):
                await self.perform(target=EXCHANGE_TARGET[:-2] + "16")
            with self.assertRaisesRegex(party.RuleError, "native_resident_barter_owner_unavailable"):
                await self.perform(operation="9" * 32)
            with self.assertRaisesRegex(party.RuleError, "native_resident_barter_owner_unavailable"):
                await self.perform(barter.CATALOG, CATALOG_TARGET)
            self.host.zone_epoch = "9" * 32
            with self.assertRaisesRegex(party.RuleError, "native_resident_barter_owner_unavailable"):
                await self.perform()
            self.host.zone_epoch = VISIT
            self.host.native_recipients = lambda: {CHARACTER: {"connected": True, "pawn": PAWN + "_replacement"}}
            with self.assertRaisesRegex(party.RuleError, "operation_id_conflict"):
                await self.perform()
            with self.assertRaisesRegex(party.RuleError, "native_resident_barter_chunk_unavailable"):
                await self.perform(target=f"{CATALOG_TARGET}@chunk:1")

        retain.assert_awaited_once()
        self.bridge.command.assert_awaited_once()
        self.host.checkpoint_native.assert_not_awaited()
        self.assertEqual(self.host.party["economy"]["wallet"], 85)

    async def test_catalog_skips_an_unchanged_version_and_checks_owner_scope(self):
        self.bridge.command.return_value = barter.parse_reply(*catalog_reply())
        first = await self.perform(barter.CATALOG, CATALOG_TARGET)
        current = first[barter.STOCK_VERSION]
        same = await self.perform(barter.CATALOG, f"{CATALOG_TARGET}@{current}", "6" * 32)
        self.assertEqual(same, {barter.STOCK_VERSION: current})
        with self.assertRaisesRegex(party.RuleError, "invalid_trader"):
            await self.perform(barter.CATALOG, CATALOG_TARGET.replace(OWNER, STOCK), "7" * 32)
        self.assertEqual(self.bridge.command.await_count, 2)
        self.host.checkpoint_native.assert_not_awaited()

    async def test_catalog_chunks_use_one_game_thread_read(self):
        rng = random.Random(15)
        proof = barter.parse_reply(*catalog_reply())
        template = proof["stock"][0]
        proof["stock"] = [{**template, "guid": f"{index:032X}",
                           "text": "(" + "".join(rng.choices(string.ascii_letters, k=7_980)) + ")"}
                          for index in range(1, 12)]
        self.bridge.command.return_value = proof
        first = await self.perform(barter.CATALOG, CATALOG_TARGET)
        self.assertGreater(first[barter.RESULT]["count"], 1)

        async def gameplay_action(action, operation, target):
            return await self.perform(action, target, operation)

        client = SimpleNamespace(gameplay_action=gameplay_action)
        result = await barter.read_response(client, barter.CATALOG, CATALOG_TARGET, OPERATION, first)
        self.assertEqual(result[barter.RESULT], {**proof, "session": SESSION, "visit": VISIT})
        self.assertEqual(self.bridge.command.await_count, 1)

    async def test_cached_chunks_bypass_full_host_queue(self):
        host = service.Host.__new__(service.Host)
        host.__dict__.update(vars(self.host))
        host.last_game[service.NATIVE_RESIDENT_HOST_STATUS] = True
        host.native_shop_view = True
        host.resident_barter = self.adapter
        host.guest_lease_ids = lambda: {CHARACTER: "lease"}
        host.guest_leave_pending = Mock(return_value=False)
        host.native_requests = service.NativeRequestQueue(host.native_request_peers)
        loop = asyncio.get_running_loop()
        queued = [service.NativeGuestRequest("guest", {"action": "native-pickup"}, loop.create_future(),
                  ("guest", CHARACTER), "lease", host.native_request_visit(), None)
                  for _ in range(service._NATIVE_REQUEST_CAPACITY)]
        for entry in queued:
            host.native_requests.put_nowait(entry)
            self.addCleanup(entry.response.cancel)

        async def request(payload):
            answer = host.guest_request("guest", {**payload, "zone_epoch": VISIT})
            return await answer if asyncio.iscoroutine(answer) else answer

        async def gameplay_action(action, operation, target):
            answer = await request({"action": action, "operation_id": operation, "target": target})
            self.assertTrue(answer.get("ok"), answer.get("error"))
            return answer

        client = SimpleNamespace(gameplay_action=gameplay_action)
        rng = random.Random(15)
        for action, target, make_reply, rows in (
                (barter.CATALOG, CATALOG_TARGET, catalog_reply, "stock"),
                (barter.EXCHANGE, EXCHANGE_TARGET, exchange_reply, "transfers")):
            with self.subTest(action=action):
                proof = barter.parse_reply(*make_reply())
                template = proof[rows][0]
                proof[rows] = [{**template, "guid": f"{index:032X}",
                                "text": "(" + "".join(rng.choices(string.ascii_letters, k=7_980)) + ")"}
                               for index in range(1, 6)]
                self.bridge.command.return_value = proof
                with patch.object(barter.native_inventory, "retain_guest_save", AsyncMock(return_value=True)):
                    first = await self.adapter.perform(host, self.bridge, "guest", CHARACTER, action, target, OPERATION)
                self.assertGreater(first[barter.RESULT]["count"], 1)

                async with self.adapter.lock:
                    result = await barter.read_response(client, action, target, OPERATION, first)
                self.assertEqual(result[barter.RESULT], {**proof, "session": SESSION, "visit": VISIT})

        self.assertEqual(self.bridge.command.await_count, 2)
        chunk = {"action": barter.CATALOG, "operation_id": OPERATION,
                 "target": f"{CATALOG_TARGET}@chunk:1"}
        self.assertEqual((await request({**chunk, "target": f"{CATALOG_TARGET}@chunk:99"}))["error"],
                         "native_resident_barter_chunk_unavailable")
        self.assertEqual((await request({**chunk, "target": f"{CATALOG_TARGET[:-1]}6@chunk:1"}))["error"],
                         "native_resident_barter_chunk_unavailable")
        token = service.link.host_action_current.set(lambda: False)
        try:
            self.assertEqual((await request(chunk))["error"], "guest_not_active")
        finally:
            service.link.host_action_current.reset(token)
        host.transitioning = True
        self.assertEqual((await request(chunk))["error"], "native_resident_barter_owner_unavailable")
        self.assertEqual(await request({**chunk, "target": CATALOG_TARGET}),
                         {"ok": False, "error": "native_actions_busy"})
        self.assertEqual([host.native_requests.get_nowait() for _ in queued], queued)


if __name__ == "__main__":
    unittest.main()

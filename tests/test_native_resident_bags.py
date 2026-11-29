import base64
from types import SimpleNamespace
import unittest
from unittest.mock import AsyncMock, Mock
import uuid

from tools.silverfish import native_resident_bags as bags, party


SESSION, VISIT, SCOPE, BAG, OPERATION = (digit * 32 for digit in "12345")
OWNER = "fedcba98-7654-3210-9876-543210fedcba"
AREA = "/Game/Classes/Maps/Maps_OverWorld/Observitory_P"
HOST = f"Player_FP_C {AREA}.Observitory_P:PersistentLevel.Player_FP_C_8"
GUEST = HOST[:-1] + "9"
ITEM = "/Game/Classes/Items/Item_Book_FreshEpoc01.Item_Book_FreshEpoc01_C"
ROWS = [f"{digit * 32}\t{ITEM}\t(Ammo_6=0,GUID=(A=123))" for digit in "AB"]


class ResidentBagTests(unittest.IsolatedAsyncioTestCase):
    def host(self):
        return SimpleNamespace(
            last_game={"state": "hosting", "map": AREA, "save_scope": SCOPE, "pawns": {"local": {"name": HOST}}},
            zone_epoch=VISIT, control=Mock(generation=SESSION), transitioning=False, stopping=False,
            native_checkpoint_unsafe=False,
            native_recipients=lambda: {OWNER: {"connected": True, "pawn": GUEST}},
            authoritative_pawns=lambda roles: {OWNER: {"map": AREA, "location": [10, 20, 30]}},
            roles=lambda: {"host": "host", "guest": OWNER},
            party={"players": {OWNER: {"downed": False}}, "receipts": {}, "wipe": None, "pending_spawns": {},
                   bags.LEDGER: {BAG: {"owner_id": OWNER, "position": {"map": AREA, "location": [10, 20, 30]},
                                     "count": 2, "escrow": {"slot": f"SFCoop_{BAG}", "map": AREA, "pending": True},
                                     "claimed": False}}},
            queue_guest_save=Mock(), pending_guest_saves={}, checkpoint_native=AsyncMock(),
        )

    async def test_pending_bag_claim_is_retried_with_one_exact_owner_receipt(self):
        host, worker = self.host(), bags.HostBags()
        bridge = SimpleNamespace(local_bridge=True, command=AsyncMock(side_effect=(TimeoutError(), {}, {"rows": ROWS})))
        self.assertTrue(host.party[bags.LEDGER][BAG]["escrow"]["pending"])
        with self.assertRaisesRegex(party.RuleError, bags.PENDING):
            await worker.recover(host, bridge, OWNER, BAG, OPERATION)
        self.assertFalse(host.party[bags.LEDGER][BAG]["claimed"])
        with self.assertRaisesRegex(party.RuleError, bags.PENDING):
            await worker.recover(host, bridge, OWNER, BAG, "6" * 32)
        claim = await worker.recover(host, bridge, OWNER, BAG, OPERATION)
        self.assertEqual(claim, {"native_bag": BAG, "count": 2})
        self.assertEqual(await worker.recover(host, bridge, OWNER, BAG, OPERATION), claim)
        self.assertTrue(host.party[bags.LEDGER][BAG]["claimed"])
        host.queue_guest_save.assert_called_once_with(OWNER, GUEST)
        host.checkpoint_native.assert_not_awaited()

        with self.assertRaisesRegex(party.RuleError, "receipt_unavailable"):
            await worker.page(host, bridge, "host", f"{OPERATION}@0")
        reply = await worker.page(host, bridge, OWNER, f"{OPERATION}@0")
        self.assertEqual(reply["native_bag_page"][:4], [BAG, OPERATION, 0, 2])
        self.assertEqual(base64.b64decode(reply["native_bag_page"][4]).decode().splitlines(), ROWS)
        bridge.command.assert_awaited_with(bags.READ, SESSION, VISIT, AREA, SCOPE, GUEST, OWNER, BAG,
                                          f"SFCoop_{BAG}", OPERATION, "2", "0", timeout=2, update_status=False)

    async def test_timed_out_claim_can_settle_for_a_disconnected_guest_during_wipe(self):
        host, worker = self.host(), bags.HostBags()
        bridge = SimpleNamespace(local_bridge=True, command=AsyncMock(side_effect=(TimeoutError(), {})))
        with self.assertRaisesRegex(party.RuleError, bags.PENDING):
            await worker.recover(host, bridge, OWNER, BAG, OPERATION)

        host.native_recipients = dict
        host.party["wipe"] = True
        retained = (GUEST, {"map": AREA, "location": [10, 20, 30]})
        host.queue_resident_guest_departure = Mock(
            side_effect=lambda owner, pawn: host.pending_guest_saves.setdefault(owner, retained))
        await worker.reconcile(host, bridge)

        bridge.command.assert_awaited_with(bags.RECEIPT, SESSION, VISIT, AREA, SCOPE, HOST, OWNER, BAG,
                                          f"SFCoop_{BAG}", OPERATION, "2", timeout=1, update_status=False)
        self.assertFalse(worker.pending)
        self.assertTrue(host.party[bags.LEDGER][BAG]["claimed"])
        self.assertEqual(host.pending_guest_saves[OWNER], retained)
        host.queue_guest_save.assert_not_called()
        host.queue_resident_guest_departure.assert_called_once_with(OWNER, GUEST)
        host.checkpoint_native.assert_not_awaited()

    async def test_only_native_absence_can_clear_an_uncertain_claim(self):
        host, worker = self.host(), bags.HostBags()
        scope_error = bags.BagRefused("native_bag_scope_unavailable")
        bridge = SimpleNamespace(local_bridge=True, command=AsyncMock(
            side_effect=(TimeoutError(), scope_error, scope_error, bags.BagRefused(bags.ABSENT))))
        for _ in range(2):
            with self.assertRaisesRegex(party.RuleError, bags.PENDING):
                await worker.recover(host, bridge, OWNER, BAG, OPERATION)
        host.native_recipients = dict
        with self.assertRaisesRegex(bags.BagRefused, "scope_unavailable"):
            await worker.reconcile(host, bridge)
        self.assertIn(BAG, worker.pending)
        await worker.reconcile(host, bridge)
        self.assertFalse(worker.pending)
        self.assertFalse(host.party[bags.LEDGER][BAG]["claimed"])
        host.queue_guest_save.assert_not_called()
        host.checkpoint_native.assert_not_awaited()

    async def test_guest_collects_all_pages_before_the_atomic_local_apply(self):
        control = Mock()
        client = SimpleNamespace(last_game={"save_scope": SCOPE},
                                 stock_interaction_scope=lambda: (SESSION, VISIT, AREA, GUEST),
                                 invite={"character_id": OWNER}, control=control)
        replies = [{"native_bag": BAG, "count": 2}]
        for index, line in enumerate(ROWS):
            encoded = base64.b64encode((line + "\n").encode()).decode()
            replies.append({"native_bag_page": [BAG, OPERATION, index, 1, encoded]})
        client.gameplay_action = AsyncMock(side_effect=replies)
        client.bridge = SimpleNamespace(input_namespace=uuid.NAMESPACE_OID, command=AsyncMock())
        await bags.GuestBags().retrieve(client, bags.guest_seat(client), BAG, OPERATION)
        client.bridge.command.assert_awaited_once_with(
            bags.APPLY, SESSION, VISIT, AREA, SCOPE, GUEST, OWNER, BAG, OPERATION, "2",
            catalog_body=("\n".join(ROWS) + "\n").encode(), timeout=4, update_status=False)
        control.event.assert_called_once_with("native_resident_bag_inventory_applied", bag=BAG, count=2)

    def test_exact_read_reply_matches_visit_and_item_rows(self):
        request = ("a" * 32, bags.READ, SESSION, VISIT, AREA, SCOPE, GUEST, OWNER,
                   BAG, f"SFCoop_{BAG}", OPERATION, "2", "0")
        header = ("native-resident-bag-reply", "1", request[0], bags.READ, AREA, VISIT, GUEST, "accepted", "-")
        reply = "\n".join(("\t".join(header), *ROWS)) + "\n"
        self.assertEqual(bags.parse_reply(reply, request), {"rows": ROWS})
        with self.assertRaisesRegex(RuntimeError, "this visit"):
            bags.parse_reply(reply.replace(GUEST, HOST), request)

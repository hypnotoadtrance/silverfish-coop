import time
from types import SimpleNamespace
import unittest
from unittest.mock import AsyncMock, Mock, patch

from tools.silverfish import native_package_handoff_journal as journal, party
from tools.silverfish.native_computer_board import MISSING_CONTACT
from tools.silverfish.native_host_dig_live import CUSTODY
from tools.silverfish.travel import BLACK_MARKET


HOST = f"Player_FP_C {BLACK_MARKET}.Shop_BlackMarket_01:PersistentLevel.Player_FP_C_1"
FIRST = "11aa22bb-33cc-44dd-88ee-9900aabbccdd"
SECOND = "22bb33cc-44dd-55ee-88ff-0011aabbccdd"
GUID = "A" * 32


class PackageJournalTests(unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        self.journal = journal.Journal()
        self.members = {FIRST: {"alias": "guest", "pawn": "guest pawn", "connected": True},
                        SECOND: {"alias": "guest2", "pawn": "second pawn", "connected": True}}
        squad = party.new_party()
        for character in ("host", FIRST, SECOND):
            party.add_player(squad, character)
        squad[CUSTODY] = {"state": "owned", "package_guid": GUID}
        squad["native_quests"] = {MISSING_CONTACT.quest_id: {"step": 1}}
        self.game = dict(mode="host", state="hosting", map=BLACK_MARKET, pawns={
            "local": {"name": HOST, "location": [0, 0, 0]},
            "guest": {"name": "guest pawn", "location": [10, 0, 0]},
            "guest2": {"name": "second pawn", "location": [20, 0, 0]},
        })
        self.host = SimpleNamespace(last_game=self.game, last_seen=time.monotonic(), stopping=False,
                                    transitioning=False, native_checkpoint_unsafe=False, party=squad,
                                    zone_epoch="a" * 32, control=SimpleNamespace(generation="b" * 32, event=Mock()),
                                    store=SimpleNamespace(character_names=lambda ids: dict.fromkeys(ids, "Courier")),
                                    roles=lambda: {"host": "host", "guest": FIRST, "guest2": SECOND},
                                    native_recipients=lambda: self.members)
        self.view("idle")
        self.bridge = SimpleNamespace(command=AsyncMock(return_value=self.game))

    def view(self, state, token="-", recipient=None):
        self.game.pop(journal.JOURNAL, None)
        self.game.pop(journal.INTENT, None)
        journal.parse([journal.JOURNAL_ROW, BLACK_MARKET, HOST, state, token], self.game)
        if recipient is not None:
            journal.parse([journal.INTENT_ROW, BLACK_MARKET, HOST, token, recipient], self.game)

    async def test_rebound_recipient_cannot_retarget_the_other_guest(self):
        await self.journal.poll(self.host, self.bridge)
        token = self.journal.offer.token
        self.bridge.command.assert_awaited_once_with("native-package-handoff-offer", token, GUID,
                                                     FIRST, "Courier (Guest 1)", SECOND, "Courier (Guest 2)", timeout=3)
        self.view("submitting", token, FIRST)
        self.members[FIRST]["pawn"] = "replacement pawn"
        self.game["pawns"]["guest"]["name"] = "replacement pawn"
        with patch.object(journal.dig, "handoff", new_callable=AsyncMock) as transfer:
            await self.journal.poll(self.host, self.bridge)
            transfer.assert_not_awaited()
        self.bridge.command.assert_awaited_with("native-package-handoff-result", token, "refused", timeout=3)

    async def test_retries_delivery_without_transferring_twice(self):
        await self.journal.poll(self.host, self.bridge)
        token = self.journal.offer.token
        self.view("submitting", token, SECOND)
        self.bridge.command.side_effect = [TimeoutError, self.game]
        with patch.object(journal.dig, "handoff", new_callable=AsyncMock) as transfer:
            await self.journal.poll(self.host, self.bridge)
            await self.journal.poll(self.host, self.bridge)
            transfer.assert_awaited_once_with(self.host, self.bridge, SECOND, journal_intent=self.game[journal.INTENT])
        self.bridge.command.assert_awaited_with("native-package-handoff-result", token, "transferred", timeout=3)

    async def test_reopened_journal_requires_a_fresh_offer(self):
        await self.journal.poll(self.host, self.bridge)
        previous = self.journal.offer.token
        self.view("idle")
        await self.journal.poll(self.host, self.bridge)
        self.assertNotEqual(previous, self.journal.offer.token)
        with self.assertRaises(ValueError):
            journal.parse([journal.INTENT_ROW, BLACK_MARKET, HOST, previous, FIRST], self.game)


class ResidentPackageJournalTests(unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        self.journal = journal.ResidentJournal()
        self.first_pawn, self.second_pawn = HOST[:-1] + "2", HOST[:-1] + "3"
        self.members = {FIRST: {"alias": "guest", "pawn": self.first_pawn, "connected": True},
                        SECOND: {"alias": "guest2", "pawn": self.second_pawn, "connected": True}}
        squad = party.new_party()
        for character in ("host", FIRST, SECOND):
            party.add_player(squad, character)
        self.game = dict(mode="host", state="hosting", map=BLACK_MARKET, save_scope="c" * 32, pawns={
            "local": {"name": HOST, "location": [0, 0, 0]},
            "guest": {"name": self.first_pawn, "location": [10, 0, 0]},
            "guest2": {"name": self.second_pawn, "location": [20, 0, 0]},
        })
        self.host = SimpleNamespace(last_game=self.game, last_seen=time.monotonic(), stopping=False,
                                    transitioning=False, native_checkpoint_unsafe=False, party=squad,
                                    zone_epoch="a" * 32, control=SimpleNamespace(generation="b" * 32, event=Mock()),
                                    store=SimpleNamespace(character_names=lambda ids: dict.fromkeys(ids, "Courier")),
                                    roles=lambda: {"host": "host", "guest": FIRST, "guest2": SECOND},
                                    native_recipients=lambda: self.members, checkpoint_native=AsyncMock())
        self.bridge = SimpleNamespace(command=AsyncMock(return_value={"status": "shown"}))
        self.item = {"guid": GUID, "class_path": journal.PACKAGE_CLASS, "text": "(Typed=Row)"}
        self.view("idle")

    def view(self, state, token="-", recipient=None, guid=GUID, visit="1"):
        self.game.pop(journal.JOURNAL, None)
        self.game.pop(journal.INTENT, None)
        journal.parse_resident([journal.RESIDENT_JOURNAL, BLACK_MARKET, HOST, visit, state, token, guid], self.game)
        if recipient is not None:
            journal.parse_resident([journal.RESIDENT_INTENT, BLACK_MARKET, HOST, visit, token, recipient], self.game)

    async def test_stock_guid_offers_to_exact_bound_neighbors_without_legacy_custody(self):
        self.game["pawns"]["guest2"]["location"] = [400, 0, 0]
        await self.journal.poll(self.host, self.bridge)
        offer = self.journal.offer
        self.assertEqual(offer.choices, ((FIRST, self.first_pawn, "Courier (Guest 1)"),))
        self.bridge.command.assert_awaited_once_with(
            journal.RESIDENT, "c" * 32, BLACK_MARKET, HOST, "1", "offer", offer.token, GUID, FIRST,
            self.first_pawn, "Courier (Guest 1)", timeout=.35, update_status=False, skip_if_busy=True)
        self.host.checkpoint_native.assert_not_called()

    async def test_new_pawn_cannot_retarget_a_confirmed_native_handoff(self):
        await self.journal.poll(self.host, self.bridge)
        token = self.journal.offer.token
        self.view("submitting", token, FIRST)
        self.members[FIRST]["pawn"] = self.game["pawns"]["guest"]["name"] = HOST[:-1] + "9"
        with patch.object(journal.native_inventory, "retain_guest_save", new_callable=AsyncMock) as retain:
            await self.journal.poll(self.host, self.bridge)
        retain.assert_not_awaited()
        args = [row.args for row in self.bridge.command.await_args_list]
        self.assertFalse(any(row[5] == "transfer" for row in args))
        self.assertEqual(args[-1][-3:], ("result", token, "refused"))

    async def test_lost_receipt_replays_same_confirmed_transfer_even_when_stock_guid_has_gone(self):
        await self.journal.poll(self.host, self.bridge)
        token = self.journal.offer.token
        self.view("submitting", token, SECOND)
        self.bridge.command.side_effect = [TimeoutError(), {"status": "transferred", "item": self.item},
                                           {"status": "shown"}]
        with patch.object(journal.native_inventory, "retain_guest_save", new_callable=AsyncMock, return_value=True) as retain:
            await self.journal.poll(self.host, self.bridge)
            self.assertTrue(self.journal.pending)
            self.view("submitting", token, SECOND, guid="-")
            self.journal.next_retry = 0
            await self.journal.poll(self.host, self.bridge)
        retain.assert_awaited_once_with(self.host, self.bridge, SECOND, self.second_pawn, timeout=.5)
        commands = self.bridge.command.await_args_list
        self.assertEqual(commands[1], commands[2])
        self.assertEqual(commands[2].args[-5:], ("transfer", token, GUID, SECOND, self.second_pawn))
        self.assertTrue(self.host.pending_host_save)
        self.host.checkpoint_native.assert_not_called()
        self.assertFalse(self.journal.pending)
        self.assertIsNone(self.journal.frame(self.host, FIRST, self.first_pawn))
        frame = self.journal.frame(self.host, SECOND, self.second_pawn)
        self.assertEqual(frame["item"], self.item)
        self.journal.acknowledge(self.host, FIRST, self.first_pawn, [self.second_pawn, token])
        self.assertIs(self.journal.frame(self.host, SECOND, self.second_pawn), frame)
        self.journal.acknowledge(self.host, SECOND, self.second_pawn, [self.second_pawn, token])
        self.assertIsNone(self.journal.frame(self.host, SECOND, self.second_pawn))

    async def test_guest_projects_exact_delivery_then_acks_and_ignores_an_old_epoch(self):
        operation = "d" * 32
        scope = ("b" * 32, "a" * 32, BLACK_MARKET, self.second_pawn)
        frame = dict(zip(("session", "epoch", "map", "pawn"), scope), character=SECOND, operation=operation, item=self.item)
        client = SimpleNamespace(stock_interaction_scope=lambda: scope, invite={"character_id": SECOND},
                                 last_game={"save_scope": "e" * 32}, gameplay_seen=time.monotonic(),
                                 gameplay={journal.FRAME: frame}, bridge=self.bridge)
        view = journal.GuestDelivery()
        await view.poll(client, True)
        await view.poll(client, True)
        self.bridge.command.assert_awaited_once_with(
            journal.native_shop_view.PROJECT_ITEM, *scope[:3], "e" * 32, self.second_pawn, "receive", GUID,
            journal.PACKAGE_CLASS, "1", "0", self.item["text"], timeout=.75, update_status=False, skip_if_busy=True)
        self.assertEqual(view.acknowledge(client), [self.second_pawn, operation])
        client.stock_interaction_scope = lambda: (scope[0], "f" * 32, *scope[2:])
        await view.poll(client, True)
        self.assertIsNone(view.acknowledge(client))
        self.bridge.command.assert_awaited_once()

    async def test_guest_delivers_pending_package_to_a_replacement_save(self):
        operation = "d" * 32
        scope = ("b" * 32, "a" * 32, BLACK_MARKET, self.second_pawn)
        frame = dict(zip(("session", "epoch", "map", "pawn"), scope), character=SECOND, operation=operation, item=self.item)
        client = SimpleNamespace(stock_interaction_scope=lambda: scope, invite={"character_id": SECOND},
                                 last_game={"save_scope": "e" * 32}, gameplay_seen=time.monotonic(),
                                 gameplay={journal.FRAME: frame}, bridge=self.bridge)
        view = journal.GuestDelivery()
        await view.poll(client, True)
        self.assertEqual(view.acknowledge(client), [self.second_pawn, operation])

        client.last_game["save_scope"] = "f" * 32
        self.assertIsNone(view.acknowledge(client))
        await view.poll(client, True)
        await view.poll(client, True)
        self.assertEqual(view.acknowledge(client), [self.second_pawn, operation])
        commands = [command.args for command in self.bridge.command.await_args_list]
        self.assertEqual([args[4] for args in commands], ["e" * 32, "f" * 32])
        self.assertEqual([args[7] for args in commands], [GUID, GUID])

    async def test_guest_reapplies_pending_delivery_when_the_stock_connection_changes(self):
        operation = "d" * 32
        scope = ("b" * 32, "a" * 32, BLACK_MARKET, self.second_pawn)
        frame = dict(zip(("session", "epoch", "map", "pawn"), scope),
                     character=SECOND, operation=operation, item=self.item)
        client = SimpleNamespace(stock_join_generation=1, stock_interaction_scope=lambda: scope,
                                 invite={"character_id": SECOND}, last_game={"save_scope": "e" * 32},
                                 gameplay_seen=time.monotonic(), gameplay={journal.FRAME: frame}, bridge=self.bridge)
        view = journal.GuestDelivery()
        await view.poll(client, True)
        self.assertEqual(view.acknowledge(client), [self.second_pawn, operation])

        client.stock_join_generation += 1
        self.assertIsNone(view.acknowledge(client))

        async def finish_on_old_connection(*args, **options):
            client.stock_join_generation += 1
            self.bridge.command.side_effect = None

        self.bridge.command.side_effect = finish_on_old_connection
        await view.poll(client, True)
        self.assertIsNone(view.acknowledge(client))
        await view.poll(client, True)
        await view.poll(client, True)

        self.assertEqual(view.acknowledge(client), [self.second_pawn, operation])
        requests = self.bridge.command.await_args_list
        self.assertEqual(requests, [requests[0]] * 3)

    def test_native_receipt_rejects_a_different_recipient_or_typed_class(self):
        token = "d" * 32
        command = ("f" * 32, journal.RESIDENT, "c" * 32, BLACK_MARKET, HOST, "1", "transfer",
                   token, GUID, SECOND, self.second_pawn)
        header = "\t".join((journal.RESIDENT + "-reply", "1", command[0], *command[2:7], "transferred")) + "\n"
        row = (token, GUID, SECOND, self.second_pawn, journal.PACKAGE_CLASS, self.item["text"])
        self.assertEqual(journal.parse_reply(header + "\t".join(row) + "\n", command)["item"], self.item)
        for replacement in ((token, GUID, FIRST, *row[3:]), (*row[:4], "/Wrong.Item_C", row[5])):
            with self.assertRaises((RuntimeError, ValueError)):
                journal.parse_reply(header + "\t".join(replacement) + "\n", command)

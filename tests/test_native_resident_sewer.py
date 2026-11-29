import asyncio
from types import SimpleNamespace
import unittest
from unittest.mock import AsyncMock, Mock

from tools.silverfish import native_resident_sewer as sewer, party


SESSION, VISIT, SAVE, OPERATION = (letter * 32 for letter in "1234")
PAWN = f"Player_FP_C {sewer.CISTERN}.Cistern_P:PersistentLevel.Player_FP_C_42"
CHARACTER = "00000000-0000-0000-0000-000000000042"
MUSHROOM = "/Game/Classes/Items/Item_BrownMushroom.Item_BrownMushroom_C"
LOCKPICK = "/Game/Classes/Equipment/Eqp_LockPick.Eqp_LockPick_C"
ROWS = [f"change\t{'A' * 32}\t{MUSHROOM}\t1\t0\t-",
        f"change\t{'B' * 32}\t{LOCKPICK}\t0\t1\t(Ammo=1)"]
EXCHANGED = {"status": "exchanged", "rows": ROWS}


class SewerReceiptTests(unittest.TestCase):
    def test_exact_typed_purchase_reply_and_stock_pawn(self):
        request = ("nonce", sewer.AUTHORITY, SAVE, VISIT, CHARACTER, PAWN, OPERATION, "offer", "2")
        header = f"{sewer.REPLY}\tnonce\t{sewer.AUTHORITY}\texchanged\n"
        self.assertEqual(sewer.parse_reply(header + "\n".join(ROWS) + "\n", request), EXCHANGED)
        with self.assertRaises(ValueError):
            sewer.inventory_changes(ROWS[:1] * 2)
        with self.assertRaises(RuntimeError):
            sewer.parse_reply(header.replace("nonce", "wrong") + "\n".join(ROWS) + "\n", request)
        record = f"{sewer.INPUT.decode()}\t{SESSION}\t{VISIT}\t{SAVE}\t{PAWN}\t17\toffer\t2"
        press = sewer.parse_input(record.encode())
        self.assertTrue(press.matches((SESSION, VISIT, sewer.CISTERN, PAWN), SAVE))
        self.assertFalse(press.matches((SESSION, SESSION, sewer.CISTERN, PAWN), SAVE))
        with self.assertRaises(ValueError):
            sewer.parse_input(record.replace("Cistern_P", "Intro_P").encode())


class SewerSettlementTests(unittest.IsolatedAsyncioTestCase):
    async def test_host_replay_retains_one_typed_trade_without_saving(self):
        campaign = party.new_party()
        party.add_player(campaign, "host")
        party.add_player(campaign, CHARACTER)
        host = SimpleNamespace(party=campaign, stopping=False, transitioning=False, native_checkpoint_unsafe=False,
                               last_game={"state": "hosting", "map": sewer.CISTERN, "save_scope": SAVE},
                               zone_epoch=VISIT, native_recipients=lambda: {CHARACTER: {"pawn": PAWN, "connected": True}},
                               queue_guest_save=Mock(), control=Mock(), checkpoint_native=AsyncMock())
        bridge = SimpleNamespace(command=AsyncMock(return_value=EXCHANGED))
        worker = sewer.HostSewer()
        target = f"{VISIT}@offer@2"
        for _ in range(2):
            self.assertEqual(await worker.perform(host, bridge, CHARACTER, OPERATION, target),
                             {sewer.KEY: EXCHANGED})
        with self.assertRaisesRegex(party.RuleError, "operation_id_conflict"):
            await worker.perform(host, bridge, CHARACTER, OPERATION, f"{VISIT}@offer@3")
        bridge.command.assert_awaited_once()
        host.queue_guest_save.assert_called_once_with(CHARACTER, PAWN, game=host.last_game)
        host.checkpoint_native.assert_not_awaited()

    async def test_guest_keeps_a_current_stock_click_while_previous_reply_completes(self):
        enter = sewer.Input(SESSION, VISIT, SAVE, PAWN, "16", "enter", "0")
        response = sewer.Input(SESSION, VISIT, SAVE, PAWN, "17", "response", "1")
        begin, reply = asyncio.Event(), asyncio.Event()
        calls = []

        async def run(_, event):
            calls.append(event)
            begin.set()
            await reply.wait()

        view = sewer.GuestSewer()
        view._run = run
        client = SimpleNamespace(last_game={"save_scope": SAVE},
                                 stock_interaction_scope=lambda: (SESSION, VISIT, sewer.CISTERN, PAWN))
        await view.sync(client, [enter])
        await begin.wait()
        await view.sync(client, [response])
        self.assertEqual(calls, [enter])
        self.assertEqual(view.pending, response)
        reply.set()
        await view.task
        await view.sync(client, [])
        await view.task
        self.assertEqual(calls, [enter, response])

    async def test_guest_applies_current_typed_receipt_before_repainting_stock_offers(self):
        ready = "01" * 13
        event = sewer.Input(SESSION, VISIT, SAVE, PAWN, "16", "offer", "2")
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[{"status": "applied"}, {"status": "shown"}]))
        client = SimpleNamespace(bridge=bridge, control=Mock(), last_game={"save_scope": SAVE},
                                 stock_interaction_scope=lambda: (SESSION, VISIT, sewer.CISTERN, PAWN),
                                 gameplay_action=AsyncMock(side_effect=[{sewer.KEY: EXCHANGED},
                                                                        {sewer.KEY: {"status": ready}}]))
        await sewer.GuestSewer()._run(client, event)
        first, second = bridge.command.await_args_list
        self.assertEqual(first.args, (sewer.SETTLE, *event.arguments))
        self.assertEqual(first.kwargs["catalog_body"], sewer.inventory_changes(ROWS))
        self.assertEqual(second.args, (sewer.VIEW, *event.arguments, ready))
        self.assertEqual([call.args[2] for call in client.gameplay_action.await_args_list],
                         [f"{VISIT}@offer@2", f"{VISIT}@catalog@-"])
        client.control.event.assert_not_called()

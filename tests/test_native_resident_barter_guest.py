import asyncio
import json
import time
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import AsyncMock, Mock, patch

from tools.silverfish import native_npc_barter as stock, native_resident_barter as host
from tools.silverfish import native_resident_barter_guest as guest
from tools.silverfish import native_resident_combat as combat
from tools.silverfish import party, runtime

from test_native_resident_barter import (
    BRIDGE_ID, CATALOG_TARGET, CHARACTER, GIVE, OBSERVATORY, OWNER, PAWN, RECEIVE, SESSION, STOCK, VISIT,
    catalog_reply, exchange_reply,
)


SAVE = "6" * 32
HOST_PAWN = PAWN.rsplit("_", 1)[0] + "_2147481275"
STATUS = ["3", SESSION, VISIT, OBSERVATORY, PAWN, OWNER]
CONFIRM = [guest.CONFIRM_ROW, "4", *STATUS, STOCK, "15", f"{GIVE}:1", f"{RECEIVE}:2"]
ACCEPT = {"status": "accepted", "reason": "-"}


class ReceiptTests(unittest.TestCase):
    def test_invalid_barter_rows_do_not_discard_current_game_status(self):
        bridge = runtime.Bridge(Path("unused"), None)
        header = f"schema\t1\nseq\t42\nsession\tclient\tconnected\t{OBSERVATORY}\t0\t1\n"
        status = "\t".join((guest.SESSION_ROW, "confirming", *STATUS)) + "\n"
        confirmation = "\t".join(CONFIRM) + "\n"
        parsed = bridge._parse_status(header + status + confirmation)
        self.assertEqual(parsed[guest.CONFIRM_ROW].screen, parsed[guest.SESSION].screen)
        json.dumps(parsed)
        malformed = bridge._parse_status(header + status + confirmation.replace(OWNER, "npc:0"))
        self.assertEqual(malformed["state"], "connected")
        self.assertEqual(malformed[guest.SESSION], parsed[guest.SESSION])
        self.assertNotIn(guest.CONFIRM_ROW, malformed)

    def test_scoped_status_edge_and_local_reply(self):
        status = guest.parse_session([guest.SESSION_ROW, "opening", *STATUS])
        confirmation = guest.parse_event(CONFIRM)
        self.assertEqual(confirmation.screen, status.screen)
        self.assertEqual(confirmation.sequence, 4)
        with self.assertRaises(ValueError):
            guest.parse_event([CONFIRM[0], "3", *CONFIRM[2:]])
        fields = (BRIDGE_ID, guest.SETTLE, SESSION, VISIT, OBSERVATORY, SAVE, "3", OWNER, "4", STOCK)
        reply = "\t".join((guest.REPLY, "1", BRIDGE_ID, *fields[2:9], "accepted", "-")) + "\n"
        self.assertEqual(guest.parse_reply(reply, fields), ACCEPT)
        with self.assertRaises(host.BarterReplyError):
            guest.parse_reply(reply.replace(SAVE, VISIT), fields)


class GuestBarterTests(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        self.catalog = host.parse_reply(*catalog_reply())
        self.exchange = host.parse_reply(*exchange_reply())
        self.client = SimpleNamespace(
            invite={"character_id": CHARACTER},
            last_game={"save_scope": SAVE, "map": OBSERVATORY},
            gameplay={"shared_wallet": 100},
            gameplay_seen=time.monotonic(),
            stock_interaction_scope=lambda: (SESSION, VISIT, OBSERVATORY, PAWN),
            native_bound_visit_scope=lambda: (SAVE, SESSION, VISIT, PAWN),
            bridge=SimpleNamespace(local_bridge=True, command=AsyncMock(return_value=ACCEPT)),
            control=Mock(),
            gameplay_action=AsyncMock(side_effect=self.respond),
        )
        self.client.bridge.snapshot = Mock(side_effect=lambda: self.client.last_game)
        self.view = guest.GuestBarter()
        self.set_state("opening")
        self.addAsyncCleanup(self.view.close)

    def set_state(self, state):
        self.client.last_game[guest.SESSION] = guest.parse_session([guest.SESSION_ROW, state, *STATUS])

    async def respond(self, action, operation, target, *, screen=None):
        proof = self.catalog if action == host.CATALOG else {**self.exchange, "operation_id": operation}
        report = {**proof, "session": SESSION, "visit": VISIT, "pawn": HOST_PAWN}
        return host._Response.build(report).frame(operation, OWNER)

    async def open_view(self):
        await self.view.sync(self.client, True)
        await self.view.task
        self.set_state("ready")
        await self.view.sync(self.client, True)
        self.client.gameplay_action.reset_mock()
        self.client.bridge.command.reset_mock()

    async def confirmation(self):
        self.set_state("confirming")
        event = guest.parse_event(CONFIRM)
        self.client.last_game[guest.CONFIRM_ROW] = event
        await self.view.sync(self.client, True, [event, event])
        return event

    async def test_catalog_accepts_the_host_pawn_for_the_same_guest_and_visit(self):
        await self.view.sync(self.client, True)
        await self.view.task
        self.assertNotEqual(HOST_PAWN, PAWN)
        self.assertEqual(self.client.gameplay_action.await_args.kwargs, {"screen": 3})
        self.client.bridge.command.assert_awaited_once()
        self.assertEqual(self.client.bridge.command.await_args.args[0], guest.PAINT)

    async def test_barter_waits_for_the_hit_of_an_offered_weapon(self):
        await self.open_view()
        self.client.last_game["native_resident_guest_status"] = True
        self.client.bridge.resident_personal_input_pending = Mock(return_value=False)
        scope = SESSION, VISIT, SAVE, OBSERVATORY, PAWN
        personal = SimpleNamespace(pending=[combat.MeleeContactInput(scope, 1, f"{GIVE}|contact")])
        self.client.guest_personal_actions = personal

        await self.confirmation()
        await asyncio.sleep(0)
        self.client.gameplay_action.assert_not_awaited()
        visit = self.client.stock_interaction_scope()
        self.assertTrue(self.view.mutation_pending(visit))
        self.assertIsNone(self.view.pending_window(visit))
        personal.pending[:] = [combat.MeleeContactInput(scope, 2, f"{'E' * 32}|contact")]
        await asyncio.wait_for(self.view.task, .5)
        self.client.gameplay_action.assert_awaited_once()
        self.assertEqual(self.client.gameplay_action.await_args.args[0], host.EXCHANGE)
        self.assertEqual(self.client.bridge.command.await_args.args[0], guest.SETTLE)

    async def test_closing_barter_before_first_submit_releases_the_window(self):
        for close_row in (True, False):
            with self.subTest(close_row=close_row):
                await self.view.close()
                self.set_state("opening")
                await self.open_view()
                self.client.last_game["native_resident_guest_status"] = True
                self.client.bridge.resident_personal_input_pending = Mock(return_value=False)
                scope = SESSION, VISIT, SAVE, OBSERVATORY, PAWN
                personal = SimpleNamespace(pending=[combat.MeleeContactInput(scope, 1, f"{GIVE}|contact")])
                self.client.guest_personal_actions = personal
                await self.confirmation()
                await asyncio.sleep(0)
                task = self.view.task
                self.client.gameplay_action.assert_not_awaited()
                if not close_row:
                    del self.client.last_game[guest.SESSION]
                event = guest.parse_event([guest.EVENT_ROW, "close", *STATUS])
                await self.view.sync(self.client, True, [event] if close_row else [])
                personal.pending.clear()
                self.assertTrue(task.cancelled())
                self.assertFalse(self.view.mutation_pending(self.client.stock_interaction_scope()))
                self.client.gameplay_action.assert_not_awaited()
                self.client.bridge.command.assert_not_awaited()

    async def test_first_barter_submit_rechecks_the_current_screen_after_combat_wait(self):
        await self.open_view()
        self.client.last_game["native_resident_guest_status"] = True
        self.client.bridge.resident_personal_input_pending = Mock(return_value=False)
        scope = SESSION, VISIT, SAVE, OBSERVATORY, PAWN
        personal = SimpleNamespace(pending=[combat.MeleeContactInput(scope, 1, f"{GIVE}|contact")])
        self.client.guest_personal_actions = personal
        await self.confirmation()
        await asyncio.sleep(0)
        self.client.bridge.snapshot.side_effect = None
        self.client.bridge.snapshot.return_value = {"save_scope": SAVE, "map": OBSERVATORY}
        personal.pending.clear()
        await asyncio.wait_for(self.view.task, .5)
        self.client.gameplay_action.assert_not_awaited()
        self.client.bridge.command.assert_not_awaited()

    async def test_catalog_does_not_block_gameplay_and_close_cancels_old_reply(self):
        waiting = asyncio.Event()

        async def slow_catalog(*args, **kwargs):
            await waiting.wait()
            return await self.respond(*args, **kwargs)

        self.client.gameplay_action.side_effect = slow_catalog
        await self.view.sync(self.client, True)
        await asyncio.sleep(0)
        self.assertFalse(self.view.task.done())
        self.client.gameplay_action.assert_awaited_once()
        closed = guest.parse_event([guest.EVENT_ROW, "close", *STATUS])
        await self.view.sync(self.client, True, [closed])
        await self.view.sync(self.client, True)
        self.assertIsNone(self.view.task)
        self.client.bridge.command.assert_not_awaited()

    async def test_opening_barter_survives_a_link_drop_on_the_same_pawn(self):
        scope = self.client.stock_interaction_scope()
        connected = True
        entered, dropped = asyncio.Event(), asyncio.Event()
        self.client.stock_interaction_scope = lambda: scope if connected else None

        async def interrupted(*args, **kwargs):
            if not entered.is_set():
                entered.set()
                await dropped.wait()
                raise TimeoutError("catalogue reply lost")
            return await self.respond(*args, **kwargs)

        self.client.gameplay_action.side_effect = interrupted
        await self.view.sync(self.client, True)
        task = self.view.task
        await asyncio.wait_for(entered.wait(), 1)
        connected = False
        await self.view.sync(self.client, False)
        self.assertIs(self.view.task, task)
        dropped.set()
        await asyncio.sleep(.4)
        self.client.gameplay_action.assert_awaited_once()
        self.client.bridge.command.assert_not_awaited()
        connected = True
        self.client.gameplay_seen = time.monotonic()
        await self.view.sync(self.client, True)
        await asyncio.wait_for(task, 1)
        first, second = self.client.gameplay_action.await_args_list
        self.assertNotEqual(first.args[1], second.args[1])
        self.assertEqual(first.args[2:], second.args[2:])
        self.assertEqual(first.kwargs, second.kwargs)
        self.assertEqual(self.client.bridge.command.await_args.args[0], guest.PAINT)

    async def test_catalogue_retries_the_same_window_after_a_proof_timeout(self):
        async def stall_first_request(*args, **kwargs):
            if self.client.gameplay_action.await_count == 1:
                await asyncio.Future()
            return await self.respond(*args, **kwargs)

        self.client.gameplay_action.side_effect = stall_first_request
        # Compress the deadline for one proof attempt without shortening the rest of the test.
        shortened = Mock(wraps=asyncio)
        shortened.timeout.side_effect = lambda seconds: asyncio.timeout(.05 if seconds in {5, 11} else seconds)
        with patch.object(guest, "asyncio", shortened):
            await self.view.sync(self.client, True)
            await asyncio.wait_for(self.view.task, 1)
        requests = self.client.gameplay_action.await_args_list
        self.assertEqual(len(requests), 2)
        first, second = requests
        self.assertNotEqual(first.args[1], second.args[1])
        self.assertEqual(first.args[2:], second.args[2:])
        self.assertEqual(first.kwargs, second.kwargs)
        self.assertEqual(self.client.bridge.command.await_args.args[0], guest.PAINT)

    async def test_disconnected_opening_cannot_paint_a_catalogue_after_the_trader_handoff(self):
        for lost_reply in (True, False):
            with self.subTest(lost_reply=lost_reply):
                view = guest.GuestBarter()
                self.addAsyncCleanup(view.close)
                observer = host.HostBarter()
                read, observed_disconnect = asyncio.Event(), asyncio.Event()
                other_player_trading = False
                connected = True
                authority = SimpleNamespace(
                    native_recipients=lambda: {CHARACTER: {"connected": True, "pawn": PAWN}},
                    authenticated_guest=lambda _: ("guest", CHARACTER),
                    last_game={"map": OBSERVATORY, "state": "hosting"}, last_seen=time.monotonic(),
                    control=Mock(generation=SESSION), zone_epoch=VISIT, party=party.new_party(),
                    resident_native_host=True, transitioning=False, stopping=False, native_checkpoint_unsafe=False,
                )
                authority.party["players"][CHARACTER] = {"downed": False}

                async def stock_catalogue(*_args, **_options):
                    if other_player_trading:
                        return {**self.catalog, "status": "error", "reason": stock.HOST_TRADING}
                    return self.catalog

                bridge = SimpleNamespace(local_bridge=True, command=AsyncMock(side_effect=stock_catalogue))

                async def request(action, operation, target, *, screen=None):
                    result = await observer.perform(authority, bridge, "guest", CHARACTER, action, target,
                                                    operation, screen=screen)
                    if not read.is_set():
                        read.set()
                        if lost_reply:
                            raise TimeoutError("The first catalogue reply was lost")
                    return result

                def visit():
                    if not connected:
                        observed_disconnect.set()
                        return None
                    return SESSION, VISIT, OBSERVATORY, PAWN

                self.client.stock_interaction_scope = visit
                self.client.gameplay_action = AsyncMock(side_effect=request)
                self.client.gameplay["shared_wallet"] = 99
                self.client.gameplay_seen = time.monotonic()
                self.client.bridge.command.reset_mock()
                await view.sync(self.client, True)
                await asyncio.wait_for(read.wait(), 1)
                connected = False
                other_player_trading = True
                await asyncio.wait_for(observed_disconnect.wait(), 1)
                connected = True
                self.client.gameplay["shared_wallet"] = 100
                self.client.gameplay_seen = time.monotonic()
                await asyncio.wait_for(view.task, 2)
                self.assertEqual(bridge.command.await_count, 3)
                self.client.bridge.command.assert_awaited_once()
                self.assertEqual(self.client.bridge.command.await_args.args[0], guest.BUSY)

    async def test_busy_catalog_closes_only_the_current_stock_screen(self):
        self.client.gameplay_action.side_effect = ValueError(stock.HOST_TRADING)
        await self.view.sync(self.client, True)
        await self.view.task
        self.assertEqual(self.client.gameplay_action.await_count, 2)
        self.assertEqual(self.client.bridge.command.await_args.args,
                         (guest.BUSY, SESSION, VISIT, OBSERVATORY, SAVE, "3", OWNER, "-"))
        fields = (BRIDGE_ID, *self.client.bridge.command.await_args.args)
        reply = "\t".join((guest.REPLY, "1", BRIDGE_ID, *fields[2:], "accepted", "-")) + "\n"
        self.assertEqual(guest.parse_reply(reply, fields), ACCEPT)

    async def test_open_barter_rechecks_after_another_guest_releases_the_trader(self):
        original = self.client.gameplay_action.side_effect
        self.assertTrue(callable(original))

        async def handoff(action, operation, target, **options):
            if self.client.gameplay_action.await_count == 1:
                raise ValueError(stock.HOST_TRADING)
            return await original(action, operation, target, **options)

        self.client.gameplay_action.side_effect = handoff
        await self.view.sync(self.client, True)
        await self.view.task
        first, second = self.client.gameplay_action.await_args_list
        self.assertEqual(first.args[0], host.CATALOG)
        self.assertNotEqual(first.args[1], second.args[1])
        self.assertEqual(first.args[2:], second.args[2:])
        self.assertEqual(first.kwargs, second.kwargs)
        self.assertEqual(self.client.bridge.command.await_args.args[0], guest.PAINT)

    async def test_busy_confirmation_identifies_the_exact_pending_trade(self):
        await self.open_view()
        self.client.gameplay_action.side_effect = ValueError(stock.HOST_TRADING)
        await self.confirmation()
        await self.view.task
        self.assertEqual(self.client.bridge.command.await_args.args,
                         (guest.BUSY, SESSION, VISIT, OBSERVATORY, SAVE, "3", OWNER, "4"))

    async def test_delayed_busy_reply_leaves_the_reopened_screen_alone(self):
        async def busy_after_reopen(*args, **kwargs):
            self.client.last_game[guest.SESSION] = guest.parse_session(
                [guest.SESSION_ROW, "opening", "5", *STATUS[1:]])
            raise ValueError(stock.HOST_TRADING)

        self.client.gameplay_action.side_effect = busy_after_reopen
        await self.view.sync(self.client, True)
        await self.view.task
        self.client.bridge.command.assert_not_awaited()

    async def test_settlement_reuses_operation_and_repaints_after_wallet(self):
        await self.open_view()
        attempts = 0

        async def dropped_reply(*args, **kwargs):
            nonlocal attempts
            attempts += 1
            if attempts == 1:
                raise TimeoutError()
            return await self.respond(*args, **kwargs)

        self.client.gameplay_action.side_effect = dropped_reply
        event = await self.confirmation()
        await self.view.task
        calls = self.client.gameplay_action.await_args_list
        self.assertEqual(len(calls), 2)
        self.assertEqual(calls[0], calls[1])
        self.assertEqual(calls[0].args[2], f"{CATALOG_TARGET}@{STOCK}@{GIVE}:1@{RECEIVE}:2@15")
        command = self.client.bridge.command.await_args
        self.assertEqual(command.args, (guest.SETTLE, SESSION, VISIT, OBSERVATORY, SAVE, "3", OWNER, "4", STOCK))
        self.assertTrue(command.kwargs["catalog_body"].startswith(b"exchange\t"))
        await self.view.sync(self.client, True, [event])
        self.assertIsNone(self.view.task)

        self.client.bridge.command.reset_mock()
        self.catalog["cash"] = 85
        self.set_state("opening")
        await self.view.sync(self.client, True, [event])
        await asyncio.sleep(0)
        self.client.bridge.command.assert_not_awaited()
        self.client.gameplay_seen = time.monotonic()
        self.client.gameplay["shared_wallet"] = 85
        await self.view.task
        paint = self.client.bridge.command.await_args
        self.assertEqual(paint.args, (guest.PAINT, SESSION, VISIT, OBSERVATORY, SAVE, "3", OWNER))
        self.assertIn(b"\t85\t1\t", paint.kwargs["catalog_body"])

    async def test_refuses_only_verified_business_outcome(self):
        await self.open_view()
        self.client.gameplay_action.side_effect = ValueError("mutation_unverified_npc_barter_commit")
        await self.confirmation()
        await asyncio.sleep(0)
        self.client.bridge.command.assert_not_awaited()
        self.client.gameplay_action.side_effect = ValueError("barter_refused_stock_selection")
        await self.view.task
        self.client.bridge.command.assert_awaited_once()
        self.assertEqual(self.client.bridge.command.await_args.args,
                         (guest.REFUSE, SESSION, VISIT, OBSERVATORY, SAVE, "3", OWNER, "4"))

    async def test_closed_trade_settles_before_departure_without_repainting(self):
        await self.open_view()
        entered, release = asyncio.Event(), asyncio.Event()

        async def hold_reply(*args, **kwargs):
            entered.set()
            await release.wait()
            return await self.respond(*args, **kwargs)

        self.client.gameplay_action.side_effect = hold_reply
        await self.confirmation()
        await asyncio.wait_for(entered.wait(), 1)
        del self.client.last_game[guest.SESSION]
        await self.view.sync(self.client, True)
        scope = self.client.stock_interaction_scope()
        self.assertTrue(self.view.mutation_pending(scope))
        self.assertIsNotNone(self.view.pending_window(scope))
        departure = asyncio.create_task(self.view.flush_mutation(scope))
        await asyncio.sleep(0)
        self.assertFalse(departure.done())
        release.set()
        await asyncio.wait_for(departure, 1)
        self.assertEqual(self.client.bridge.command.await_args.args,
                         (guest.SETTLE, SESSION, VISIT, OBSERVATORY, SAVE, "3", OWNER, "4", STOCK))
        await self.view.sync(self.client, True)
        self.assertIsNone(self.view.task)
        self.client.gameplay_action.assert_awaited_once()
        self.client.bridge.command.assert_awaited_once()

    async def test_exchange_timeout_keeps_the_same_trade_pending_and_save_wait_is_bounded(self):
        await self.open_view()
        second_request, release = asyncio.Event(), asyncio.Event()

        async def delayed_receipt(*args, **kwargs):
            if self.client.gameplay_action.await_count == 1:
                await asyncio.Future()
            second_request.set()
            await release.wait()
            return await self.respond(*args, **kwargs)

        self.client.gameplay_action.reset_mock()
        self.client.gameplay_action.side_effect = delayed_receipt
        shortened = Mock(wraps=asyncio)
        shortened.timeout.side_effect = lambda seconds: asyncio.timeout(
            .05 if seconds in {8, 23} and self.client.gameplay_action.await_count == 0 else seconds)
        with (patch.object(guest, "asyncio", shortened),
              patch.object(guest, "_SAVE_WAIT_SECONDS", .02, create=True)):
            await self.confirmation()
            await asyncio.wait_for(second_request.wait(), 1)
            # The second proof is still pending. Leaving must not cancel it or let the save proceed.
            scope = self.client.stock_interaction_scope()
            task = self.view.task
            with self.assertRaisesRegex(ValueError, "native_session_leave_action_pending"):
                await asyncio.wait_for(self.view.flush_mutation(scope), .5)
            self.assertIs(self.view.task, task)
            self.assertTrue(self.view.mutation_pending(scope))
            release.set()
            await asyncio.wait_for(task, 1)
        requests = self.client.gameplay_action.await_args_list
        self.assertEqual(len(requests), 2)
        self.assertEqual(requests[0], requests[1])
        self.client.bridge.command.assert_awaited_once()
        self.assertEqual(self.client.bridge.command.await_args.args[0], guest.SETTLE)
        await self.view.flush_mutation(scope)

    async def test_confirmed_trade_recovers_the_same_receipt_after_the_menu_closes_offline(self):
        await self.open_view()
        scope = self.client.stock_interaction_scope()
        connected = True
        entered, dropped = asyncio.Event(), asyncio.Event()
        self.client.stock_interaction_scope = lambda: scope if connected else None

        async def interrupted(*args, **kwargs):
            if not entered.is_set():
                entered.set()
                await dropped.wait()
                raise TimeoutError("committed trade reply lost")
            return await self.respond(*args, **kwargs)

        self.client.gameplay_action.side_effect = interrupted
        await self.confirmation()
        task = self.view.task
        await asyncio.wait_for(entered.wait(), 1)
        connected = False
        del self.client.last_game[guest.SESSION]
        await self.view.sync(self.client, False)
        self.assertIs(self.view.task, task)
        dropped.set()
        await asyncio.sleep(.4)
        self.client.gameplay_action.assert_awaited_once()
        self.client.bridge.command.assert_not_awaited()
        connected = True
        await self.view.sync(self.client, True)
        self.assertTrue(self.view.mutation_pending(scope))
        await asyncio.wait_for(task, 1)
        await self.view.sync(self.client, True)
        self.assertEqual(self.client.gameplay_action.await_args_list,
                         [self.client.gameplay_action.await_args] * 2)
        self.client.bridge.command.assert_awaited_once()
        self.assertEqual(self.client.bridge.command.await_args.args,
                         (guest.SETTLE, SESSION, VISIT, OBSERVATORY, SAVE, "3", OWNER, "4", STOCK))
        self.assertFalse(self.view.mutation_pending(scope))

    async def test_stale_trade_cannot_settle_in_a_new_visit(self):
        await self.open_view()
        entered = asyncio.Event()

        async def hold_reply(*_args, **_kwargs):
            entered.set()
            await asyncio.Future()

        self.client.gameplay_action.side_effect = hold_reply
        await self.confirmation()
        await asyncio.wait_for(entered.wait(), 1)
        task = self.view.task
        self.client.stock_interaction_scope = lambda: None
        await self.view.sync(self.client, False)
        self.assertIs(self.view.task, task)

        self.client.native_bound_visit_scope = lambda: (SAVE, SESSION, "9" * 32, PAWN)
        await self.view.sync(self.client, False)
        self.assertTrue(task.cancelled())
        self.client.stock_interaction_scope = lambda: (SESSION, "9" * 32, OBSERVATORY, PAWN)
        await self.view.sync(self.client, True)
        self.assertIsNone(self.view.task)
        self.client.gameplay_action.assert_awaited_once()
        self.client.bridge.command.assert_not_awaited()

    async def test_local_settlement_reply_loss_repaints_from_current_native_status(self):
        await self.open_view()

        async def settle_without_ack(action, *args, **kwargs):
            self.assertEqual(action, guest.SETTLE)
            self.catalog["cash"] = 85
            self.set_state("opening")
            raise TimeoutError()

        self.client.bridge.command.side_effect = settle_without_ack
        await self.confirmation()
        await self.view.task
        self.client.bridge.command.side_effect = None
        self.client.bridge.command.reset_mock()
        self.client.gameplay_seen = time.monotonic()
        self.client.gameplay["shared_wallet"] = 85
        await self.view.sync(self.client, True)
        await self.view.task
        self.assertEqual(self.client.bridge.command.await_args.args[0], guest.PAINT)


if __name__ == "__main__":
    unittest.main()

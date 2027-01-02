import asyncio
import time
import unittest
import uuid
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import AsyncMock, Mock, patch

from tools.silverfish import native_finite_shop, native_inventory, native_shop_view, native_trade_screen, party, runtime
from tools.silverfish import native_resident_combat as combat
from tools.silverfish.guest_weapon_profiles import NINE_MM_BALL
from tools.silverfish.link import ActionTimeout
from tools.silverfish.local_bridge import LocalCommandDeferred, LocalCommandNotSubmitted, LocalCommandReplyUnavailable
from tools.silverfish.multi_host import MultiHost
from tools.silverfish.native_guest_inventory import HostSnapshots, Visit
from tools.silverfish.native_finite_shop import GUNSMITH, MERCHANTS, matching_report
from tools.silverfish.native_roster import Assignment
from tools.silverfish.native_shop_view import ShopView


BALL_AMMO = NINE_MM_BALL.item_path


class MerchantScreenTests(unittest.IsolatedAsyncioTestCase):
    def presence_host(self, visit):
        binding = Assignment("guest", visit.character, "d1", "c1", "stock connection", "controller", visit.pawn)
        return SimpleNamespace(last_game={"save_scope": "c" * 32},
                               authenticated_guest=Mock(return_value=("guest", visit.character)),
                               role_pawn=Mock(return_value=("guest", binding)))

    async def test_disconnected_seat_releases_native_trade_window_without_waiting_for_pawn_retirement(self):
        binding = Assignment("guest", "character", "d1", "c1", "stock connection", "controller", "stock pawn")
        member = SimpleNamespace(guest_id="guest", binding=binding, disconnected_at=10.)
        save = "a" * 32
        host = SimpleNamespace(last_game={"map": GUNSMITH, "save_scope": save, "state": "hosting"},
                               resident_native_host=True,
                               transitioning=False, stopping=False, released_trade_seats={}, members={"guest": member})

        async def disconnect_again(*args, **kwargs):
            member.disconnected_at = 20.

        bridge = SimpleNamespace(command=AsyncMock(side_effect=LocalCommandDeferred()))
        await MultiHost._release_disconnected_trades(host, bridge, member, binding)
        self.assertEqual(host.released_trade_seats, {})

        bridge.command.side_effect = disconnect_again
        await MultiHost._release_disconnected_trades(host, bridge, member, binding)
        self.assertEqual(host.released_trade_seats, {})

        bridge.command.side_effect = None
        await MultiHost._release_disconnected_trades(host, bridge, member, binding)
        bridge.command.assert_awaited_with(native_trade_screen.PRESENCE, GUNSMITH, "stock pawn", save,
                                          "stock connection", "release", timeout=.25, update_status=False,
                                          skip_if_busy=True)
        self.assertEqual(host.released_trade_seats, {"guest": binding})
        await MultiHost._release_disconnected_trades(host, bridge, member, binding)
        self.assertEqual(bridge.command.await_count, 3)

    def test_native_shop_screen_receipt_preserves_other_guest_observations(self):
        area, actor = GUNSMITH, MERCHANTS[GUNSMITH]
        pawn = f"Player_FP_C {area}.Shop_Gunsmith_P:PersistentLevel.Player_FP_C_3"
        nonce = "a" * 32
        fields = (nonce, native_shop_view.RENDER_STOCK, "1", "2", area, actor, "500", "0")
        reply = (
            f"{native_shop_view.REPLY}\t1\t{nonce}\tconnected\t{area}\taccepted\tverified stock screen\n"
            f"native-shop-view\tready\t1\t{area}\t{pawn}\t{actor}\t500\t0\t0\t0\t-\t-\tstock\n"
            f"native-shop-view-request\t1\t{area}\t{pawn}\t{actor}\t0\t2\n"
        )
        current = {"state": "connected", "map": area, "native_resident_guest_status": True,
                   "save_scope": "b" * 32, "pawns": {"local": {"name": pawn}}}
        client = SimpleNamespace(last_game=current)
        native_shop_view.adopt_menu_reply(client, native_shop_view.parse_resident_reply(reply, fields))
        self.assertEqual(client.last_game["native_shop_view"]["wallet"], 500)
        self.assertEqual({key: client.last_game[key] for key in current}, current)
        with self.assertRaisesRegex(RuntimeError, "could not verify the screen"):
            native_shop_view.parse_resident_reply(reply, (*fields[:3], "3", *fields[4:]))

    async def test_direct_shop_uses_the_busy_alert_only_for_an_occupied_merchant(self):
        session, epoch, save = "a" * 32, "b" * 32, "c" * 32
        area, actor = GUNSMITH, MERCHANTS[GUNSMITH]
        pawn = "stock guest"
        visit = session, epoch, area, pawn
        event = (2, 1, "open", area, pawn, actor, "-", "-")
        game = {"map": area, "save_scope": save, "native_resident_guest_status": True,
                "pawns": {"local": {"name": pawn}},
                "native_shop_view": dict(stock=True, state="pending", sequence=1,
                                         map=area, pawn=pawn, actor=actor),
                "native_shop_view_request": dict(sequence=1, map=area, pawn=pawn, actor=actor, pending_event=2)}
        for refusal, feedback in ((native_finite_shop.HOST_TRADING, ("busy",)),
                                  ("finite_shop_refused_shop_exact_merchant_unavailable", ())):
            with self.subTest(refusal=refusal):
                command = AsyncMock()
                client = SimpleNamespace(
                    host_session=session, zone_epoch=epoch, last_game=game, stopping=False,
                    bridge=SimpleNamespace(command=command, input_namespace=uuid.NAMESPACE_OID),
                    stock_interaction_scope=Mock(return_value=visit), control=Mock(),
                    gameplay_action=AsyncMock(side_effect=ValueError(refusal)),
                )
                await ShopView().sync(client, True, events=[event])
                self.assertEqual(client.gameplay_action.await_count, 2 if feedback else 1)
                self.assertEqual(client.gameplay_action.await_args.kwargs, {"merchant": actor, "screen": 1})
                command.assert_awaited_once_with(native_shop_view.UNAVAILABLE, "1", "2", area, *feedback, timeout=2)

    async def test_open_rechecks_the_same_window_after_a_trade_handoff(self):
        area, actor = GUNSMITH, MERCHANTS[GUNSMITH]
        session, epoch, save = "a" * 32, "b" * 32, "c" * 32
        pawn = "stock guest"
        scope = session, epoch, 1, area, pawn, actor, save
        operation = "d" * 32
        catalog = dict(map=area, actor=actor, count=0, wallet_after=10, offers=[])
        for change in (None, "screen", "save"):
            with self.subTest(change=change):
                game = dict(map=area, save_scope=save, native_resident_guest_status=True,
                            pawns={"local": {"name": pawn}},
                            native_shop_view=dict(sequence=1, stock=True, state="pending",
                                                  map=area, pawn=pawn, actor=actor))
                async def read(action, identifier, target, **options):
                    if identifier == operation:
                        if change == "screen":
                            game["native_shop_view"]["sequence"] += 1
                        elif change == "save":
                            game["save_scope"] = "e" * 32
                        raise ValueError(native_finite_shop.HOST_TRADING)
                    return {"native_finite_shop": catalog}

                send = AsyncMock(side_effect=read)
                client = SimpleNamespace(host_session=session, zone_epoch=epoch, last_game=game,
                                         stock_interaction_scope=lambda: (session, epoch, area, pawn),
                                         gameplay_action=send)
                view = ShopView()
                with patch.object(view, "_render_stock", new_callable=AsyncMock) as render:
                    if change:
                        with self.assertRaisesRegex(RuntimeError, "belongs to another visit"):
                            await view._render(client, scope, operation, 2, opening=True)
                    else:
                        await view._render(client, scope, operation, 2, opening=True)
                if change:
                    send.assert_awaited_once()
                    render.assert_not_awaited()
                else:
                    first, second = send.await_args_list
                    self.assertNotEqual(first.args[1], second.args[1])
                    self.assertEqual(first.kwargs, second.kwargs)
                    self.assertEqual(second.kwargs, {"merchant": actor, "screen": 1})
                    render.assert_awaited_once_with(client, scope, operation, 2, 10, [], None)

    async def test_trade_presence_defers_close_until_the_confirmed_trade_settles(self):
        visit = ("a" * 32, "b" * 32, GUNSMITH, "guest pawn")
        view = native_trade_screen.GuestPresence()
        self.addAsyncCleanup(view.close)
        send = AsyncMock(return_value={})
        client = SimpleNamespace(
            last_game={"native_shop_view": dict(state="ready", stock=True, sequence=3, map=visit[2], pawn=visit[3])},
            gameplay_action=send, stock_interaction_scope=lambda: visit,
        )
        clock = Mock(return_value=100.0)
        with patch.object(native_trade_screen, "time", SimpleNamespace(monotonic=clock)):
            view.poll(client, visit, ())
            send.assert_not_called()
            clock.return_value += native_trade_screen._RENEW_SECONDS
            view.poll(client, visit, ())
            await view.tasks["shop", "touch"]
            self.assertEqual(send.await_args.args[2], f"{visit[0]}@{visit[1]}@shop@3@touch")

            client.last_game.clear()
            view.poll(client, visit, (native_trade_screen.Window(visit, "shop", 3),))
            self.assertEqual(send.await_count, 1)
            self.assertFalse(view.tasks)

            client.last_game["native_resident_barter_session"] = SimpleNamespace(
                state="ready", screen=SimpleNamespace(opened=9, visit_key=visit)
            )
            view.poll(client, visit, ())
            await view.tasks["shop", "close"]
            self.assertEqual(send.await_args.args[2], f"{visit[0]}@{visit[1]}@shop@3@close")
            clock.return_value += native_trade_screen._RENEW_SECONDS
            view.poll(client, visit, ())
            await view.tasks["barter", "touch"]
            self.assertEqual(send.await_args.args[2], f"{visit[0]}@{visit[1]}@barter@9@touch")

    async def test_trade_close_recovers_the_same_release_after_guest_link_loss(self):
        visit = ("a" * 32, "b" * 32, GUNSMITH, "guest pawn")
        for next_save in ("c" * 32, "d" * 32):
            with self.subTest(next_save=next_save):
                view = native_trade_screen.GuestPresence()
                self.addAsyncCleanup(view.close)
                send = AsyncMock(side_effect=[TimeoutError("lost close"), {}])
                client = SimpleNamespace(last_game={"save_scope": "c" * 32, "native_shop_view": {
                    "state": "ready", "stock": True, "sequence": 3, "map": visit[2], "pawn": visit[3],
                }}, gameplay_action=send, stock_interaction_scope=lambda: visit)
                clock = Mock(return_value=100.0)
                with patch.object(native_trade_screen, "time", SimpleNamespace(monotonic=clock)):
                    view.poll(client, visit, ())
                    client.last_game.pop("native_shop_view")
                    view.poll(client, visit, ())
                    await view.tasks["shop", "close"]
                    close = send.await_args
                    self.assertEqual(close.args[2], f"{visit[0]}@{visit[1]}@shop@3@close")
                    view.poll(client, None, ())
                    send.assert_awaited_once()

                    clock.return_value += 1
                    client.last_game["save_scope"] = next_save
                    view.poll(client, visit, ())
                    if next_save == "c" * 32:
                        self.assertIn(("shop", "close"), view.tasks)
                        await view.tasks["shop", "close"]
                        self.assertEqual(send.await_args_list, [close, close])
                        view.poll(client, visit, ())
                        self.assertEqual(send.await_count, 2)
                    else:
                        send.assert_awaited_once()

    async def test_replacement_trader_renews_during_the_closed_windows_settlement(self):
        visit = ("a" * 32, "b" * 32, GUNSMITH, "guest pawn")
        save = "c" * 32
        old = native_trade_screen.Window(visit, "shop", 3, save)
        new = native_trade_screen.Window(visit, "barter", 10, save)
        view = native_trade_screen.GuestPresence()
        self.addAsyncCleanup(view.close)
        send = AsyncMock(return_value={})
        client = SimpleNamespace(last_game={"save_scope": save, "native_shop_view": {
            "state": "ready", "stock": True, "sequence": old.sequence, "map": visit[2], "pawn": visit[3],
        }}, gameplay_action=send, stock_interaction_scope=lambda: visit)
        clock = Mock(return_value=100.)
        with patch.object(native_trade_screen, "time", SimpleNamespace(monotonic=clock)):
            view.poll(client, visit, (old,))
            client.last_game = {"save_scope": save, "native_resident_barter_session": SimpleNamespace(
                state="ready", screen=SimpleNamespace(opened=new.sequence, visit_key=visit))}
            view.poll(client, visit, (old,))
            send.assert_not_awaited()
            clock.return_value += native_trade_screen._RENEW_SECONDS
            view.poll(client, visit, (old,))
            await asyncio.gather(*view.tasks.values())
            self.assertEqual([call.args[2] for call in send.await_args_list], [new.target("touch"), old.target("touch")])

            # A new barter confirmation must not retain the finished cash counter.
            view.poll(client, visit, (new,))
            await view.tasks["shop", "close"]
            self.assertEqual(send.await_args.args[2], old.target("close"))
            self.assertEqual(send.await_count, 3)

    async def test_later_cash_close_waits_for_older_cash_settlement_but_not_barter(self):
        visit = ("a" * 32, "b" * 32, GUNSMITH, "guest pawn")
        save = "c" * 32
        old = native_trade_screen.Window(visit, "shop", 3, save)
        new = native_trade_screen.Window(visit, "shop", 5, save)
        barter = native_trade_screen.Window(visit, "barter", 10, save)
        view = native_trade_screen.GuestPresence()
        self.addAsyncCleanup(view.close)
        send = AsyncMock(return_value={})
        screen = {"state": "ready", "stock": True, "sequence": old.sequence, "map": visit[2], "pawn": visit[3]}
        client = SimpleNamespace(last_game={"save_scope": save, "native_shop_view": screen},
                                 gameplay_action=send, stock_interaction_scope=lambda: visit)
        clock = Mock(return_value=100.)
        with patch.object(native_trade_screen, "time", SimpleNamespace(monotonic=clock)):
            view.poll(client, visit, (old,))
            screen["sequence"] = new.sequence
            view.poll(client, visit, (old,))
            del client.last_game["native_shop_view"]
            view.poll(client, visit, (old,))
            send.assert_not_awaited()

            clock.return_value += native_trade_screen._CLOSE_WINDOW_SECONDS + 1
            view.poll(client, visit, (old,))
            await view.tasks["shop", "touch"]
            self.assertEqual(send.await_args.args[2], old.target("touch"))
            view.poll(client, visit, (barter,))
            await view.tasks["shop", "close"]
            self.assertEqual(send.await_args.args[2], old.target("close"))
            view.poll(client, visit, (barter,))
            await view.tasks["shop", "close"]
            self.assertEqual(send.await_args.args[2], new.target("close"))

    async def test_delayed_close_does_not_block_a_different_trade_kind(self):
        visit = ("a" * 32, "b" * 32, GUNSMITH, "guest pawn")
        save = "c" * 32
        cash = native_trade_screen.Window(visit, "shop", 3, save)
        barter = native_trade_screen.Window(visit, "barter", 10, save)
        view = native_trade_screen.GuestPresence()
        self.addAsyncCleanup(view.close)
        cash_closing, barter_touching = asyncio.Event(), asyncio.Event()
        release, renew = asyncio.Event(), asyncio.Event()

        async def action(_action, _operation, target):
            if target == cash.target("close"):
                cash_closing.set()
                await release.wait()
            elif target == barter.target("touch"):
                barter_touching.set()
                await renew.wait()
            else:
                self.fail(f"Unexpected presence request {target}")

        send = AsyncMock(side_effect=action)
        client = SimpleNamespace(last_game={"save_scope": save, "native_shop_view": {
            "state": "ready", "stock": True, "sequence": cash.sequence, "map": visit[2], "pawn": visit[3],
        }}, gameplay_action=send, stock_interaction_scope=lambda: visit)
        clock = Mock(return_value=100.)
        with patch.object(native_trade_screen, "time", SimpleNamespace(monotonic=clock)):
            view.poll(client, visit, ())
            client.last_game = {"save_scope": save, "native_resident_barter_session": SimpleNamespace(
                state="ready", screen=SimpleNamespace(opened=barter.sequence, visit_key=visit))}
            view.poll(client, visit, ())
            await asyncio.wait_for(cash_closing.wait(), 1)
            clock.return_value += native_trade_screen._RENEW_SECONDS
            view.poll(client, visit, ())
            await asyncio.sleep(0)
            self.assertTrue(barter_touching.is_set(), "the open barter window must renew before the cash reply")
            clock.return_value += native_trade_screen._RENEW_SECONDS
            view.poll(client, visit, ())
            await asyncio.sleep(0)
            self.assertEqual([call.args[2] for call in send.await_args_list],
                             [cash.target("close"), barter.target("touch")])
            release.set()
            renew.set()
            await asyncio.sleep(0)
            view.poll(client, visit, ())
            await asyncio.sleep(0)
            self.assertEqual(send.await_args.args[2], barter.target("touch"))
            self.assertEqual(send.await_count, 3)

    async def test_older_cash_close_does_not_block_the_reopened_cash_window_renewal(self):
        visit = ("a" * 32, "b" * 32, GUNSMITH, "guest pawn")
        save = "c" * 32
        old = native_trade_screen.Window(visit, "shop", 3, save)
        current = native_trade_screen.Window(visit, "shop", 5, save)
        presence = native_trade_screen.GuestPresence()
        self.addAsyncCleanup(presence.close)
        closing, release = asyncio.Event(), asyncio.Event()

        async def action(_action, _operation, target):
            if target == old.target("close"):
                closing.set()
                await release.wait()
            else:
                self.assertEqual(target, current.target("touch"))

        client = SimpleNamespace(last_game={"save_scope": save, "native_shop_view": {
            "state": "ready", "stock": True, "sequence": 3, "map": visit[2], "pawn": visit[3],
        }}, gameplay_action=AsyncMock(side_effect=action), stock_interaction_scope=lambda: visit)
        clock = Mock(return_value=100.)
        with patch.object(native_trade_screen, "time", SimpleNamespace(monotonic=clock)):
            presence.poll(client, visit, ())
            client.last_game["native_shop_view"]["sequence"] = current.sequence
            presence.poll(client, visit, ())
            await asyncio.wait_for(closing.wait(), 1)
            clock.return_value += native_trade_screen._RENEW_SECONDS
            presence.poll(client, visit, ())
            await asyncio.sleep(0)
            self.assertEqual([call.args[2] for call in client.gameplay_action.await_args_list],
                             [old.target("close"), current.target("touch")])
            self.assertIn(old, presence.pending_close)
            release.set()
            await asyncio.gather(*presence.tasks.values())
            self.assertEqual(presence.window, current)
            self.assertFalse(presence.pending_close)

    async def test_cash_close_can_release_while_the_previous_renewal_reply_is_pending(self):
        visit = ("a" * 32, "b" * 32, GUNSMITH, "guest pawn")
        save = "c" * 32
        window = native_trade_screen.Window(visit, "shop", 3, save)
        presence = native_trade_screen.GuestPresence()
        self.addAsyncCleanup(presence.close)
        touching, reply = asyncio.Event(), asyncio.Event()

        async def action(_action, _operation, target):
            if target == window.target("touch"):
                touching.set()
                await reply.wait()
            else:
                self.assertEqual(target, window.target("close"))

        client = SimpleNamespace(last_game={"save_scope": save, "native_shop_view": {
            "state": "ready", "stock": True, "sequence": 3, "map": visit[2], "pawn": visit[3],
        }}, gameplay_action=AsyncMock(side_effect=action), stock_interaction_scope=lambda: visit)
        clock = Mock(return_value=100.)
        with patch.object(native_trade_screen, "time", SimpleNamespace(monotonic=clock)):
            presence.poll(client, visit, ())
            clock.return_value += native_trade_screen._RENEW_SECONDS
            presence.poll(client, visit, ())
            await asyncio.wait_for(touching.wait(), 1)
            del client.last_game["native_shop_view"]
            presence.poll(client, visit, ())
            await asyncio.sleep(0)
            self.assertEqual([call.args[2] for call in client.gameplay_action.await_args_list],
                             [window.target("touch"), window.target("close")])
            self.assertFalse(presence.pending_close)
            reply.set()
            await asyncio.gather(*presence.tasks.values())
            presence.poll(client, visit, ())
            self.assertIsNone(presence.window)
            self.assertFalse(presence.tasks)

    async def test_delayed_close_retires_when_the_guest_binding_changes(self):
        visit = ("a" * 32, "b" * 32, GUNSMITH, "guest pawn")
        save = "c" * 32
        for next_visit, next_save, generation in ((visit, "d" * 32, 1), ((*visit[:3], "new pawn"), save, 1),
                                                   ((visit[0], "e" * 32, *visit[2:]), save, 1), (visit, save, 2)):
            with self.subTest(visit=next_visit, save=next_save, generation=generation):
                view = native_trade_screen.GuestPresence()
                self.addAsyncCleanup(view.close)
                closing, cancelled = asyncio.Event(), asyncio.Event()
                old = native_trade_screen.Window(visit, "shop", 3, save)
                new = native_trade_screen.Window(next_visit, "shop", 5, next_save)

                async def action(_action, _operation, target):
                    if target == old.target("close"):
                        closing.set()
                        try:
                            await asyncio.Future()
                        finally:
                            cancelled.set()
                    self.assertEqual(target, new.target("touch"))

                send = AsyncMock(side_effect=action)
                client = SimpleNamespace(last_game={"save_scope": save, "native_shop_view": {
                    "state": "ready", "stock": True, "sequence": 3, "map": visit[2], "pawn": visit[3],
                }}, gameplay_action=send, stock_interaction_scope=Mock(return_value=visit), stock_join_generation=1)
                clock = Mock(return_value=100.0)
                with patch.object(native_trade_screen, "time", SimpleNamespace(monotonic=clock)):
                    view.poll(client, visit, ())
                    client.last_game.pop("native_shop_view")
                    view.poll(client, visit, ())
                    await asyncio.wait_for(closing.wait(), 1)
                    view.poll(client, None, ())
                    self.assertFalse(cancelled.is_set())

                    client.last_game = {"save_scope": next_save, "native_shop_view": {
                        "state": "ready", "stock": True, "sequence": 5, "map": next_visit[2], "pawn": next_visit[3],
                    }}
                    client.stock_interaction_scope.return_value = next_visit
                    client.stock_join_generation = generation
                    view.poll(client, next_visit, ())
                    clock.return_value += native_trade_screen._RENEW_SECONDS
                    view.poll(client, next_visit, ())
                    await asyncio.sleep(0)
                    self.assertTrue(cancelled.is_set())
                    self.assertEqual([call.args[2] for call in send.await_args_list],
                                     [old.target("close"), new.target("touch")])

    async def test_queued_trade_close_checks_the_stock_connection_at_send_time(self):
        visit = ("a" * 32, "b" * 32, GUNSMITH, "guest pawn")
        view = native_trade_screen.GuestPresence()
        self.addAsyncCleanup(view.close)
        client = SimpleNamespace(last_game={"native_shop_view": {
            "state": "ready", "stock": True, "sequence": 3, "map": visit[2], "pawn": visit[3],
        }}, gameplay_action=AsyncMock(), stock_interaction_scope=Mock(return_value=visit), stock_join_generation=1)
        view.poll(client, visit, ())
        client.last_game.clear()
        view.poll(client, visit, ())
        client.stock_join_generation = 2
        await view.tasks["shop", "close"]
        client.gameplay_action.assert_not_awaited()

    async def test_trade_close_retries_same_screen_after_local_bridge_contention(self):
        visit = Visit("a" * 32, "b" * 32, GUNSMITH, "guest character", "guest pawn")
        host = self.presence_host(visit)
        for kind in ("shop", "barter"):
            for error in (LocalCommandNotSubmitted, LocalCommandReplyUnavailable, TimeoutError):
                with self.subTest(kind=kind, error=error):
                    command = AsyncMock(side_effect=[error("missed close"), {}])
                    bridge = SimpleNamespace(local_bridge=object(), command=command)
                    window = native_trade_screen.Window((visit.session, visit.epoch, visit.area, visit.pawn), kind, 6)
                    with patch.object(HostSnapshots, "visit", return_value=visit):
                        result = await native_trade_screen.perform(host, bridge, "guest", visit.character,
                                                                  window.target("close"))
                    self.assertEqual(result, {})
                    self.assertEqual(command.await_count, 2)
                    self.assertEqual(command.await_args_list[0], command.await_args_list[1])
                    command.assert_awaited_with(native_trade_screen.PRESENCE, visit.area, visit.pawn, "c" * 32,
                                                "stock connection", "close", kind, "6", timeout=.5, update_status=False)

    async def test_trade_presence_does_not_retry_a_renewal_or_a_close_after_travel(self):
        visit = Visit("a" * 32, "b" * 32, GUNSMITH, "guest character", "guest pawn")
        window = native_trade_screen.Window((visit.session, visit.epoch, visit.area, visit.pawn), "shop", 6)
        for edge in ("touch", "close"):
            with self.subTest(edge=edge):
                command = AsyncMock(side_effect=LocalCommandNotSubmitted("missed request"))
                bridge = SimpleNamespace(local_bridge=object(), command=command)
                with patch.object(HostSnapshots, "visit", side_effect=[visit, None]):
                    with self.assertRaises(LocalCommandNotSubmitted):
                        await native_trade_screen.perform(self.presence_host(visit), bridge, "guest",
                                                          visit.character, window.target(edge))
                command.assert_awaited_once()

    async def test_trade_close_does_not_retry_against_a_replaced_host_save(self):
        visit = Visit("a" * 32, "b" * 32, GUNSMITH, "guest character", "guest pawn")
        window = native_trade_screen.Window((visit.session, visit.epoch, visit.area, visit.pawn), "shop", 6)
        host = self.presence_host(visit)

        async def replace_save(*_args, **_kwargs):
            host.last_game = {"save_scope": "d" * 32}
            raise LocalCommandReplyUnavailable("old close reply unavailable")

        command = AsyncMock(side_effect=replace_save)
        bridge = SimpleNamespace(local_bridge=object(), command=command)
        with patch.object(HostSnapshots, "visit", return_value=visit):
            with self.assertRaises(LocalCommandReplyUnavailable):
                await native_trade_screen.perform(host, bridge, "guest", visit.character, window.target("close"))
        command.assert_awaited_once()

    async def test_trade_close_does_not_retry_on_a_replacement_connection_with_the_same_pawn(self):
        visit = Visit("a" * 32, "b" * 32, GUNSMITH, "guest character", "guest pawn")
        host = self.presence_host(visit)
        window = native_trade_screen.Window((visit.session, visit.epoch, visit.area, visit.pawn), "barter", 6)

        async def replace_connection(*_args, **_kwargs):
            host.role_pawn.return_value = ("guest", Assignment(
                "guest", visit.character, "d1", "c2", "replacement connection", "controller", visit.pawn))
            raise LocalCommandReplyUnavailable("old close reply unavailable")

        command = AsyncMock(side_effect=replace_connection)
        bridge = SimpleNamespace(local_bridge=object(), command=command)
        with patch.object(HostSnapshots, "visit", return_value=visit):
            with self.assertRaises(LocalCommandReplyUnavailable):
                await native_trade_screen.perform(host, bridge, "guest", visit.character, window.target("close"))
        command.assert_awaited_once_with(native_trade_screen.PRESENCE, visit.area, visit.pawn, "c" * 32,
                                         "stock connection", "close", "barter", "6", timeout=.5, update_status=False)

    async def test_resident_sale_removes_only_the_confirmed_backpack_row(self):
        session, epoch, save = ("a" * 32, "b" * 32, "c" * 32)
        area, actor = GUNSMITH, MERCHANTS[GUNSMITH]
        pawn, guid = "stock guest", "D" * 32
        visit = (session, epoch, area, pawn)
        scope = (session, epoch, 1, area, pawn, actor, save)
        command = AsyncMock()
        client = SimpleNamespace(last_game={"save_scope": save}, bridge=SimpleNamespace(command=command),
                                 stock_interaction_scope=Mock(return_value=visit))
        equipment = {"guid": guid, "class_path": BALL_AMMO, "quantity": 4, "ammo": 4}
        proof = {"state": "sold", "map": area, "actor": actor, "offers": [equipment]}
        view = ShopView()
        await view._project_transfer(client, scope, "sell", guid, {"native_finite_sale": proof})
        command.assert_awaited_once_with(native_shop_view.PROJECT_ITEM, session, epoch, area, save, pawn,
                                         "remove", guid, BALL_AMMO, "4", "4", timeout=3, skip_if_busy=True)
        with self.assertRaisesRegex(ValueError, "did not match the item"):
            await view._project_transfer(client, scope, "sell", "E" * 32, {"native_finite_sale": proof})
        self.assertEqual(command.await_count, 1)

    async def test_guest_retries_pending_cash_trade_only_in_the_original_save(self):
        from tools.silverfish import native_menu_transaction

        visit = "a" * 32, "b" * 32, GUNSMITH, "exact stock guest"
        save = "c" * 32
        receipt = {"native_finite_purchase": {}}
        for stale in (False, True):
            with self.subTest(stale=stale):
                game = {"map": GUNSMITH, "save_scope": save}
                client = SimpleNamespace(last_game=game, stock_interaction_scope=lambda: visit)

                async def send():
                    if request.await_count == 1:
                        if stale:
                            game["save_scope"] = "d" * 32
                        raise ValueError(native_finite_shop.PENDING)
                    return receipt

                request = AsyncMock(side_effect=send)
                if stale:
                    with self.assertRaisesRegex(RuntimeError, "belongs to another visit"):
                        await native_menu_transaction.request(client, visit, save, request, pending=native_finite_shop.PENDING)
                    request.assert_awaited_once()
                else:
                    result = await native_menu_transaction.request(client, visit, save, request, pending=native_finite_shop.PENDING)
                    self.assertEqual(result, receipt)
                    self.assertEqual(request.await_count, 2)

    async def test_take_ammo_refusal_only_restores_rounds_in_the_original_save(self):
        session, epoch, save = "a" * 32, "b" * 32, "c" * 32
        area, actor = GUNSMITH, MERCHANTS[GUNSMITH]
        pawn, guid, ammo_guid = "stock guest", "D" * 32, "E" * 32
        visit = session, epoch, area, pawn
        scope = session, epoch, 1, area, pawn, actor, save
        event = (2, 1, "unload", area, pawn, actor, guid, "4")
        for replaced in (False, True):
            with self.subTest(replaced=replaced):
                game = {"map": area, "save_scope": save, "native_resident_guest_status": True,
                        "pawns": {"local": {"name": pawn}},
                        "native_shop_view": dict(stock=True, state="unloading", sequence=1, map=area,
                                                 pawn=pawn, actor=actor, guid=guid, rounds=4),
                        "native_shop_view_request": dict(sequence=1, map=area, pawn=pawn, actor=actor, pending_event=2)}
                weapon = "/Game/Classes/Items/Weapons/Wep_RustyPistol.Wep_RustyPistol_C"
                command = AsyncMock(return_value={"new_guid": ammo_guid, "weapon_class": weapon, "class_path": BALL_AMMO})
                client = SimpleNamespace(host_session=session, zone_epoch=epoch, last_game=game, stopping=False,
                                         bridge=SimpleNamespace(command=command, input_namespace=uuid.NAMESPACE_OID,
                                                                resident_personal_input_pending=lambda: False),
                                         guest_personal_actions=SimpleNamespace(pending=[]),
                                         stock_interaction_scope=lambda: visit, control=Mock())

                async def refuse(*_args):
                    if replaced:
                        client.last_game = {**game, "save_scope": "f" * 32}
                    raise ValueError("native_take_ammo_row_changed")

                client.gameplay_action = AsyncMock(side_effect=refuse)
                view = ShopView()
                view.rendered = (scope, {})
                with patch.object(view, "_finish_unload", new_callable=AsyncMock):
                    await view.sync(client, True, events=[event])
                client.gameplay_action.assert_awaited_once()
                expected = [(native_inventory.TAKE_AMMO_LOCAL, session, epoch, area, save, pawn, guid, "4")]
                if not replaced:
                    expected.append((native_shop_view.PROJECT_ITEM, session, epoch, area, save, pawn,
                                     "restore-ammo", guid, weapon, "4", ammo_guid, BALL_AMMO))
                self.assertEqual([call.args for call in command.await_args_list], expected)

    def ammo_purchase(self):
        session, epoch, save = "a" * 32, "b" * 32, "c" * 32
        area, pawn, guid = native_finite_shop.SCAV_BAR, "stock guest", "D" * 32
        actor = MERCHANTS[area]
        screen = dict(sequence=1, map=area, pawn=pawn, actor=actor)
        game = dict(map=area, save_scope=save, native_resident_guest_status=True,
                    pawns={"local": {"name": pawn}},
                    native_shop_view=dict(screen, stock=True, state="buying", guid=guid, price=15),
                    native_shop_view_request=dict(screen, pending_event=2, render_event=1))
        event = (2, 1, "buy", area, pawn, actor, guid, "15/4")
        bridge = SimpleNamespace(command=AsyncMock(), input_namespace=uuid.NAMESPACE_OID)
        client = SimpleNamespace(host_session=session, zone_epoch=epoch, last_game=game, stopping=False,
                                 bridge=bridge, gameplay={}, control=Mock(), gameplay_action=AsyncMock(),
                                 stock_interaction_scope=lambda: (session, epoch, area, pawn))
        view = ShopView()
        view.rendered = ((session, epoch, 1, area, pawn, actor, save), {guid: 750})
        return view, client, event

    async def test_refused_ammo_purchase_refreshes_the_counter_without_resubmitting_or_granting_ammo(self):
        for reason in ("shop_commit_readback_failed_rolled_back", "shop_purchase_reputation_unqualified",
                       "shop_skinflint_effect_unavailable", "shop_purchase_row_unavailable",
                       "shop_guest_backpack_unavailable", "shop_inventory_guid_conflict",
                       "shop_shelf_transfer_guid_unavailable", "shop_quantity_unavailable"):
            with self.subTest(reason=reason):
                view, client, event = self.ammo_purchase()
                _, _, _, area, pawn, actor, guid, _ = event
                refusal = "finite_shop_refused_" + reason
                row = dict(guid=guid, class_path=BALL_AMMO, source="limited", ammo=200, weight=1.0,
                           never_drop=False, value=600, markup=1.25, price=750)
                listing = dict(map=area, actor=actor, count=1, offers=[row], wallet_after=900, stock_revision=7)
                client.gameplay_action.side_effect = [ValueError(refusal), {"native_finite_shop": listing}]
                screen = dict(sequence=1, map=area, pawn=pawn, actor=actor)
                client.bridge.command.return_value = {
                    native_shop_view.REPLY: True, "map": area,
                    "native_shop_view": dict(screen, state="ready", stock=True, visible=1, wallet=900),
                    "native_shop_view_request": dict(screen, pending_event=0, render_event=2),
                }
                await view.sync(client, True, events=[event])
                self.assertEqual([call.args[0] for call in client.gameplay_action.await_args_list],
                                 ["native-finite-shop-buy", "native-finite-shop-list"])
                client.bridge.command.assert_awaited_once()
                self.assertEqual(client.bridge.command.await_args.args,
                                 (native_shop_view.RENDER_STOCK, "1", "2", area, actor, "900", "1"))
                self.assertEqual(client.last_game["native_shop_view"]["state"], "ready")
                self.assertEqual(view.stock_revision, 7)
                self.assertEqual(view.rendered[1], {guid: 750})
                refused = client.control.event.call_args_list[0]
                self.assertEqual(refused.args, ("native_shop_view_trade_refused",))
                self.assertEqual(refused.kwargs, dict(operation_id=client.gameplay_action.await_args_list[0].args[1],
                                 reason=refusal, action="buy", map=area, merchant=actor, guid=guid, quote="15/4"))

    async def test_unsubmitted_split_purchase_and_refresh_retry_only_the_original_requests(self):
        view, client, event = self.ammo_purchase()
        _, _, _, area, pawn, actor, guid, _ = event
        moved = "E" * 32
        item = dict(guid=moved, class_path=BALL_AMMO, quantity=4, ammo=4)
        purchase = dict(state="purchased", map=area, actor=actor, offer_guid=guid, offers=[item],
                        inventory_row=dict(item, text="(Exact=Four)"), requested_quantity=4)
        catalog = dict(map=area, actor=actor, count=0, offers=[], wallet_after=885, stock_revision=8)
        client.gameplay_action.side_effect = [
            ValueError("finite_shop_refused_bridge_busy"), {"native_finite_purchase": purchase},
            ValueError("finite_shop_refused_bridge_busy"), {"native_finite_shop": catalog},
        ]
        view._render_stock = AsyncMock()
        await view.sync(client, True, events=[event])
        first, bought, read, refreshed = client.gameplay_action.await_args_list
        self.assertEqual((first, read), (bought, refreshed))
        self.assertEqual((first.args[0], first.args[2]), ("native-finite-shop-buy", f"{guid}@15/4"))
        self.assertEqual(read.args[0], "native-finite-shop-list")
        self.assertEqual(first.kwargs, {"merchant": actor, "screen": 1})
        self.assertEqual(read.kwargs, first.kwargs)
        client.bridge.command.assert_awaited_once_with(
            native_shop_view.PROJECT_ITEM, client.host_session, client.zone_epoch, area,
            client.last_game["save_scope"], pawn, "receive", moved, BALL_AMMO, "4", "4", "(Exact=Four)",
            timeout=3, skip_if_busy=True)
        view._render_stock.assert_awaited_once()
        self.assertEqual(view._render_stock.await_args.args[-3:], (885, [], 8))

    async def test_persistent_bridge_contention_returns_to_browsing_after_one_purchase_retry(self):
        view, client, event = self.ammo_purchase()
        catalog = dict(map=event[3], actor=event[5], count=0, offers=[], wallet_after=900, stock_revision=7)
        client.gameplay_action.side_effect = [
            ValueError("finite_shop_refused_bridge_busy"), ValueError("finite_shop_refused_bridge_busy"),
            {"native_finite_shop": catalog},
        ]
        view._render_stock = AsyncMock()
        await view.sync(client, True, events=[event])
        first, retry, read = client.gameplay_action.await_args_list
        self.assertEqual(first, retry)
        self.assertEqual((first.args[0], read.args[0]), ("native-finite-shop-buy", "native-finite-shop-list"))
        client.bridge.command.assert_not_awaited()
        view._render_stock.assert_awaited_once()

    async def test_unsubmitted_purchase_does_not_retry_after_closing_or_replacing_the_selection(self):
        for change in ("close", "event", "save"):
            with self.subTest(change=change):
                view, client, event = self.ammo_purchase()

                async def replace(*args, **kwargs):
                    if change == "close":
                        client.last_game["native_shop_view"]["state"] = "closed"
                    elif change == "event":
                        client.last_game["native_shop_view_request"]["pending_event"] += 1
                    else:
                        client.last_game["save_scope"] = "f" * 32
                    raise ValueError("finite_shop_refused_bridge_busy")

                client.gameplay_action.side_effect = replace
                await view.sync(client, True, events=[event])
                client.gameplay_action.assert_awaited_once()
                client.bridge.command.assert_not_awaited()

    async def test_purchase_with_unverified_restore_or_lost_scope_still_closes_the_shop(self):
        for reason in ("mutation_unverified_shop_restore", "finite_shop_refused_trade_scope",
                       "finite_shop_refused_shop_guest_outside_stock_reach"):
            with self.subTest(reason=reason):
                view, client, event = self.ammo_purchase()
                client.gameplay_action.side_effect = ValueError(reason)
                await view.sync(client, True, events=[event])
                client.gameplay_action.assert_awaited_once()
                client.bridge.command.assert_awaited_once_with(
                    native_shop_view.UNAVAILABLE, "1", "2", event[3], timeout=2)

    async def test_committed_purchase_recovers_when_the_link_drops_and_the_shop_closes(self):
        session, epoch, save = "a" * 32, "b" * 32, "c" * 32
        area, actor = GUNSMITH, MERCHANTS[GUNSMITH]
        pawn, guid = "stock guest", "D" * 32
        visit = session, epoch, area, pawn
        scope = session, epoch, 1, area, pawn, actor, save
        event = (2, 1, "buy", area, pawn, actor, guid, "20")
        frame = {"map": area, "save_scope": save, "native_resident_guest_status": True,
                 "pawns": {"local": {"name": pawn}}}
        game = {**frame, "native_shop_view": dict(stock=True, state="buying", sequence=1,
                 map=area, pawn=pawn, actor=actor, guid=guid, price=20),
                "native_shop_view_request": dict(sequence=1, map=area, pawn=pawn, actor=actor, pending_event=2)}
        item = {"guid": guid, "class_path": BALL_AMMO, "quantity": 4, "ammo": 4}
        receipt = {"native_finite_purchase": {"state": "purchased", "map": area, "actor": actor,
                   "offers": [item], "inventory_row": dict(item, text="(Exact=Four)")}}
        dropped = asyncio.Event()
        request = AsyncMock()
        command = AsyncMock()
        client = SimpleNamespace(host_session=session, zone_epoch=epoch, last_game=game, stopping=False,
                                 bridge=SimpleNamespace(command=command, input_namespace=uuid.NAMESPACE_OID,
                                                        native_shop_view_requests=Mock(return_value=[event])),
                                 stock_interaction_scope=Mock(return_value=visit), control=Mock(),
                                 native_bound_visit_scope=lambda: (save, session, epoch, pawn), gameplay_action=request)

        async def purchase(*_args, **_kwargs):
            if not dropped.is_set():
                client.stock_interaction_scope.return_value = None
                client.last_game = frame
                dropped.set()
                raise ActionTimeout("purchase reply lost")
            if request.await_count == 2:
                raise ActionTimeout("first receipt replay reply lost")
            if request.await_count == 3:
                raise ValueError(native_finite_shop.PENDING)
            return receipt

        request.side_effect = purchase
        view = ShopView()
        self.addAsyncCleanup(view.close)
        view.rendered = (scope, {guid: 20})
        await view.poll(client, True)
        await asyncio.wait_for(dropped.wait(), 1)
        client.bridge.native_shop_view_requests.return_value = []
        await view.poll(client, False)
        request.assert_awaited_once()
        command.assert_not_awaited()
        self.assertEqual(view.pending_window(client, visit), native_trade_screen.Window(visit, "shop", 1, save))
        self.assertTrue(view.mutation_pending(client, visit))
        client.stock_interaction_scope.return_value = visit
        await asyncio.wait_for(view.task, 2)
        self.assertEqual(request.await_args_list, [request.await_args] * 4)
        command.assert_awaited_once_with(native_shop_view.PROJECT_ITEM, session, epoch, area, save,
                                         pawn, "receive", guid, BALL_AMMO, "4", "4", "(Exact=Four)", timeout=3,
                                         skip_if_busy=True)
        self.assertFalse(view.mutation_pending(client, visit))

    async def test_committed_trade_retries_only_the_same_local_inventory_update(self):
        session, epoch, save = ("a" * 32, "b" * 32, "c" * 32)
        area, actor = GUNSMITH, MERCHANTS[GUNSMITH]
        pawn, guid = "stock guest", "D" * 32
        visit = (session, epoch, area, pawn)
        scope = (session, epoch, 1, area, pawn, actor, save)
        event = (2, 1, "buy", area, pawn, actor, guid, "20")
        game = {"map": area, "save_scope": save, "native_resident_guest_status": True,
                "pawns": {"local": {"name": pawn}},
                "native_shop_view": dict(stock=True, state="buying", sequence=1, map=area, pawn=pawn, actor=actor,
                                         guid=guid, price=20),
                "native_shop_view_request": dict(sequence=1, map=area, pawn=pawn, actor=actor, pending_event=2)}
        item = {"guid": guid, "class_path": BALL_AMMO, "quantity": 4, "ammo": 4}
        report = {"native_finite_purchase": {"state": "purchased", "map": area, "actor": actor, "offers": [item],
                                             "inventory_row": dict(item, text="(Exact=Four)")}}
        for error in (LocalCommandNotSubmitted, LocalCommandReplyUnavailable, TimeoutError):
            with self.subTest(error=error):
                command = AsyncMock(side_effect=[error("local update reply failed") for _ in range(3)] +
                                                [{"guid": guid}])
                client = SimpleNamespace(host_session=session, zone_epoch=epoch, last_game=game, stopping=False,
                                         bridge=SimpleNamespace(command=command, input_namespace=uuid.NAMESPACE_OID),
                                         stock_interaction_scope=Mock(return_value=visit), control=Mock(),
                                         gameplay_action=AsyncMock(return_value=report))
                view = ShopView()
                view.rendered = (scope, {guid: 20})
                with patch.object(view, "_render", new_callable=AsyncMock) as render:
                    await view.sync(client, True, events=[event])
                client.gameplay_action.assert_awaited_once()
                self.assertEqual(client.gameplay_action.await_args.args[0], "native-finite-shop-buy")
                render.assert_awaited_once()
                self.assertEqual(command.await_args_list, [command.await_args] * 4)
                self.assertEqual(command.await_args.args, (native_shop_view.PROJECT_ITEM, session, epoch, area, save,
                                                         pawn, "receive", guid, BALL_AMMO, "4", "4", "(Exact=Four)"))

    async def test_committed_trade_does_not_retry_into_a_replaced_save(self):
        session, epoch, save = ("a" * 32, "b" * 32, "c" * 32)
        area, actor = GUNSMITH, MERCHANTS[GUNSMITH]
        pawn, guid = "stock guest", "D" * 32
        visit = (session, epoch, area, pawn)
        scope = (session, epoch, 1, area, pawn, actor, save)
        game = {"save_scope": save}

        async def replace_save(*args, **kwargs):
            game["save_scope"] = "e" * 32
            raise LocalCommandReplyUnavailable("local update reply failed")

        command = AsyncMock(side_effect=replace_save)
        client = SimpleNamespace(last_game=game, bridge=SimpleNamespace(command=command),
                                 stock_interaction_scope=Mock(return_value=visit))
        with self.assertRaisesRegex(RuntimeError, "belongs to another visit"):
            await ShopView()._project_item(client, scope, "remove", guid, BALL_AMMO, 4, "4")
        self.assertEqual(command.await_count, 1)

    async def test_partial_sale_replays_the_exact_portion_and_projects_the_original_remainder(self):
        session, epoch, save = ("a" * 32, "b" * 32, "c" * 32)
        area, actor = GUNSMITH, MERCHANTS[GUNSMITH]
        pawn, guid, sold = "stock guest", "D" * 32, "E" * 32
        row = {"guid": guid, "class_path": BALL_AMMO, "source": "backpack", "stackable": True,
               "quantity": 10, "ammo": 10, "value": 30, "price": 30}
        quote = {"state": "sale-quote", "map": area, "actor": actor, "pawn": pawn, "count": 1,
                 "wallet_before": 100, "wallet_after": 100, "merchant_cash_before": 80, "merchant_cash_after": 80,
                 "offers": [row]}
        remainder = {"guid": guid, "class_path": BALL_AMMO, "text": "(Exact=Six)"}
        filed = dict(quote, state="sold", wallet_after=112, merchant_cash_after=68, inventory_remainder=remainder,
                     offers=[dict(row, guid=sold, quantity=4, ammo=4, value=12, price=12)])
        game = {"state": "hosting", "map": area, "save_scope": save, "native_guest_save_retention": True,
                "native_wallet": 100, native_finite_shop.STOCK_REVISION: {actor: 4}}
        host = SimpleNamespace(native_guest=True, native_zones=True, native_profile=object(), resident_native_host=True,
                               stopping=False, transitioning=False, native_checkpoint_unsafe=False, last_game=game,
                               last_seen=time.monotonic(), zone_epoch=epoch, control=Mock(), checkpoint_native=AsyncMock(),
                               native_pickup=Mock(), pending_guest_saves={"guest": (pawn,)},
                               native_recipients=lambda: {"guest": {"pawn": pawn, "connected": True}},
                               party=party.load_party(None))
        host.party["players"]["guest"] = {"downed": False}
        inspected = dict(game, native_finite_shop=quote)
        settled = dict(game, native_finite_shop=filed, native_wallet=112, **{native_finite_shop.REPLY: True,
                       native_finite_shop.STOCK_REVISION: {actor: 5}})
        bridge = SimpleNamespace(local_bridge=object(), command=AsyncMock(side_effect=[
            inspected, LocalCommandNotSubmitted("game did not claim trade"),
            inspected, LocalCommandReplyUnavailable("trade reply changed"), settled,
        ]))
        args = host, bridge, "guest", "native-finite-shop-sell"
        with self.assertRaisesRegex(party.RuleError, "finite_shop_refused_bridge_busy"):
            await native_finite_shop.perform(*args, f"{guid}@12/4", session, merchant=actor)
        self.assertFalse(host.native_checkpoint_unsafe or host.stopping)
        self.assertFalse(host.party["receipts"])
        result = await native_finite_shop.perform(*args, f"{guid}@12/4", session, merchant=actor)
        self.assertEqual(await native_finite_shop.perform(*args, f"{guid}@12/4", session, merchant=actor), result)
        self.assertEqual(bridge.command.await_count, 5)
        applied, recovered = bridge.command.await_args_list[-2:]
        self.assertEqual(applied.args, ("native-finite-shop-sell", pawn, guid, "4", "12", "100", actor))
        self.assertEqual(recovered.args, (native_finite_shop.RECOVER, *applied.args))
        self.assertEqual(recovered.kwargs["command_id"], applied.kwargs["command_id"])
        self.assertFalse(host.native_checkpoint_unsafe or host.stopping)
        host.checkpoint_native.assert_not_awaited()
        self.assertEqual(result["native_finite_sale"]["remaining_quantity"], 6)
        self.assertEqual(host.party["economy"]["wallet"], 112)
        self.assertEqual(host.last_game["native_wallet"], 112)
        self.assertEqual(host.last_game[native_finite_shop.STOCK_REVISION], {actor: 5})
        with self.assertRaisesRegex(party.RuleError, "operation_id_conflict"):
            await native_finite_shop.perform(*args, f"{guid}@12/3", session, merchant=actor)

        command = AsyncMock()
        client = SimpleNamespace(last_game={"save_scope": save}, bridge=SimpleNamespace(command=command),
                                 stock_interaction_scope=Mock(return_value=(session, epoch, area, pawn)))
        scope = (session, epoch, 1, area, pawn, actor, save)
        view = ShopView()
        await view._project_transfer(client, scope, "sell", guid, result)
        command.assert_awaited_once_with(native_shop_view.PROJECT_ITEM, session, epoch, area, save, pawn,
                                         "reduce", guid, BALL_AMMO, "4", "10", remainder["text"], timeout=3,
                                         skip_if_busy=True)

    def test_resident_item_reply_is_bound_to_visit_and_guid(self):
        fields = ("a" * 32, native_shop_view.PROJECT_ITEM, "b" * 32, "c" * 32, GUNSMITH,
                  "d" * 32, "stock guest", "remove", "E" * 32, BALL_AMMO, "4", "4")
        row = (native_shop_view.ITEM_REPLY, "1", fields[0], *fields[2:9], "accepted", "-")
        self.assertEqual(native_shop_view.parse_item_reply("\t".join(row) + "\n", fields), {"guid": fields[8]})
        for index, value in ((4, "f" * 32), (9, "F" * 32)):
            wrong = (*row[:index], value, *row[index + 1:])
            with self.assertRaisesRegex(RuntimeError, "did not match the visit and item"):
                native_shop_view.parse_item_reply("\t".join(wrong) + "\n", fields)

    async def test_stock_catalog_uses_one_bounded_bridge_command(self):
        bridge = runtime.Bridge(Path("unused"), None)
        actor = MERCHANTS[GUNSMITH]
        arguments = (native_shop_view.RENDER_STOCK, "1", "2", GUNSMITH, actor, "500", "80")
        body = (b"x" * 450 + b"\n") * 80

        async def command(request, timeout):
            header, _, catalog = request.partition(b"\n")
            nonce, *fields = header.decode("ascii").split("\t")
            self.assertEqual((tuple(fields), catalog, timeout), (arguments, body, 5))
            return (f"schema\t1\nseq\t1\nsession\tclient\tconnected\t{GUNSMITH}\t1\t1\n"
                    f"ack\t{nonce}\taccepted\tverified stock shop screen\n")

        bridge.local_bridge = SimpleNamespace(command=AsyncMock(side_effect=command))
        with patch.object(runtime, "write_text") as write:
            await bridge.command(*arguments, catalog_body=body, timeout=5)
            for invalid in (None, "rows", b"missing newline", b"\r\n", b"x" * 90000 + b"\n"):
                with self.assertRaisesRegex(ValueError, "Invalid stock merchant catalog"):
                    await bridge.command(*arguments, catalog_body=invalid)
            write.assert_not_called()
        bridge.local_bridge.command.assert_awaited_once()

        bridge.local_bridge = None
        bridge.wait_for = AsyncMock(return_value={"ack": {"result": "accepted"}})
        with patch.object(runtime, "write_text") as write:
            await bridge.command(*arguments, catalog_body=body)
            write.assert_called_once()
            path, request = write.call_args.args
            header, _, catalog = request.partition("\n")
            self.assertEqual((path, tuple(header.split("\t")[1:]), catalog.encode("ascii")),
                             (bridge.directory / "command.tsv", arguments, body))

    async def test_open_stock_screen_refreshes_when_stock_changes_without_wallet_change(self):
        actor, pawn = MERCHANTS[GUNSMITH], "exact stock guest"
        guid = "A" * 32
        row = {"guid": guid, "quantity": 200, "price": 100, "class_path": BALL_AMMO}
        game = {"stock": True, "state": "ready", "sequence": 1, "map": GUNSMITH,
                "actor": actor, "pawn": pawn, "wallet": 500}
        bridge = SimpleNamespace(command=AsyncMock(return_value={"native_shop_view": game}))
        reading = asyncio.Event()

        async def query(*_args):
            await reading.wait()
            return {"native_finite_shop": {"map": GUNSMITH, "actor": actor, "wallet_after": 500,
                                           "count": 0, "offers": []}}

        client = SimpleNamespace(bridge=bridge, last_game={}, gameplay={"shared_wallet": 500},
                                 gameplay_action=AsyncMock(side_effect=query))
        view = ShopView()
        epoch = ("host", "visit")
        view.stock_catalog = ((*epoch, 1, GUNSMITH, pawn, actor, None), 500, [row])
        await view._sync_stock(client, epoch, game, 10.0)
        self.assertFalse(view.stock_poll.done())
        await view._sync_stock(client, epoch, game, 10.1)
        bridge.command.assert_not_awaited()
        reading.set()
        await view.stock_poll
        await view._sync_stock(client, epoch, game, 10.2)
        client.gameplay_action.assert_awaited_once()
        bridge.command.assert_awaited_once_with("native-shop-view-refresh-stock", "1", GUNSMITH, timeout=2)

    async def test_authoritative_revision_retries_but_only_for_the_active_merchant_and_visit(self):
        area = native_finite_shop.OBSERVATORY
        actor, regular = native_finite_shop.CASTAWAY_ACTOR, MERCHANTS[area]
        pawn = "exact stock guest"
        epoch = ("session", "current")
        base = {"stock": True, "state": "ready", "sequence": 1, "map": area,
                "actor": actor, "pawn": pawn, "wallet": 500}
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[
            {"ack": {"message": "stock shop refresh deferred"}, "native_shop_view": base},
            {"ack": {"message": "stock shop refresh queued"}, "native_shop_view": dict(base, state="pending")},
        ]))
        key = native_finite_shop.STOCK_REVISION
        revision = {"map": area, "epoch": epoch[1], "revisions": {actor: 8, regular: 9}}
        gameplay = {"shared_wallet": 500, key: dict(revision, epoch="previous")}
        client = SimpleNamespace(bridge=bridge, last_game={}, gameplay=gameplay, gameplay_action=AsyncMock())
        view = ShopView()
        view.stock_catalog = ((*epoch, 1, area, pawn, actor, None), 500, [])
        view.stock_poll_after = 60
        view.stock_revision = 7

        await view._sync_stock(client, epoch, base, 10.0)
        gameplay[key] = dict(revision, revisions={actor: 7, regular: 9})
        await view._sync_stock(client, epoch, base, 10.1)
        bridge.command.assert_not_awaited()
        gameplay[key] = revision
        await view._sync_stock(client, epoch, base, 10.1)
        self.assertTrue(view.stock_refresh_needed)
        bridge.command.assert_awaited_once_with("native-shop-view-refresh-stock", "1", area, timeout=2)
        await view._sync_stock(client, epoch, base, 10.3)
        self.assertEqual(bridge.command.await_count, 1)
        # A dirty result must survive a deferred native refresh and a snapshot gap.
        del gameplay[native_finite_shop.STOCK_REVISION]
        await view._sync_stock(client, epoch, base, 10.9)
        self.assertFalse(view.stock_refresh_needed)
        self.assertEqual(bridge.command.await_count, 2)
        self.assertEqual(client.last_game["native_shop_view"]["state"], "pending")
        client.gameplay_action.assert_not_awaited()

    async def test_catalog_opened_before_revision_stops_polling_when_stock_is_unchanged(self):
        area = native_finite_shop.OBSERVATORY
        actor, pawn = native_finite_shop.CASTAWAY_ACTOR, "exact stock guest"
        epoch = ("host", "visit")
        game = {"stock": True, "state": "ready", "sequence": 1, "map": area,
                "actor": actor, "pawn": pawn, "wallet": 500}
        listing = {"map": area, "actor": actor, "wallet_after": 500, "count": 0, "offers": [], "stock_revision": 3}
        key = native_finite_shop.STOCK_REVISION
        client = SimpleNamespace(
            bridge=SimpleNamespace(command=AsyncMock()),
            last_game={}, gameplay={key: {"map": area, "epoch": epoch[1], "revisions": {actor: 3}}},
            gameplay_action=AsyncMock(return_value={"native_finite_shop": listing}),
        )
        view = ShopView()
        view.stock_catalog = ((*epoch, 1, area, pawn, actor, None), 500, [])

        await view._sync_stock(client, epoch, game, 10.0)
        await view.stock_poll
        await view._sync_stock(client, epoch, game, 15.0)
        self.assertEqual(view.stock_revision, 3)
        self.assertIsNone(view.stock_poll)
        client.gameplay_action.assert_awaited_once()
        client.bridge.command.assert_not_awaited()

    def test_host_bridge_keeps_both_observatory_counter_revisions(self):
        area = native_finite_shop.OBSERVATORY
        regular, castaway = MERCHANTS[area], native_finite_shop.CASTAWAY_ACTOR
        bridge = runtime.Bridge(Path("unused"), None)
        header = f"schema\t1\nseq\t1\nsession\thost\thosting\t{area}\t1\t0\n"
        rows = [f"native-finite-shop-stock-revision\t{area}\t{actor}\t{revision}\n"
                for actor, revision in ((regular, 4), (castaway, 6))]
        report = bridge._parse_status(header + "".join(rows))
        self.assertEqual(report[native_finite_shop.STOCK_REVISION], {regular: 4, castaway: 6})
        self.assertIsNone(bridge._parse_status(header + rows[0] + rows[0]))
        self.assertIn("Duplicate stock merchant revision", bridge.status_error)

    def test_merchant_revision_requires_exact_host_actor_and_positive_bounded_sequence(self):
        fields = ["native-finite-shop-stock-revision", GUNSMITH, MERCHANTS[GUNSMITH], "1"]
        self.assertEqual(native_finite_shop.parse_stock_revision(fields, "hosting", GUNSMITH),
                         {"map": GUNSMITH, "actor": MERCHANTS[GUNSMITH], "revision": 1})
        for value in ("0", str(2**53), "١", "-1"):
            with self.subTest(value=value), self.assertRaisesRegex(ValueError, "merchant revision"):
                native_finite_shop.parse_stock_revision([*fields[:3], value], "hosting", GUNSMITH)
        with self.assertRaisesRegex(ValueError, "merchant revision"):
            native_finite_shop.parse_stock_revision(fields, "connected", GUNSMITH)
        with self.assertRaisesRegex(ValueError, "merchant revision"):
            native_finite_shop.parse_stock_revision(fields, "hosting", native_finite_shop.OBSERVATORY)

    def test_scientist_display_accepts_complete_authority_catalog_with_purchase_validation(self):
        from tools.silverfish.native_finite_shop import SCIENTIST_SHOP

        pawn = "exact stock guest"
        other = {"guid": "D" * 32, "quantity": 3, "value": 9, "price": 12, "class_path": BALL_AMMO, "source": "shelf"}
        report = {"map": SCIENTIST_SHOP, "pawn": pawn, "actor": MERCHANTS[SCIENTIST_SHOP], "state": "listed",
                  "wallet_before": 500, "wallet_after": 500, "merchant_cash_before": 100, "merchant_cash_after": 100,
                  "count": 1, "offers": [other]}
        snapshot = {"state": "hosting", "map": SCIENTIST_SHOP, "native_finite_shop": report}
        self.assertEqual(matching_report(snapshot, SCIENTIST_SHOP, pawn, "listed", guest=True), report)
        del other["source"]
        with self.assertRaisesRegex(RuntimeError, "invalid stock offer"):
            matching_report(snapshot, SCIENTIST_SHOP, pawn, "listed", guest=True)
        other["source"] = "shelf"
        report["state"] = "purchased"
        with self.assertRaisesRegex(RuntimeError, "exact qualified stock offer"):
            matching_report(snapshot, SCIENTIST_SHOP, pawn, "purchased", guest=True)
        self.assertEqual(matching_report(snapshot, SCIENTIST_SHOP, pawn, "purchased", guest=True, resident=True), report)

    async def test_reusable_observatory_shelf_requires_fresh_exact_inventory_guid(self):
        area = native_finite_shop.OBSERVATORY
        guid, minted, pawn = "A" * 32, "B" * 32, "exact stock guest"
        item = {"guid": guid, "source": "shelf", "class_path": "/GuestItems/Supplies/Tonic.Tonic_C",
                "price": 50, "quantity": 10, "value": 25}
        game = {"state": "hosting", "map": area}
        listing = {"map": area, "pawn": pawn, "actor": MERCHANTS[area], "state": "listed",
                   "wallet_before": 100, "wallet_after": 100, "merchant_cash_before": 25, "merchant_cash_after": 25,
                   "count": 1, "offers": [item]}
        for received in (guid, minted):
            with self.subTest(received=received):
                chosen = dict(item, guid=received)
                bought = dict(listing, state="purchased", wallet_after=50, merchant_cash_after=75, offers=[chosen])
                host = SimpleNamespace(native_guest=True, native_zones=True, native_profile=object(),
                                       stopping=False, transitioning=False, native_checkpoint_unsafe=False,
                                       last_game=game, last_seen=time.monotonic(), control=Mock(), checkpoint_native=AsyncMock(),
                                       native_recipients=lambda: {"guest": {"pawn": pawn, "connected": True}},
                                       party=party.load_party(None))
                host.party["players"]["guest"] = {"downed": False}
                bridge = SimpleNamespace(command=AsyncMock(side_effect=[
                    dict(game, native_finite_shop=listing), dict(game, native_finite_shop=bought),
                ]))
                operation = native_finite_shop.perform(host, bridge, "guest", "native-finite-shop-buy",
                                                       f"{guid}@50", "a" * 32)
                if received == guid:
                    with self.assertRaisesRegex(RuntimeError, "GUID already in stock"):
                        await operation
                    self.assertTrue(host.stopping)
                    self.assertFalse(host.party["receipts"])
                else:
                    result = (await operation)["native_finite_purchase"]
                    self.assertEqual((result["offer_guid"], result["stock_source"], result["offers"]),
                                     (guid, "stock_shelf", [chosen]))
                    self.assertFalse(host.native_checkpoint_unsafe)
                    self.assertEqual(host.checkpoint_native.await_args.kwargs["require_guest_frames"], frozenset({"guest"}))

    async def test_unverified_resident_purchase_recovers_without_stopping_host(self):
        epoch, save = "a" * 32, "b" * 32
        guid, minted, pawn = "C" * 32, "D" * 32, "guest pawn"
        actor = MERCHANTS[GUNSMITH]
        other = f"Shop_BP_C {GUNSMITH}.Shop_Gunsmith_P:PersistentLevel.Shop_BP_C_2"
        game = {"state": "hosting", "map": GUNSMITH, "save_scope": save, "native_guest_save_retention": True,
                "native_wallet": 100, native_finite_shop.STOCK_REVISION: {actor: 9, other: 4}}
        item = {"guid": guid, "source": "shelf", "class_path": BALL_AMMO, "price": 20, "quantity": 4, "value": 12}
        listing = {"map": GUNSMITH, "pawn": pawn, "actor": actor, "state": "listed",
                   "wallet_before": 100, "wallet_after": 100, "merchant_cash_before": 25,
                   "merchant_cash_after": 25, "count": 1, "offers": [item]}
        purchased = dict(listing, state="purchased", wallet_after=80, merchant_cash_after=45,
                         offers=[dict(item, guid=minted)],
                         inventory_row={"guid": minted, "class_path": BALL_AMMO, "text": "(Exact=Four)"})
        incomplete = dict(game, native_finite_shop=dict(purchased, wallet_after=79),
                          native_wallet=80, **{native_finite_shop.REPLY: True})
        recovered = dict(incomplete, native_wallet=125, native_finite_shop=purchased,
                         **{native_finite_shop.STOCK_REVISION: {actor: 8}})
        host = SimpleNamespace(native_guest=True, native_zones=True, native_profile=object(), resident_native_host=True,
                               stopping=False, transitioning=False, native_checkpoint_unsafe=False,
                               last_game=game, last_seen=time.monotonic(), zone_epoch=epoch, control=Mock(),
                               checkpoint_native=AsyncMock(), pending_shop_trade=None,
                               native_recipients=lambda: {"guest": {"pawn": pawn, "connected": True}},
                               pending_guest_saves={"guest": (pawn,)}, party=party.load_party(None))
        host.party["players"]["guest"] = {"downed": False}
        host.party["players"]["observer"] = {"downed": False}
        host.party["economy"]["wallet"] = 100
        observer_pawn, next_guid = "other guest pawn", "F" * 32
        next_listing = dict(listing, pawn=observer_pawn, wallet_before=125, wallet_after=125,
                            merchant_cash_before=45, merchant_cash_after=45,
                            offers=[dict(item, guid=next_guid, source="limited")])
        next_stock = dict(game, native_finite_shop=next_listing, **{native_finite_shop.REPLY: True,
                          native_finite_shop.STOCK_REVISION: {actor: 9}})
        bridge = SimpleNamespace(local_bridge=object(), command=AsyncMock(side_effect=[
            dict(game, native_finite_shop=listing), incomplete, incomplete, recovered, next_stock,
        ]))
        args = host, bridge, "guest", "native-finite-shop-buy", f"{guid}@20"
        for operation in ("e" * 32, "f" * 32):
            with self.assertRaisesRegex(party.RuleError, native_finite_shop.PENDING):
                await native_finite_shop.perform(*args, operation, merchant=actor, screen=1)
        self.assertEqual(bridge.command.await_count, 2)
        self.assertFalse(host.stopping or host.native_checkpoint_unsafe)
        self.assertEqual(host.party["economy"]["wallet"], 100)
        self.assertEqual(host.last_game["native_wallet"], 100)
        self.assertFalse(host.party["receipts"])
        pending = host.pending_shop_trade
        host.party["players"]["guest"]["downed"] = True
        with self.assertRaisesRegex(party.RuleError, native_finite_shop.PENDING):
            await native_finite_shop.perform(*args, "e" * 32, merchant=actor, screen=1)
        with self.assertRaisesRegex(party.RuleError, "^downed$"):
            await native_finite_shop.perform(*args, "f" * 32, merchant=actor, screen=1)
        with self.assertRaisesRegex(party.RuleError, "operation_id_conflict"):
            await native_finite_shop.perform(*args, "e" * 32, merchant=actor, screen=2)
        host.last_game = dict(game, save_scope="1" * 32)
        await native_finite_shop.reconcile(host, bridge)
        self.assertEqual(bridge.command.await_count, 2)
        host.last_game = game
        await native_finite_shop.reconcile(host, bridge)
        self.assertIs(host.pending_shop_trade, pending)
        self.assertFalse(host.stopping)
        recipients = host.native_recipients
        host.native_recipients = lambda: {"observer": {"pawn": observer_pawn, "connected": True}}
        pending.retry_at = 0
        await native_finite_shop.reconcile(host, bridge)
        self.assertIsNone(host.pending_shop_trade)
        self.assertFalse(host.stopping or host.native_checkpoint_unsafe)
        observer = await native_finite_shop.perform(host, bridge, "observer", "native-finite-shop-list", None,
                                                    "b" * 32, merchant=actor, screen=1)
        self.assertEqual(observer["native_finite_shop"], dict(next_listing, stock_revision=9))
        host.native_recipients = recipients
        result = await native_finite_shop.perform(*args, "e" * 32, merchant=actor, screen=1)
        self.assertEqual(result["native_finite_purchase"]["inventory_row"]["guid"], minted)
        self.assertEqual(host.party["economy"]["wallet"], 125)
        self.assertEqual(host.last_game["native_wallet"], 125)
        self.assertEqual(host.last_game[native_finite_shop.STOCK_REVISION], {actor: 9, other: 4})
        self.assertEqual(await native_finite_shop.perform(*args, "e" * 32, merchant=actor, screen=1), result)
        with self.assertRaisesRegex(party.RuleError, "^downed$"):
            await native_finite_shop.perform(*args, "f" * 32, merchant=actor, screen=1)
        with self.assertRaisesRegex(party.RuleError, "^downed$"):
            await native_finite_shop.perform(host, bridge, "guest", "native-finite-shop-list", None,
                                             "f" * 32, merchant=actor, screen=1)
        for changed in ({"zone_epoch": "1" * 32}, {"last_game": dict(game, save_scope="1" * 32)},
                        {"native_recipients": lambda: {"guest": {"pawn": "replacement", "connected": True}}}):
            with patch.multiple(host, **changed), self.assertRaisesRegex(party.RuleError, "operation_id_conflict"):
                await native_finite_shop.perform(*args, "e" * 32, merchant=actor, screen=1)
        _, apply, first_read, second_read, observer_listing = bridge.command.await_args_list
        self.assertEqual(observer_listing.args, ("native-finite-shop-list", observer_pawn, actor, "1"))
        self.assertEqual(first_read.args, second_read.args)
        self.assertEqual(first_read.args, (native_finite_shop.RECOVER, *apply.args))
        self.assertEqual(first_read.kwargs["command_id"], apply.kwargs["command_id"])
        self.assertEqual(second_read.kwargs["command_id"], apply.kwargs["command_id"])
        self.assertEqual(len(host.party["receipts"]["guest"]), 1)
        host.checkpoint_native.assert_not_awaited()

    async def test_exact_stock_quantity_is_charged_and_replayed_once(self):
        guid, moved, pawn = "A" * 32, "B" * 32, "guest pawn"
        actor = MERCHANTS[GUNSMITH]
        game = {"state": "hosting", "map": GUNSMITH, "native_guest_save_retention": True}
        for source, disposition in (("shelf", "stock_shelf"), ("limited", "limited_stock")):
            with self.subTest(source=source):
                row = {"guid": guid, "class_path": BALL_AMMO, "source": source, "stackable": True,
                       "quantity": 200, "ammo": 200, "value": 600, "price": 750, "markup": 1.25}
                listing = {"state": "listed", "map": GUNSMITH, "actor": actor, "pawn": pawn, "count": 1,
                           "wallet_before": 1000, "wallet_after": 1000,
                           "merchant_cash_before": 100, "merchant_cash_after": 100, "offers": [row]}
                purchased = dict(listing, state="purchased", wallet_after=996, merchant_cash_after=104,
                                 offers=[dict(row, guid=moved, quantity=1, ammo=1, value=3, price=4)])
                host = SimpleNamespace(native_guest=True, native_zones=True, native_profile=object(), stopping=False,
                                       transitioning=False, native_checkpoint_unsafe=False, last_game=game,
                                       last_seen=time.monotonic(), control=Mock(), checkpoint_native=AsyncMock(),
                                       pending_guest_saves={"guest": (pawn,)},
                                       native_recipients=lambda: {"guest": {"pawn": pawn, "connected": True}},
                                       party=party.load_party(None))
                host.party["players"]["guest"] = {"downed": False}
                bridge = SimpleNamespace(command=AsyncMock(side_effect=[dict(game, native_finite_shop=listing),
                                                                          dict(game, native_finite_shop=purchased)]))
                target, operation = f"{guid}@4/1", "b" * 32
                args = host, bridge, "guest", "native-finite-shop-buy"
                result = await native_finite_shop.perform(*args, target, operation)
                receipt = result["native_finite_purchase"]
                self.assertEqual((receipt["requested_quantity"], receipt["stock_source"], receipt["wallet_after"]),
                                 (1, disposition, 996))
                self.assertEqual(receipt.get("remaining_quantity"), 199 if source == "limited" else None)
                self.assertEqual(await native_finite_shop.perform(*args, target, operation), result)
                bridge.command.assert_awaited_with("native-finite-shop-buy-quantity", pawn, guid, "1", "4", "1000", timeout=7)
                self.assertEqual(bridge.command.await_count, 2)
                with self.assertRaisesRegex(party.RuleError, "operation_id_conflict"):
                    await native_finite_shop.perform(*args, f"{guid}@4/2", operation)

    def test_quantity_popup_quote_is_bound_to_current_stock_card(self):
        guid = "A" * 32
        scope = ("host", "visit", 1, GUNSMITH, "guest pawn", MERCHANTS[GUNSMITH], None)
        view = ShopView()
        view.rendered = (scope, {guid: 750})
        screen = {"stock": True, "guid": guid, "price": 4}
        view._validate_selection("buy", scope, guid, "4/1", screen)
        for raw in ("4/0", "4/", "4", "5/1", "4/1/2"):
            with self.subTest(raw=raw), self.assertRaises(ValueError):
                view._validate_selection("buy", scope, guid, raw, screen)
        with self.assertRaises(ValueError):
            view._validate_selection("sell", scope, guid, "4/1", screen)
        backpack_guid = "B" * 32
        view._validate_selection("sell", scope, backpack_guid, "4/1", dict(screen, guid=backpack_guid))
        with self.assertRaises(ValueError):
            view._validate_selection("buy", (scope[0], "older visit", *scope[2:]), guid, "4/1", screen)

    async def test_stock_catalog_uses_exact_request_and_passes_every_offer(self):
        actor, pawn = MERCHANTS[GUNSMITH], "Player_FP_C exact guest"
        base = {"sequence": 1, "map": GUNSMITH, "pawn": pawn, "actor": actor}
        game = {"map": GUNSMITH, "pawns": {"local": {"name": pawn}},
                "native_shop_view": {**base, "stock": True, "state": "pending"},
                "native_shop_view_request": {**base, "pending_event": 1}}
        offers = [{"guid": f"{index:032X}", "price": 10 + index} for index in range(1, 13)]
        bridge = SimpleNamespace(native_shop_view_requests=Mock(return_value=[(2, 1, "open", GUNSMITH, pawn, actor, "-", "-")]),
                                 input_namespace=uuid.UUID(int=1))
        client = SimpleNamespace(bridge=bridge, last_game=game, host_session="server", zone_epoch="zone",
                                 stopping=False, control=Mock(), gameplay_action=AsyncMock(return_value={
                                     "native_finite_shop": {"map": GUNSMITH, "actor": actor, "wallet_after": 500,
                                                            "count": len(offers), "offers": offers}}))
        view = ShopView()
        view._render_stock = AsyncMock()
        await view.sync(client, True)
        client.gameplay_action.assert_not_awaited()
        view._render_stock.assert_not_awaited()
        game["native_shop_view_request"]["pending_event"] = 2
        bridge.native_shop_view_requests.return_value = []
        await view.sync(client, True)
        scope = ("server", "zone", 1, GUNSMITH, pawn, actor, None)
        operation = uuid.uuid5(bridge.input_namespace, f"server:zone:{pawn}:shop:1:2").hex
        client.gameplay_action.assert_awaited_once_with("native-finite-shop-list", operation, None)
        view._render_stock.assert_awaited_once_with(client, scope, operation, 2, 500, offers, None)

    async def test_slow_catalog_runs_off_the_guest_loop_and_cancels_after_close(self):
        actor, pawn = MERCHANTS[GUNSMITH], "local guest pawn"
        screen = {"sequence": 1, "map": GUNSMITH, "pawn": pawn, "actor": actor}
        opening = (2, 1, "open", GUNSMITH, pawn, actor, "-", "-")
        closed = (3, 1, "close", GUNSMITH, pawn, actor, "-", "-")
        reading, cancelled = asyncio.Event(), asyncio.Event()

        async def read(*args, **kwargs):
            reading.set()
            try:
                await asyncio.Future()
            finally:
                cancelled.set()

        bridge = SimpleNamespace(native_shop_view_requests=Mock(side_effect=([opening], [closed])),
                                 input_namespace=uuid.UUID(int=1), command=AsyncMock())
        game = {"map": GUNSMITH, "pawns": {"local": {"name": pawn}}, "native_resident_guest_status": True,
                "native_shop_view": {**screen, "stock": True, "state": "pending"},
                "native_shop_view_request": {**screen, "pending_event": 2}}
        client = SimpleNamespace(bridge=bridge, last_game=game, host_session="host", zone_epoch="visit",
                                 stopping=False, control=Mock(), gameplay_action=AsyncMock(side_effect=read),
                                 stock_interaction_scope=lambda: ("host", "visit", GUNSMITH, pawn))
        view = ShopView()
        self.addAsyncCleanup(view.close)
        await view.poll(client, True)
        await asyncio.wait_for(reading.wait(), 1)
        pending = view.task
        await view.poll(client, True)
        self.assertIs(view.task, pending)
        bridge.native_shop_view_requests.assert_called_once()

        client.last_game = {key: value for key, value in game.items() if not key.startswith("native_shop_view")}
        await view.poll(client, True)
        await view.task
        self.assertTrue(cancelled.is_set())
        self.assertTrue(pending.cancelled())
        bridge.command.assert_not_awaited()
        client.gameplay_action.assert_awaited_once()

    async def test_sale_waits_for_the_same_weapons_hit_and_can_be_cancelled(self):
        actor, pawn = MERCHANTS[GUNSMITH], "local guest pawn"
        session, visit, save, guid = "1" * 32, "2" * 32, "3" * 32, "A" * 32
        scope = session, visit, GUNSMITH, pawn
        screen = {"sequence": 1, "map": GUNSMITH, "pawn": pawn, "actor": actor}
        selling = (2, 1, "sell", GUNSMITH, pawn, actor, guid, "100")
        hit = combat.MeleeContactInput((session, visit, save, GUNSMITH, pawn), 4, f"{guid}|contact")
        result = {"native_finite_sale": {"guid": guid}}

        for cancel in (False, True):
            with self.subTest(cancel=cancel):
                bridge = SimpleNamespace(native_shop_view_requests=Mock(return_value=[selling]),
                                         resident_personal_input_pending=Mock(return_value=False),
                                         input_namespace=uuid.UUID(int=1), command=AsyncMock())
                game = {"map": GUNSMITH, "pawns": {"local": {"name": pawn}}, "save_scope": save,
                        "native_resident_guest_status": True,
                        "native_shop_view": {**screen, "stock": True, "state": "selling", "guid": guid, "price": 100},
                        "native_shop_view_request": {**screen, "pending_event": 2}}
                personal = SimpleNamespace(pending=[hit])
                client = SimpleNamespace(bridge=bridge, last_game=game, host_session=session, zone_epoch=visit,
                                         stopping=False, control=Mock(), gameplay_action=AsyncMock(return_value=result),
                                         guest_personal_actions=personal, stock_interaction_scope=lambda: scope)
                view = ShopView()
                self.addAsyncCleanup(view.close)
                view.rendered = ((session, visit, 1, GUNSMITH, pawn, actor, save), {})
                view._project_transfer = AsyncMock()
                view._render = AsyncMock()

                await view.poll(client, True)
                await asyncio.sleep(0)
                client.gameplay_action.assert_not_awaited()
                self.assertTrue(view.mutation_pending(client, scope))
                self.assertFalse(view.task.done())
                if cancel:
                    del game["native_shop_view_request"]
                # Keep an unrelated hit in flight after the matching one settles.
                personal.pending[:] = [combat.MeleeContactInput(hit.scope, 5, f"{'B' * 32}|contact")]
                await asyncio.wait_for(view.task, .5)
                if cancel:
                    client.gameplay_action.assert_not_awaited()
                else:
                    client.gameplay_action.assert_awaited_once()
                    self.assertEqual(client.gameplay_action.await_args.args[0], "native-finite-shop-sell")
                    view._project_transfer.assert_awaited_once()

    async def test_inflight_sale_settles_after_screen_closes_without_repainting(self):
        actor, pawn = MERCHANTS[GUNSMITH], "local guest pawn"
        guid = "A" * 32
        screen = {"sequence": 1, "map": GUNSMITH, "pawn": pawn, "actor": actor}
        selling = (2, 1, "sell", GUNSMITH, pawn, actor, guid, "100")
        sent, receipt = asyncio.Event(), asyncio.Event()
        proof = {"native_finite_sale": {"guid": guid}}

        async def sell(*args, **kwargs):
            sent.set()
            await receipt.wait()
            return proof

        bridge = SimpleNamespace(native_shop_view_requests=Mock(return_value=[selling]),
                                 input_namespace=uuid.UUID(int=1), command=AsyncMock())
        game = {"map": GUNSMITH, "pawns": {"local": {"name": pawn}}, "native_resident_guest_status": True,
                "native_shop_view": {**screen, "stock": True, "state": "selling", "guid": guid, "price": 100},
                "native_shop_view_request": {**screen, "pending_event": 2}}
        client = SimpleNamespace(bridge=bridge, last_game=game, host_session="host", zone_epoch="visit",
                                 stopping=False, control=Mock(), gameplay_action=AsyncMock(side_effect=sell),
                                 stock_interaction_scope=lambda: ("host", "visit", GUNSMITH, pawn))
        view = ShopView()
        self.addAsyncCleanup(view.close)
        view.rendered = (("host", "visit", 1, GUNSMITH, pawn, actor, None), {})
        view._project_transfer = AsyncMock()
        await view.poll(client, True)
        await asyncio.wait_for(sent.wait(), 1)
        client.last_game = {key: value for key, value in game.items() if not key.startswith("native_shop_view")}
        await view.poll(client, True)
        visit = ("host", "visit", GUNSMITH, pawn)
        self.assertTrue(view.mutation_pending(client, visit))
        with patch.object(native_shop_view, "_SAVE_WAIT_SECONDS", .025):
            with self.assertRaisesRegex(party.RuleError, "native_session_leave_action_pending"):
                await view.flush_mutation(client, visit)
        self.assertFalse(view.task.done())
        leaving = asyncio.create_task(view.flush_mutation(client, visit))
        await asyncio.sleep(0)
        self.assertFalse(leaving.done())
        receipt.set()
        await leaving
        self.assertFalse(view.mutation_pending(client, visit))
        view._project_transfer.assert_awaited_once()
        client.gameplay_action.assert_awaited_once()
        bridge.command.assert_not_awaited()

    async def test_trade_uses_current_catalog_from_its_reply_or_requests_a_fresher_one(self):
        actor, pawn = MERCHANTS[GUNSMITH], "local guest pawn"
        guid = "A" * 32
        base = {"sequence": 1, "map": GUNSMITH, "pawn": pawn, "actor": actor}
        scope = ("host", "visit", 1, GUNSMITH, pawn, actor, None)
        catalog = {"map": GUNSMITH, "actor": actor, "wallet_after": 400, "count": 0,
                   "offers": [], "stock_revision": 10}
        for kind in ("buy", "sell"):
            for revision in (9, 11):
                with self.subTest(kind=kind, published_revision=revision):
                    action = f"native-finite-shop-{kind}"
                    report = native_finite_shop.TRADE_REPORTS[action]
                    event = (2, 1, kind, GUNSMITH, pawn, actor, guid, "100")
                    bridge = SimpleNamespace(native_shop_view_requests=Mock(return_value=[event]),
                                             input_namespace=uuid.UUID(int=1))
                    game = {"map": GUNSMITH, "pawns": {"local": {"name": pawn}},
                            "native_resident_guest_status": True,
                            "native_shop_view": {**base, "stock": True, "state": native_shop_view.WAITING[kind],
                                                 "guid": guid, "price": 100},
                            "native_shop_view_request": {**base, "pending_event": 2}}
                    newer = dict(catalog, stock_revision=11, wallet_after=350)
                    request = AsyncMock(side_effect=[{report: {}, "native_finite_shop": catalog},
                                                    {"native_finite_shop": newer}])
                    client = SimpleNamespace(bridge=bridge, last_game=game, host_session="host", zone_epoch="visit",
                                             gameplay={native_finite_shop.STOCK_REVISION: {
                                                 "epoch": "visit", "map": GUNSMITH, "revisions": {actor: revision}}},
                                             stopping=False, gameplay_action=request, control=Mock(),
                                             stock_interaction_scope=lambda: ("host", "visit", GUNSMITH, pawn))
                    view = ShopView()
                    view.rendered = (scope, {guid: 100} if kind == "buy" else {})
                    view._project_transfer = AsyncMock()
                    view._render_stock = AsyncMock()
                    await view.sync(client, True)
                    expected = [action] if revision == 9 else [action, native_finite_shop.ACTIONS[0]]
                    self.assertEqual([call.args[0] for call in request.await_args_list], expected)
                    view._project_transfer.assert_awaited_once()
                    wanted = catalog if revision == 9 else newer
                    self.assertEqual(view._render_stock.await_args.args[-3:],
                                     (wanted["wallet_after"], wanted["offers"], wanted["stock_revision"]))

    async def test_optional_catalog_reads_current_counter_without_waiting_for_a_busy_lane(self):
        actor, pawn = MERCHANTS[GUNSMITH], "host guest pawn"
        trade = {"map": GUNSMITH, "actor": actor, "pawn": pawn}
        report = dict(trade, state="listed", count=0, offers=[], wallet_before=400, wallet_after=400,
                      merchant_cash_before=100, merchant_cash_after=100)
        snapshot = {"state": "hosting", "map": GUNSMITH, native_finite_shop.REPLY: True,
                    native_finite_shop.STOCK_REVISION: {actor: 10}, "native_finite_shop": report}
        bridge = SimpleNamespace(command=AsyncMock(return_value=snapshot))
        self.assertEqual(await native_finite_shop.read_trade_catalog(bridge, trade), dict(report, stock_revision=10))
        bridge.command.assert_awaited_once_with(native_finite_shop.ACTIONS[0], pawn, actor, timeout=.05,
                                                update_status=False, skip_if_busy=True)
        snapshot[native_finite_shop.STOCK_REVISION] = {}
        self.assertIsNone(await native_finite_shop.read_trade_catalog(bridge, trade))

    async def test_fresh_client_process_can_buy_the_same_reusable_offer_again(self):
        actor, pawn = MERCHANTS[GUNSMITH], "Player_FP_C exact same guest"
        row = {"guid": "A" * 32, "quantity": 200, "price": 100, "class_path": BALL_AMMO}
        base = {"sequence": 1, "map": GUNSMITH, "pawn": pawn, "actor": actor}
        receipts = {}
        wallet = 1000

        def game(state, pending, rendered=0):
            return {
                "map": GUNSMITH, "pawns": {"local": {"name": pawn}},
                "native_shop_view": {**base, "state": state, "stock": True, "visible": 1,
                                     "guid": row["guid"], "price": row["price"]},
                "native_shop_view_request": {**base, "pending_event": pending, "render_event": rendered},
            }

        async def query(action, operation, target):
            nonlocal wallet
            if action == "native-finite-shop-list":
                return {"native_finite_shop": {"map": GUNSMITH, "actor": actor, "wallet_after": wallet, "count": 1, "offers": [row]}}
            self.assertEqual(action, "native-finite-shop-buy")
            self.assertEqual(target, f"{row['guid']}@{row['price']}")
            if operation not in receipts:
                wallet -= row["price"]
                receipts[operation] = {"native_finite_purchase": {"wallet_after": wallet}}
            return receipts[operation]

        async def render_stock(client, scope, _operation, event, _wallet, offers, _revision):
            client.last_game = game("ready", 0, event)
            view.rendered = (scope, {offer["guid"]: offer["price"] for offer in offers})

        for game_instance in (1, 2):
            bridge = SimpleNamespace(native_shop_view_requests=Mock(),
                                     input_namespace=uuid.UUID(int=game_instance))
            client = SimpleNamespace(bridge=bridge, last_game=game("pending", 1), host_session="same server",
                                     zone_epoch="same zone", stopping=False, gameplay_action=query, control=Mock())
            view = ShopView()
            view._render_stock = render_stock
            bridge.native_shop_view_requests.return_value = [(1, 1, "open", GUNSMITH, pawn, actor, "-", "-")]
            await view.sync(client, True)

            client.last_game = game("buying", 2)
            bridge.native_shop_view_requests.return_value = [(2, 1, "buy", GUNSMITH, pawn, actor, row["guid"], str(row["price"]))]
            await view.sync(client, True)
            self.assertEqual(client.last_game["native_shop_view_request"]["render_event"], 2)
            self.assertEqual(len(receipts), game_instance)

            client.last_game = game("buying", 2)
            await view.sync(client, True)
            self.assertEqual(len(receipts), game_instance)

        self.assertEqual(len(receipts), 2)
        self.assertEqual(wallet, 800)

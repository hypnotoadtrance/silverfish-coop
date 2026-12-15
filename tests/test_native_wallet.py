import asyncio
import time
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import AsyncMock, Mock

from tools.silverfish import native_wallet, party, runtime
from tools.silverfish.service import Host
from tools.silverfish.travel import OBSERVATORY


SESSION = "a" * 32
VISIT = "b" * 32
OPERATION = "c" * 32
CHARACTER = "96d75fab-3f2f-5e77-a484-0fa4bbbcc941"


class NativeWalletTests(unittest.IsolatedAsyncioTestCase):
    async def test_host_tracks_stock_receipts_without_checkpointing(self):
        stream = "e" * 32
        scene = {"state": "hosting", "map": OBSERVATORY}
        host = SimpleNamespace(
            control=Mock(generation=SESSION), native_guest=True, native_profile=True,
            stopping=False, transitioning=False, native_checkpoint_unsafe=False,
            last_game=scene.copy(), party=party.new_party(), guest_wallet_receipts={},
            checkpoint_native=AsyncMock(),
        )
        bridge = SimpleNamespace(local_bridge=object(), command=AsyncMock(return_value={
            **scene, "ack": {"message": "2 37"}, "native_wallet": 145,
        }))
        target = f"{SESSION}@{stream}@1@50"
        settled = await native_wallet.settle(host, bridge, CHARACTER, target, OPERATION)
        self.assertEqual(settled, {native_wallet.ACK: [stream, 2, 37]})
        self.assertEqual(host.party["economy"]["wallet"], 145)
        self.assertEqual(host.guest_wallet_receipts[CHARACTER], [stream, 2, 37])
        bridge.command.assert_awaited_once_with(native_wallet.REPORT, SESSION, CHARACTER.replace("-", ""),
                                                stream, "1", "50", timeout=3)
        host.checkpoint_native.assert_not_awaited()
        bridge.command.return_value = {**scene, "ack": {}, "native_wallet": 200}
        with self.assertRaisesRegex(RuntimeError, "did not include its counters"):
            await native_wallet.settle(host, bridge, CHARACTER, target, OPERATION)
        self.assertEqual(host.party["economy"]["wallet"], 145)

    async def test_resident_wallet_report_preserves_its_authenticated_host_frame(self):
        lead = f"Player_FP_C {OBSERVATORY}.Observitory_P:PersistentLevel.Player_FP_C_12"
        pawn, stream, other = "exact authority pawn", "e" * 32, "other character"
        stock = (f"schema\t1\nseq\t48\nsession\thost\thosting\t{OBSERVATORY}\t2\t0\n"
                 f"native-save-scope\t{VISIT}\nnative-resident-host-status\t1\nwallet\t223\n"
                 f"pawn\tlocal\t{lead}\t100\t0\t0\t0\tplr\n")
        bridge = runtime.Bridge(Path(), Mock())
        bridge.local_bridge = SimpleNamespace(read_status=Mock(return_value=stock))
        bridge.command = AsyncMock(return_value=(1, 7, 230, 48))
        store = Mock()
        store.status.return_value = {"world": {}}
        host = Host(store, Mock(generation=SESSION), "staged-build", None, "127.0.0.1", 0, False, None,
                    native_backend="cpp", native_events=True, native_guest=True, native_zones=True,
                    native_profile=True)
        host.last_game = bridge.snapshot()
        host.roles = lambda: {"host": "host", "guest": CHARACTER, "guest2": other}
        host.native_recipients = lambda: {CHARACTER: {"pawn": pawn, "connected": True}}
        host.guest_wallet_receipts[other] = ["f" * 32, 2, -10]

        def snapshot(role):
            frame = host.snapshot_for_guest(role, role)["gameplay"]
            return frame["shared_wallet"], frame[native_wallet.ACK]

        self.assertEqual(snapshot("guest"), (223, []))
        settled = await native_wallet.settle(host, bridge, CHARACTER, f"{SESSION}@{stream}@1@7", OPERATION)
        self.assertEqual(settled, {native_wallet.ACK: [stream, 1, 7]})
        self.assertEqual(host.party["economy"]["wallet"], 230)
        self.assertEqual(snapshot("guest"), (230, [stream, 1, 7]))
        self.assertEqual(snapshot("guest2"), (230, ["f" * 32, 2, -10]))
        self.assertEqual(bridge.snapshot()["native_wallet"], 230)
        bridge.command.assert_awaited_once_with(
            native_wallet.RESIDENT_REPORT, OBSERVATORY, pawn, CHARACTER, SESSION, stream, "1", "7", timeout=3,
        )

        async def stock_changed_during_command(*args, **kwargs):
            bridge.local_bridge.read_status.return_value = stock.replace("seq\t48", "seq\t50").replace("wallet\t223", "wallet\t228")
            host.last_game = bridge.snapshot()
            return 2, 0, 223, 49

        bridge.command.side_effect = stock_changed_during_command
        await native_wallet.settle(host, bridge, CHARACTER, f"{SESSION}@{stream}@2@0", OPERATION)
        self.assertEqual(snapshot("guest"), (228, [stream, 2, 0]))
        self.assertIsNone(bridge._local_wallet)
        self.assertEqual(host.party["economy"]["wallet"], 228)

    async def test_delayed_resident_wallet_projection_leaves_other_guest_work_running(self):
        wallet = native_wallet.GuestWallet()
        self.addAsyncCleanup(wallet.close)
        scope = (SESSION, VISIT, OBSERVATORY, "exact pawn")
        save = CHARACTER.replace("-", "")
        client = SimpleNamespace(
            bridge=SimpleNamespace(local_bridge=object(), command=AsyncMock(), snapshot=dict),
            stock_interaction_scope=lambda: scope, gameplay={"shared_wallet": 60, native_wallet.ACK: []},
            gameplay_seen=time.monotonic(), last_game={"native_resident_guest_status": True, "save_scope": save},
            gameplay_action=AsyncMock(), control=Mock(),
        )
        started, release = asyncio.Event(), asyncio.Event()

        async def command(*_args, **_options):
            started.set()
            await release.wait()

        client.bridge.command.side_effect = command
        tick = asyncio.create_task(wallet.sync(client))
        try:
            await asyncio.wait_for(started.wait(), .5)
            self.assertTrue(tick.done(), "The gameplay pass is waiting on a wallet receipt")
            client.gameplay = {"shared_wallet": 65, native_wallet.ACK: []}
            for _ in range(3):
                await asyncio.wait_for(wallet.sync(client), .2)
            client.bridge.command.assert_awaited_once()
        finally:
            release.set()
            await tick

        await wallet.projection_job[1]
        await wallet.sync(client)
        await wallet.projection_job[1]
        await wallet.sync(client)
        self.assertEqual([call.args[6:8] for call in client.bridge.command.await_args_list],
                         [(wallet.stream, "60"), (wallet.stream, "65")])

    async def test_unchanged_resident_wallet_rebinds_when_the_private_save_changes(self):
        wallet = native_wallet.GuestWallet()
        self.addAsyncCleanup(wallet.close)
        scope = (SESSION, VISIT, OBSERVATORY, "exact pawn")
        first, second = "d" * 32, "e" * 32
        client = SimpleNamespace(
            bridge=SimpleNamespace(local_bridge=object(), command=AsyncMock(), snapshot=dict),
            stock_interaction_scope=lambda: scope, gameplay={"shared_wallet": 75, native_wallet.ACK: []},
            gameplay_seen=time.monotonic(), last_game={"native_resident_guest_status": True, "save_scope": first},
            gameplay_action=AsyncMock(), control=Mock(),
        )

        for save in (first, second):
            client.last_game = {**client.last_game, "save_scope": save}
            await wallet.sync(client)
            await asyncio.sleep(0)
            await wallet.sync(client)

        self.assertEqual([call.args[5] for call in client.bridge.command.await_args_list], [first, second])

    async def test_replaced_save_cancels_pending_wallet_projection_and_ignores_its_stock_report(self):
        wallet = native_wallet.GuestWallet()
        self.addAsyncCleanup(wallet.close)
        scope = (SESSION, VISIT, OBSERVATORY, "exact pawn")
        first, second = "d" * 32, "e" * 32
        old = {"native_resident_guest_status": True, "save_scope": first,
               native_wallet.CHANGE: (SESSION, wallet.stream, 1, 7)}
        client = SimpleNamespace(
            bridge=SimpleNamespace(local_bridge=object(), command=AsyncMock(), snapshot=lambda: old),
            stock_interaction_scope=lambda: scope, gameplay={"shared_wallet": 75, native_wallet.ACK: []},
            gameplay_seen=time.monotonic(), last_game={**old},
            gameplay_action=AsyncMock(), control=Mock(),
        )
        entered = asyncio.Event()

        async def apply(*args, **_options):
            if args[5] == first:
                entered.set()
                await asyncio.Future()

        client.bridge.command.side_effect = apply
        await wallet.sync(client)
        outgoing = wallet.projection_job[1]
        await asyncio.wait_for(entered.wait(), .5)
        client.last_game = {**old, "save_scope": second}
        await wallet.sync(client)
        self.assertTrue(outgoing.cancelled())
        await wallet.projection_job[1]
        await wallet.sync(client)
        self.assertEqual(wallet.projection.save, second)
        client.gameplay_action.assert_not_awaited()

    async def test_same_visit_wallet_rejoin_applies_baseline_before_reporting_local_cash(self):
        wallet = native_wallet.GuestWallet()
        self.addAsyncCleanup(wallet.close)
        scope = (SESSION, VISIT, OBSERVATORY, "exact pawn")
        save = CHARACTER.replace("-", "")
        game = {"native_resident_guest_status": True, "save_scope": save}
        client = SimpleNamespace(
            bridge=SimpleNamespace(local_bridge=object(), command=AsyncMock(), snapshot=lambda: game),
            stock_interaction_scope=lambda: scope, stock_join_generation=1,
            gameplay={"shared_wallet": 75, native_wallet.ACK: [wallet.stream, 1, 12],
                      native_wallet.DEBT: 2_000_000},
            gameplay_seen=time.monotonic(), last_game=game, gameplay_action=AsyncMock(), control=Mock(),
        )
        await wallet.sync(client)
        await wallet.projection_job[1]
        await wallet.sync(client)

        client.stock_join_generation += 1
        game[native_wallet.CHANGE] = (SESSION, wallet.stream, 2, 19)
        await wallet.sync(client)
        self.assertIsNone(wallet.report)
        await wallet.projection_job[1]
        game.pop(native_wallet.CHANGE)
        await wallet.sync(client)
        await wallet.sync(client)

        commands = client.bridge.command.await_args_list
        self.assertEqual(len(commands), 2)
        self.assertEqual(commands[0], commands[1])
        self.assertEqual(commands[1].args[-5:], (wallet.stream, "75", "1", "12", "2000000"))
        client.gameplay_action.assert_not_awaited()

    async def test_resident_projection_is_bound_to_the_private_save_and_visit(self):
        wallet = native_wallet.GuestWallet()
        self.addAsyncCleanup(wallet.close)
        scope = (SESSION, VISIT, OBSERVATORY, "exact pawn")
        private_save = CHARACTER.replace("-", "")
        client = SimpleNamespace(
            bridge=SimpleNamespace(local_bridge=object(), command=AsyncMock(), snapshot=dict),
            stock_interaction_scope=lambda: scope, gameplay={"shared_wallet": 60, native_wallet.ACK: [],
                                                             native_wallet.DEBT: 2_000_000},
            gameplay_seen=time.monotonic(), last_game={"native_resident_guest_status": True},
        )
        await wallet.sync(client)
        client.bridge.command.assert_not_awaited()
        client.last_game["save_scope"] = private_save
        await wallet.sync(client)
        await asyncio.sleep(0)
        client.bridge.command.assert_awaited_once_with(native_wallet.RESIDENT_SYNC, *scope, private_save,
                                                       wallet.stream, "60", "0", "0", "2000000",
                                                       timeout=2, update_status=False, skip_if_busy=True)

    def test_resident_reply_refuses_another_pawn_or_scope(self):
        fields = (OPERATION, native_wallet.RESIDENT_REPORT, OBSERVATORY, "exact pawn", CHARACTER,
                  SESSION, "e" * 32, "1", "20")
        row = (native_wallet.RESIDENT_REPLY, "1", *fields[:7], "accepted", "", "1", "20", "145", "48")
        raw = "\t".join(row) + "\n"
        self.assertEqual(native_wallet.parse_resident_reply(raw, fields), (1, 20, 145, 48))
        with self.assertRaisesRegex(RuntimeError, "did not identify its scope"):
            native_wallet.parse_resident_reply(raw.replace("exact pawn", "other pawn"), fields)
        with self.assertRaisesRegex(RuntimeError, "did not identify the stock status sequence"):
            native_wallet.parse_resident_reply(raw.removesuffix("48\n") + "048\n", fields)

    async def test_debt_changes_are_applied_even_when_cash_stays_the_same(self):
        wallet = native_wallet.GuestWallet()
        scope = (SESSION, VISIT, OBSERVATORY, "exact pawn")
        client = SimpleNamespace(
            bridge=SimpleNamespace(local_bridge=object(), command=AsyncMock(), snapshot=dict),
            stock_interaction_scope=lambda: scope,
            gameplay={"shared_wallet": 20, native_wallet.ACK: [], native_wallet.DEBT: 3_000_000},
            gameplay_seen=time.monotonic(), last_game={}, gameplay_action=AsyncMock(),
        )
        await wallet.sync(client)
        await wallet.sync(client)
        client.gameplay[native_wallet.DEBT] = 2_000_000
        await wallet.sync(client)
        self.assertEqual([call.args for call in client.bridge.command.await_args_list], [
            (native_wallet.SYNC, SESSION, wallet.stream, "20", "0", "0", "3000000"),
            (native_wallet.SYNC, SESSION, wallet.stream, "20", "0", "0", "2000000"),
        ])
        client.gameplay_action.assert_not_awaited()

    async def test_escape_follows_settlement_once_for_the_current_visit(self):
        wallet = native_wallet.GuestWallet()
        scope = (SESSION, VISIT, OBSERVATORY, "exact pawn")
        save = CHARACTER.replace("-", "")
        client = SimpleNamespace(
            bridge=SimpleNamespace(local_bridge=object(), command=AsyncMock(), snapshot=dict),
            stock_interaction_scope=lambda: scope, gameplay={"shared_wallet": 60, native_wallet.ACK: [],
                native_wallet.DEBT: 0, native_wallet.ESCAPE: "e" * 32},
            gameplay_seen=time.monotonic(), last_game={"native_resident_guest_status": True, "save_scope": save},
            gameplay_action=AsyncMock(), control=Mock(),
        )
        async def settle():
            await wallet.sync(client)
            await wallet.projection_job[1]
            await wallet.sync(client)

        await settle()
        self.assertEqual(client.bridge.command.await_count, 1)
        client.gameplay[native_wallet.ESCAPE] = VISIT
        await settle()
        await wallet.sync(client)
        calls = client.bridge.command.await_args_list
        self.assertEqual([c.args[0] for c in calls], [native_wallet.RESIDENT_SYNC] * 2 + [native_wallet.SHOW_ESCAPE])
        self.assertEqual(calls[-1].args, (native_wallet.SHOW_ESCAPE, *scope, save))
        self.assertIsNone(wallet.projection_job)
        await wallet.close()

    async def test_guest_ignores_an_older_wallet_frame_after_acknowledgement(self):
        wallet = native_wallet.GuestWallet()
        scope = (SESSION, VISIT, OBSERVATORY, "exact pawn")
        game = {native_wallet.CHANGE: (SESSION, wallet.stream, 1, 50)}
        client = SimpleNamespace(
            bridge=SimpleNamespace(local_bridge=object(), command=AsyncMock(), snapshot=lambda: game),
            stock_interaction_scope=lambda: scope, gameplay={"shared_wallet": 20, native_wallet.ACK: []},
            gameplay_seen=time.monotonic(), last_game=game, gameplay_action=AsyncMock(),
        )
        await wallet.sync(client)
        await wallet.report
        client.gameplay = {"shared_wallet": 73, native_wallet.ACK: [wallet.stream, 1, 50]}
        await wallet.sync(client)
        client.gameplay = {"shared_wallet": 20, native_wallet.ACK: []}
        await wallet.sync(client)
        client.gameplay_action.assert_awaited_once()
        frames = [call.args for call in client.bridge.command.await_args_list]
        self.assertEqual(frames, [
            (native_wallet.SYNC, SESSION, wallet.stream, "20", "0", "0"),
            (native_wallet.SYNC, SESSION, wallet.stream, "73", "1", "50"),
        ])

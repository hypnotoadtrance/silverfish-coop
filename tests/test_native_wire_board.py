import asyncio
import tempfile
import time
import unittest
import uuid
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import AsyncMock, Mock, patch

from tools.silverfish.authored_routes import MAPS as EXPANDED_MAPS
from tools.silverfish.link import ActionTimeout
from tools.silverfish.local_bridge import LocalCommandReplyUnavailable

from tools.silverfish import native_board_contract, native_rewards, native_turret_photo as photo, native_wire_board as wire, party, runtime


class WireBoardTests(unittest.IsolatedAsyncioTestCase):
    async def test_displayed_stock_board_accepts_only_its_scoped_offer_after_the_render_reply_is_lost(self):
        area, pawn = wire.OBSERVATORY, "Player_FP_C LocalOwner"
        board, quest = wire.BOARDS[area], wire.CROSSROADS_JAMMER.quest
        scope = ("a" * 32, "b" * 32, area, pawn)
        save = "c" * 32
        bridge = SimpleNamespace(
            input_namespace=uuid.uuid4(), native_wire_board_requests=Mock(),
            command=AsyncMock(side_effect=[LocalCommandReplyUnavailable("render receipt lost"),
                                          {native_board_contract.MENU_REPLY: True}]),
        )
        view = wire.WireBoardView(bridge, Mock())
        self.addAsyncCleanup(view.close)
        catalog = {native_board_contract.CATALOG_KEY: {
            "map": area, "pawn": "HostReplica", "board": board, "offers": [quest], "turnins": [],
        }}
        client = SimpleNamespace(
            host_session=scope[0], zone_epoch=scope[1], stock_interaction_scope=lambda: scope,
            gameplay_action=AsyncMock(side_effect=[catalog, {"quest_id": quest, "step": 1}]),
        )

        async def press(sequence, kind, selection, *, private_save=save, opened=1, target=board):
            client.last_game = {
                "map": area, "pawns": {"local": {"name": pawn}}, "save_scope": private_save,
                "native_resident_guest_status": True,
                native_board_contract.MENU_KEY: {
                    "map": area, "pawn": pawn, "board": target, "quest": selection,
                    "state": wire.WAITING[kind], "sequence": sequence, "open": opened,
                },
            }
            bridge.native_wire_board_requests.return_value = [(sequence, opened, kind, area, pawn, target, selection)]
            await view.poll_guest(client, True)
            await asyncio.wait_for(view.guest_job[2], 1)

        await press(1, "stock-view", "-")
        await press(2, "stock-start", quest, private_save="d" * 32)
        await press(3, "stock-start", wire.LAKE_JAMMER.quest)
        await press(4, "stock-start", quest, opened=2)
        client.gameplay_action.assert_awaited_once()
        bridge.command.assert_awaited_once()

        await press(5, "stock-start", quest)
        self.assertEqual(client.gameplay_action.await_count, 2)
        self.assertEqual(client.gameplay_action.await_args.args[0::2],
                         ("native-quest-start", native_board_contract.menu_target(scope[1], board, quest)))
        bridge.command.assert_awaited_with(native_board_contract.MENU_RESULT, "5", area, pawn, quest,
                                          "accepted", timeout=2)

    async def test_stock_board_refusal_leaves_a_replaced_save_screen_alone(self):
        area, pawn = wire.OBSERVATORY, "Player_FP_C LocalOwner"
        board, quest = wire.BOARDS[area], wire.CROSSROADS_JAMMER.quest
        session, epoch, save = "a" * 32, "b" * 32, "c" * 32
        scope = session, epoch, area, pawn
        event = (2, 1, "stock-turnin", area, pawn, board, quest)
        for replaced in (False, True):
            with self.subTest(replaced=replaced):
                bridge = SimpleNamespace(input_namespace=uuid.uuid4(),
                                         native_wire_board_requests=Mock(return_value=[event]),
                                         command=AsyncMock(return_value={native_board_contract.MENU_REPLY: True}))
                view = wire.WireBoardView(bridge, Mock())
                self.addAsyncCleanup(view.close)
                view.stock_open = wire.StockMenu((f"{session}:{epoch}", area, pawn, board, 1),
                                                 frozenset(), frozenset({quest}), save)
                frame = {"map": area, "save_scope": save, "native_resident_guest_status": True,
                         "pawns": {"local": {"name": pawn}}, native_board_contract.MENU_KEY: {
                             "map": area, "pawn": pawn, "board": board, "quest": quest,
                             "state": "redeeming", "sequence": 2, "open": 1}}
                client = SimpleNamespace(host_session=session, zone_epoch=epoch, last_game=frame,
                                         stock_interaction_scope=lambda: scope)

                async def refuse(*_args):
                    if replaced:
                        client.last_game = {**frame, "save_scope": "f" * 32}
                    raise ValueError("native_board_quest_not_ready")

                client.gameplay_action = AsyncMock(side_effect=refuse)
                await view.poll_guest(client, True)
                await asyncio.wait_for(view.guest_job[2], 1)
                client.gameplay_action.assert_awaited_once()
                if replaced:
                    bridge.command.assert_not_awaited()
                else:
                    bridge.command.assert_awaited_once_with(native_board_contract.MENU_RESULT, "2", area, pawn,
                                                           quest, "unavailable", timeout=2)

    async def test_busy_host_queue_retries_mounted_board_catalogue_and_accept(self):
        area, pawn = wire.OBSERVATORY, "Player_FP_C LocalOwner"
        board, quest = wire.BOARDS[area], "MountedContact"
        table = "/CommunityMaps/Foundry-Contracts/DT_Contacts.DT_Contracts"
        session, epoch, save = "a" * 32, "b" * 32, "c" * 32
        scope = session, epoch, area, pawn
        menu, compact = native_board_contract.MENU_KEY, native_board_contract.MENU_REPLY
        bridge = SimpleNamespace(input_namespace=uuid.uuid4(), native_wire_board_requests=Mock(), command=AsyncMock())
        view = wire.WireBoardView(bridge, Mock())
        self.addAsyncCleanup(view.close)
        base = {"map": area, "save_scope": save, "pawns": {"local": {"name": pawn}},
                "native_resident_guest_status": True}
        catalog = {native_board_contract.CATALOG_KEY: {"map": area, "pawn": "HostReplica", "board": board,
                                                       "offers": [quest], "turnins": [], "templates": {quest: table}}}
        busy = ValueError("native_actions_busy")
        client = SimpleNamespace(host_session=session, zone_epoch=epoch, stock_interaction_scope=lambda: scope,
                                 gameplay_action=AsyncMock(side_effect=[busy, catalog, busy, {"quest_id": quest, "step": 1}]))

        def frame(sequence, opened, state, selected):
            return {**base, menu: {"map": area, "pawn": pawn, "board": board, "quest": selected,
                                   "state": state, "sequence": sequence, "open": opened}}

        async def press(kind, sequence, opened, selected):
            client.last_game = frame(sequence, opened, wire.WAITING[kind], selected)
            bridge.native_wire_board_requests.return_value = [(sequence, opened, kind, area, pawn, board, selected)]
            await view.poll_guest(client, True)
            await asyncio.wait_for(view.guest_job[2], 1)

        bridge.command.return_value = {**frame(1, 1, "visible", "-"), compact: True}
        await press("stock-view", 1, 1, "-")
        self.assertIsNotNone(view.stock_open)
        self.assertEqual(view.stock_open.offers, {quest})
        self.assertEqual(client.gameplay_action.await_args_list, [client.gameplay_action.await_args] * 2)
        self.assertIn(table.encode("ascii"), bridge.command.await_args.kwargs["catalog_body"])

        bridge.command.return_value = {compact: True}
        await press("stock-start", 2, 1, quest)
        target = native_board_contract.menu_target(epoch, board, quest)
        self.assertEqual(client.gameplay_action.await_args.args[::2], ("native-quest-start", target))
        self.assertEqual(client.gameplay_action.await_args_list[2:], [client.gameplay_action.await_args] * 2)
        bridge.command.assert_awaited_with(native_board_contract.MENU_RESULT, "2", area, pawn, quest, "accepted", timeout=2)

        async def close_while_loading(*_):
            client.last_game = base
            raise ValueError("native_actions_busy")

        client.gameplay_action = AsyncMock(side_effect=close_while_loading)
        await press("stock-view", 3, 3, "-")
        client.gameplay_action.assert_awaited_once()
        self.assertEqual(bridge.command.await_count, 2)

    async def test_guest_catalogue_wait_allows_updates_and_reopening(self):
        area, pawn = wire.OBSERVATORY, "Player_FP_C LocalOwner"
        board, quest = wire.BOARDS[area], wire.CROSSROADS_JAMMER.quest
        scope = ("a" * 32, "b" * 32, area, pawn)
        bridge = SimpleNamespace(input_namespace=uuid.uuid4(), native_wire_board_requests=Mock(), command=AsyncMock())
        view = wire.WireBoardView(bridge, Mock())
        self.addAsyncCleanup(view.close)
        entered, cancelled = asyncio.Event(), asyncio.Event()
        catalog = {native_board_contract.CATALOG_KEY: {"map": area, "pawn": "HostReplica",
                                                       "board": board, "offers": [quest], "turnins": []}}

        async def list_offers(_action, _operation, _target):
            if not entered.is_set():
                entered.set()
                try:
                    await asyncio.Future()
                finally:
                    cancelled.set()
            return catalog

        client = SimpleNamespace(host_session=scope[0], zone_epoch=scope[1], stock_interaction_scope=lambda: scope,
                                 gameplay_action=AsyncMock(side_effect=list_offers))

        def frame(sequence, state, opened):
            return {"map": area, "pawns": {"local": {"name": pawn}}, native_board_contract.MENU_KEY: {
                "map": area, "pawn": pawn, "board": board, "quest": "-", "state": state,
                "sequence": sequence, "open": opened,
            }}

        async def open_board(sequence):
            client.last_game = frame(sequence, "loading", sequence)
            bridge.native_wire_board_requests.return_value = [(sequence, sequence, "stock-view", area, pawn, board, "-")]
            await view.poll_guest(client, True)

        await open_board(1)
        await asyncio.wait_for(entered.wait(), 1)
        bridge.native_wire_board_requests.return_value = []
        await view.poll_guest(client, True)
        bridge.command.assert_not_awaited()
        self.assertFalse(view.mutation_pending(scope))
        bridge.command.return_value = {**frame(2, "visible", 2), native_board_contract.MENU_REPLY: True}
        await open_board(2)
        await asyncio.wait_for(view.guest_job[2], 1)
        self.assertTrue(cancelled.is_set())
        bridge.command.assert_awaited_once_with(native_board_contract.MENU_OPEN, "2", area, pawn, quest, "-", timeout=3)
        self.assertEqual(view.stock_open.identity, (f"{scope[0]}:{scope[1]}", area, pawn, board, 2))

    async def test_guest_turn_in_replays_after_losing_the_link(self):
        area, pawn = wire.OBSERVATORY, "Player_FP_C LocalOwner"
        board, quest = wire.BOARDS[area], wire.CROSSROADS_JAMMER.quest
        scope = ("a" * 32, "b" * 32, area, pawn)
        save = "c" * 32
        pressed = (2, 1, "stock-turnin", area, pawn, board, quest)
        bridge = SimpleNamespace(input_namespace=uuid.uuid4(), native_wire_board_requests=Mock(return_value=[pressed]),
                                 command=AsyncMock(return_value={native_board_contract.MENU_REPLY: True}))
        view = wire.WireBoardView(bridge, Mock())
        self.addAsyncCleanup(view.close)
        view.stock_open = wire.StockMenu((f"{scope[0]}:{scope[1]}", area, pawn, board, 1),
                                         frozenset(), frozenset({quest}), save)
        dropped = asyncio.Event()
        client = SimpleNamespace(host_session=scope[0], zone_epoch=scope[1],
                                 stock_interaction_scope=Mock(return_value=scope),
                                 native_bound_visit_scope=lambda: (save, scope[0], scope[1], pawn),
                                 last_game={"native_resident_guest_status": True, "map": area, "save_scope": save,
                                            "pawns": {"local": {"name": pawn}}, native_board_contract.MENU_KEY: {
                                                "map": area, "pawn": pawn, "board": board, "quest": quest,
                                                "state": "redeeming", "sequence": 2, "open": 1}})

        async def turn_in(*_args):
            if not dropped.is_set():
                client.stock_interaction_scope.return_value = None
                dropped.set()
                raise ActionTimeout("turn-in reply lost")
            return {"quest_id": quest, "step": -10}

        client.gameplay_action = AsyncMock(side_effect=turn_in)
        await view.poll_guest(client, True)
        await asyncio.wait_for(dropped.wait(), 1)
        task = view.guest_job[2]
        bridge.native_wire_board_requests.return_value = []
        await view.poll_guest(client, False)
        client.gameplay_action.assert_awaited_once()
        bridge.command.assert_not_awaited()
        self.assertTrue(view.mutation_pending(scope))
        client.stock_interaction_scope.return_value = scope
        await asyncio.wait_for(task, 1)
        self.assertEqual(client.gameplay_action.await_args_list, [client.gameplay_action.await_args] * 2)
        bridge.command.assert_awaited_once_with(native_board_contract.MENU_RESULT, "2", area, pawn, quest,
                                               "completed", timeout=2)

    async def test_guest_departure_waits_for_confirmed_board_turn_in_without_repainting(self):
        area, pawn = wire.OBSERVATORY, "Player_FP_C LocalOwner"
        board, quest = wire.BOARDS[area], wire.CROSSROADS_JAMMER.quest
        scope = ("a" * 32, "b" * 32, area, pawn)
        pressed = (2, 1, "stock-turnin", area, pawn, board, quest)
        bridge = SimpleNamespace(input_namespace=uuid.uuid4(), native_wire_board_requests=Mock(return_value=[pressed]),
                                 command=AsyncMock())
        view = wire.WireBoardView(bridge, Mock())
        self.addAsyncCleanup(view.close)
        view.stock_open = wire.StockMenu((f"{scope[0]}:{scope[1]}", area, pawn, board, 1), frozenset(), frozenset({quest}))
        entered, release = asyncio.Event(), asyncio.Event()

        async def turn_in(_action, _operation, _target):
            entered.set()
            await release.wait()
            return {"quest_id": quest, "step": -10}

        snapshot = {"native_resident_guest_status": True, "map": area, "pawns": {"local": {"name": pawn}}}
        client = SimpleNamespace(host_session=scope[0], zone_epoch=scope[1], stock_interaction_scope=lambda: scope,
                                 last_game={**snapshot, native_board_contract.MENU_KEY: {
                                     "map": area, "pawn": pawn, "board": board, "quest": quest,
                                     "state": "redeeming", "sequence": 2, "open": 1}},
                                 gameplay_action=AsyncMock(side_effect=turn_in))
        await view.poll_guest(client, True)
        await asyncio.wait_for(entered.wait(), 1)
        client.last_game = snapshot
        await view.poll_guest(client, True)
        self.assertTrue(view.mutation_pending(scope))
        leaving = asyncio.create_task(view.flush_mutation(scope))
        await asyncio.sleep(0)
        self.assertFalse(leaving.done())
        release.set()
        await asyncio.wait_for(leaving, 1)
        self.assertFalse(view.mutation_pending(scope))
        client.gameplay_action.assert_awaited_once()
        self.assertEqual(client.gameplay_action.await_args.args[0::2],
                         ("native-quest-turnin", native_board_contract.menu_target(scope[1], board, quest)))
        bridge.command.assert_not_awaited()

    async def test_stock_photo_refusal_and_replay_are_scoped_to_the_loaded_visit(self):
        data = party.new_party()
        party.add_player(data, "host")
        party.add_player(data, "guest")
        area, pawn, camera, visit = "/Game/Classes/Maps/Maps_OverWorld/Quarry_01_P", "Guest", "91" * 16, "b" * 32
        quest = "Photo_BrnzQuarry"
        snapshot = {"state": "hosting", "map": area, photo.STOCK_READY: area,
                    "native_guest_equipped_weapons": {pawn: {"kind": "camera", "guid": camera}}}
        host = SimpleNamespace(
            native_guest=True, native_zones=True, native_profile=True, stopping=False, transitioning=False,
            native_checkpoint_unsafe=False, party=data, camera_ready_at={}, zone_epoch=visit, allowed_maps={area},
            last_game=snapshot, last_seen=time.monotonic(), control=Mock(),
            native_recipients=lambda: {"guest": {"pawn": pawn, "connected": True}},
        )
        captured = {**snapshot, photo.STOCK_PROOF: {
            "map": area, "pawn": pawn, "quest": quest, "camera": camera, "target": "Stock target",
            "step_before": 1, "step_after": 2, "visibility": .9,
        }}
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[
            RuntimeError("stock_photo_no_objective_in_frame"), captured,
        ]))
        operation = uuid.uuid4().hex
        view = "camera:1.0000,1.0000,1.0000,0.000000,0.000000,0.000000,1.000000"
        target = f"{camera}@{visit}@{view}"
        with self.assertRaisesRegex(party.RuleError, "shutter_invalid"):
            await photo.stock_shutter(host, bridge, "guest", f"{camera}@{'a' * 32}@{view}", operation)
        bridge.command.assert_not_awaited()
        with self.assertRaisesRegex(party.RuleError, "no_objective_in_frame"):
            await photo.stock_shutter(host, bridge, "guest", target, operation)
        self.assertFalse(host.native_checkpoint_unsafe or host.stopping)
        self.assertNotIn(quest, host.party.get("native_quests", {}))
        host.camera_ready_at.clear()
        result = await photo.stock_shutter(host, bridge, "guest", target, operation)
        self.assertEqual(host.party["native_quests"][quest], {"quest_id": quest, "step": 2, "actor": "guest"})
        host.last_game = {"state": "hosting", "map": area}
        self.assertEqual(await photo.stock_shutter(host, bridge, "guest", target, operation), result)
        self.assertEqual(bridge.command.await_count, 2)

    async def test_turret_contract_and_shutter_receipt_stay_pending_until_checkpoint(self):
        data = party.new_party()
        party.add_player(data, "host")
        party.add_player(data, "guest")
        pawn, camera = "Player_FP_C Photographer", "91" * 16
        host = SimpleNamespace(
            native_guest=True, native_zones=True, native_profile=True, stopping=False, transitioning=False,
            native_checkpoint_unsafe=False, pending_host_save=None, party=data, camera_ready_at={},
            checkpoint_native=AsyncMock(), control=Mock(), last_seen=time.monotonic(),
            roles=lambda: {"host": "host", "guest": "guest"},
            native_recipients=lambda: {"guest": {"pawn": pawn, "connected": True}},
        )

        def snapshot(area, target, action, before, after, *, cash=0, xp=0):
            return {"state": "hosting", "map": area,
                    "native_guest_equipped_weapons": {pawn: {"kind": "camera", "guid": camera}},
                    "native_turret_photo": {
                        "action": action, "map": area, "pawn": pawn, "quest": photo.QUEST_ID, "target": target,
                        "step_before": before, "step_after": after, "cash_before": 5, "cash_after": 5 + cash,
                        "xp_before": 4, "xp_after": 4 + xp, "rep_after": 25, "camera": camera, "visibility": .85,
                    }}

        area = photo.BOROUGH
        board = photo.BOARDS[area]
        targets = sorted(photo.TARGETS)
        host.last_game = {"state": "hosting", "map": area}
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[
            snapshot(area, board, "start", None, 1),
            snapshot(photo.DEAD_BRIDGE, targets[0], "capture", 1, 2),
            snapshot(photo.DEAD_BRIDGE, targets[1], "capture", 2, 3),
            snapshot(area, board, "turn_in", 3, -10, cash=700, xp=1),
        ]))
        started = await photo.advance(host, bridge, "guest", "native-turret-photo-start")
        self.assertEqual(started["step"], 1)
        host.last_game = {"state": "hosting", "map": photo.DEAD_BRIDGE,
                          "native_guest_equipped_weapons": {pawn: {"kind": "camera", "guid": camera}}}
        operation = uuid.uuid4().hex
        first = await photo.shutter(host, bridge, "guest", camera, operation)
        self.assertEqual(await photo.shutter(host, bridge, "guest", camera, operation), first)
        self.assertEqual(first["step"], 2)
        second = await photo.advance(host, bridge, "guest", photo.CAPTURE, targets[1])
        self.assertEqual(set(second["photos"]), photo.TARGETS)
        host.last_game = {"state": "hosting", "map": area}
        paid = await photo.advance(host, bridge, "guest", "native-turret-photo-turn-in")
        self.assertEqual((paid["step"], paid["wallet"]), (-10, 705))
        self.assertEqual(host.party["players"]["guest"][native_rewards.PENDING], 1)
        self.assertIs(host.pending_host_save, False)
        self.assertEqual(bridge.command.await_count, 4)
        host.checkpoint_native.assert_not_awaited()

    async def test_stock_jammer_click_uses_only_the_exact_host_board(self):
        bridge = SimpleNamespace(input_namespace=uuid.uuid4(), native_wire_board_requests=Mock(), command=AsyncMock())
        control = SimpleNamespace(event=Mock())
        view = wire.WireBoardView(bridge, control)
        action = AsyncMock()
        pawn, area = "Player_FP_C guest-owner", wire.OBSERVATORY
        board = wire.BOARDS[area]

        async def press(sequence, kind, quest, target=board):
            stock = dict(map=area, pawn=pawn, board=target, quest=quest, state=wire.WAITING[kind],
                         sequence=sequence, open=sequence)
            snapshot = {"map": area, "pawns": {"local": {"name": pawn}}, "native_wire_board_stock": stock}
            bridge.native_wire_board_requests.return_value = [(sequence, sequence, kind, area, pawn, target, quest)]
            bridge.command.return_value = snapshot
            return await view.sync(snapshot, "epoch", True, action)

        lake = wire.LAKE_JAMMER.quest
        crossroads = wire.CROSSROADS_JAMMER.quest
        await press(1, "stock-start", lake, wire.BOARDS[wire.BLACK_MARKET])
        await press(2, "stock-start", wire.native_computer_board.BLACK_BOX.quest_id)
        action.assert_not_awaited()
        action.return_value = {"quest_id": lake, "step": 1}
        await press(3, "stock-start", lake)
        await press(3, "stock-start", lake)
        action.assert_awaited_once()
        self.assertEqual(action.await_args.args[0::2], ("native-quest-start", lake))
        bridge.command.assert_awaited_once_with("native-wire-board-stock-result", "3", area, pawn, lake, "accepted", timeout=2)
        action.return_value = {"quest_id": crossroads, "step": -10}
        await press(4, "stock-turnin", crossroads)
        self.assertEqual(action.await_args.args[0::2], ("native-quest-turnin", crossroads))
        self.assertEqual(bridge.command.await_args.args[-1], "completed")

    async def test_interact_opens_verified_stock_menu_for_unregistered_offer_and_deposit(self):
        area, pawn = wire.SHOPKEEP, "Player_FP_C ClientView"
        board = wire.BOARDS[area]
        quest = "Clt_Eye_02"
        visit = "12" * 16
        other = "Clt_Molasis"
        bridge = SimpleNamespace(input_namespace=uuid.uuid4(), native_wire_board_requests=Mock(), command=AsyncMock())
        control = SimpleNamespace(event=Mock())
        view = wire.WireBoardView(bridge, control)
        self.assertNotIn(quest, wire.QUESTS[area])
        action = AsyncMock()

        def frame(shown, sequence, opened, id):
            return {"map": area, "pawns": {"local": {"name": pawn}}, "native_wire_board_stock": {
                "map": area, "pawn": pawn, "board": board, "quest": id, "state": shown, "sequence": sequence, "open": opened,
            }}

        async def press(kind, sequence, opened, id, epoch=visit):
            snapshot = frame(wire.WAITING[kind], sequence, opened, id)
            bridge.native_wire_board_requests.return_value = [(sequence, opened, kind, area, pawn, board, id)]
            return await view.sync(snapshot, epoch, True, action)

        action.return_value = {native_board_contract.CATALOG_KEY: {
            "map": area, "pawn": "Player_FP_C AuthorityGuest", "board": board, "offers": [quest], "turnins": [],
        }}
        bridge.command.return_value = frame("visible", 1, 1, "-")
        self.assertEqual((await press("stock-view", 1, 1, "-"))["native_wire_board_stock"]["state"], "visible")
        bridge.command.assert_awaited_once_with("native-wire-board-stock-open", "1", area, pawn, quest, "-", timeout=3)

        await press("stock-start", 2, 1, other)
        await press("stock-start", 3, 1, quest, epoch="stale visit")
        self.assertEqual(action.await_count, 1)
        action.return_value = {"quest_id": quest, "step": 1}
        await press("stock-start", 4, 1, quest)
        self.assertEqual(action.await_args.args[0::2], ("native-quest-start", native_board_contract.menu_target(visit, board, quest)))
        self.assertEqual(bridge.command.await_args.args, ("native-wire-board-stock-result", "4", area, pawn, quest, "accepted"))
        await press("stock-start", 4, 1, quest)
        self.assertEqual(action.await_count, 2)

        action.return_value = {native_board_contract.CATALOG_KEY: {
            "map": area, "pawn": "Player_FP_C AuthorityGuest", "board": board, "offers": [], "turnins": [quest],
        }}
        bridge.command.return_value = {**frame("visible", 5, 5, "-"), native_board_contract.MENU_REPLY: True}
        self.assertEqual(await press("stock-view", 5, 5, "-"), frame("loading", 5, 5, "-"))
        self.assertEqual(bridge.command.await_args.args, ("native-wire-board-stock-open", "5", area, pawn, "-", quest))
        action.reset_mock()
        action.return_value = {"quest_id": quest, "step": -10}
        snapshot = {**frame("redeeming", 6, 5, quest), "native_resident_guest_status": True}
        bridge.native_wire_board_requests.return_value = [(6, 5, "stock-turnin", area, pawn, board, quest)]
        await view.sync(snapshot, visit, True, action)
        action.assert_awaited_once()
        self.assertEqual(action.await_args.args[0::2], ("native-quest-turnin", native_board_contract.menu_target(visit, board, quest)))
        self.assertEqual(bridge.command.await_args.args, ("native-wire-board-stock-result", "6", area, pawn, quest, "completed"))
        self.assertIsNone(view.stock_open)

    async def test_observatory_physical_menu_uses_current_visit_and_host_eligible_bounties(self):
        area = wire.OBSERVATORY
        board = wire.native_flood_jammer.OBSERVATORY_BOUNTY_BOARD
        quest, other = wire.CROSSROADS_JAMMER.quest, wire.LAKE_JAMMER.quest
        visit, pawn = "b4" * 16, "Player_FP_C LocalOwner"
        bridge = SimpleNamespace(input_namespace=uuid.uuid4(), native_wire_board_requests=Mock(), command=AsyncMock())
        view = wire.WireBoardView(bridge, Mock())
        action = AsyncMock()
        self.assertEqual(wire.catalog_specialists(area, board), {quest, other, wire.FLOOD_JAMMER.quest})
        self.assertFalse(wire.catalog_specialists(area, board.removesuffix("_2") + "_9"))

        def snapshot(state, sequence, opened, choice):
            return {"map": area, "pawns": {"local": {"name": pawn}}, "native_wire_board_stock": {
                "map": area, "pawn": pawn, "board": board, "quest": choice, "state": state,
                "sequence": sequence, "open": opened,
            }}

        async def event(kind, sequence, opened, choice):
            bridge.native_wire_board_requests.return_value = [(sequence, opened, kind, area, pawn, board, choice)]
            return await view.sync(snapshot(wire.WAITING[kind], sequence, opened, choice), "epoch", True, action, visit=visit)

        async def reopen(sequence, eligible):
            action.return_value = {native_board_contract.CATALOG_KEY: {
                "map": area, "pawn": "Player_FP_C AuthorityOwner", "board": board, "offers": eligible, "turnins": [],
            }}
            bridge.command.return_value = snapshot("visible", sequence, sequence, "-")
            await event("stock-view", sequence, sequence, "-")
            bridge.command.assert_awaited_with("native-wire-board-stock-open", str(sequence), area, pawn,
                                              ",".join(eligible) or "-", "-", timeout=3)
            self.assertEqual(view.stock_open.offers, frozenset(eligible))

        await reopen(1, [quest, other])
        action.return_value = {"quest_id": quest, "step": 1}
        await event("stock-start", 2, 1, quest)
        self.assertEqual(action.await_args.args[0::2],
                         ("native-quest-start", native_board_contract.menu_target(visit, board, quest)))
        await reopen(3, [other])
        await event("stock-start", 4, 3, quest)
        self.assertEqual(action.await_count, 3)
        await reopen(5, [])
        await event("stock-start", 6, 5, other)
        self.assertEqual(action.await_count, 4)

    async def test_discovers_real_stock_board_identity_beyond_specialist_placements(self):
        gunsmith = "/Game/Classes/Maps/Maps_SafeZones/Shop_Gunsmith_P"
        gunsmith_board = f"BountyBoard_BP_C {gunsmith}.Shop_Gunsmith_P:PersistentLevel.BountyBoard_BP_C_0"
        self.assertIn(gunsmith, EXPANDED_MAPS)
        for area, board in ((wire.SHOPKEEP, wire.BOARDS[wire.SHOPKEEP].removesuffix("_1") + "_2"),
                            (gunsmith, gunsmith_board)):
            with self.subTest(area=area, board=board):
                self.assertEqual(native_board_contract.board_map(board), area)
                self.assertFalse(wire.catalog_specialists(area, board))
                self.assertEqual(wire.stock_fixture_board(area, board), (board,))
                pawn, visit, quest = "Player_FP_C ClientView", "56" * 16, "Clt_Eye_02"
                session = "23" * 16
                view_key = f"{session}:{visit}"
                command = AsyncMock()
                requests = Mock()
                bridge = SimpleNamespace(input_namespace=uuid.uuid4(), native_wire_board_requests=requests, command=command)
                view = wire.WireBoardView(bridge, Mock())
                action = AsyncMock(return_value={native_board_contract.CATALOG_KEY: {
                    "map": area, "pawn": "Player_FP_C AuthorityGuest", "board": board, "offers": [quest], "turnins": [],
                }})

                def frame(state, sequence, opened, choice):
                    return {"map": area, "pawns": {"local": {"name": pawn}}, "native_wire_board_stock": {
                        "map": area, "pawn": pawn, "board": board, "quest": choice, "state": state,
                        "sequence": sequence, "open": opened,
                    }}

                requests.return_value = [(1, 1, "stock-view", area, pawn, board, "-")]
                command.return_value = frame("visible", 1, 1, "-")
                await view.sync(frame("loading", 1, 1, "-"), view_key, True, action, visit=visit)
                self.assertEqual(action.await_args.args[0::2], (native_board_contract.CATALOG, board))
                self.assertEqual(view.stock_open.identity, (view_key, area, pawn, board, 1))

                requests.return_value = [(2, 1, "stock-start", area, pawn, board, quest)]
                action.return_value = {"quest_id": quest, "step": 1}
                await view.sync(frame("starting", 2, 1, quest), f"{'34' * 16}:{visit}", True, action, visit=visit)
                self.assertEqual(action.await_count, 1)

                requests.return_value = [(3, 1, "stock-start", area, pawn, board, quest)]
                await view.sync(frame("starting", 3, 1, quest), view_key, True, action, visit=visit)
                self.assertEqual(action.await_args.args[0::2], (
                    "native-quest-start", native_board_contract.menu_target(visit, board, quest),
                ))

    def test_renews_embedded_board_lease_without_a_file(self):
        bridge = SimpleNamespace(local_bridge=Mock())
        wire.renew(bridge, "/Game/Classes/Maps/Maps_SafeZones/Shop_Gunsmith_P", 901)
        bridge.local_bridge.publish_stock_board_heartbeat.assert_called_once_with(901)

    def test_embedded_board_and_ordinary_input_are_delivered_once_to_their_own_consumers(self):
        area, board = wire.SHOPKEEP, wire.BOARDS[wire.SHOPKEEP]
        pawn = "Player_FP_C ClientView"
        board_record = f"wire-board\t6\t6\tstock-view\t{area}\t{pawn}\t{board}\t-".encode()
        for board_first in (False, True):
            with self.subTest(board_first=board_first), tempfile.TemporaryDirectory() as directory:
                bridge = runtime.Bridge(Path(directory), None)
                bridge.local_bridge = Mock(input_ready=Mock(side_effect=[True, False, False, False]),
                                           read_input=Mock(return_value=[b"interact\t4", board_record]))
                identity = uuid.uuid5(bridge.input_namespace, "4").hex
                wanted = [(6, 6, "stock-view", area, pawn, board, "-")]
                if board_first:
                    self.assertEqual(bridge.native_wire_board_requests(), wanted)
                    self.assertEqual(bridge.interactions(), [(identity, None)])
                else:
                    self.assertEqual(bridge.interactions(), [(identity, None)])
                    self.assertEqual(bridge.native_wire_board_requests(), wanted)
                self.assertEqual(bridge.native_wire_board_requests(), [])
                self.assertEqual(bridge.interactions(), [])
                bridge.local_bridge.read_input.assert_called_once()
                self.assertEqual(list(Path(directory).iterdir()), [])

    async def test_first_open_waits_for_the_current_visit_to_be_active(self):
        area = wire.BLACK_MARKET
        board = wire.BOARDS[area]
        pawn = "Player_FP_C Black Market guest"
        row = {"map": area, "pawn": pawn, "board": board, "quest": "-", "state": "loading", "sequence": 6, "open": 6}
        snapshot = {"map": area, "pawns": {"local": {"name": pawn}}, "native_wire_board_stock": row}
        visible = {**snapshot, "native_wire_board_stock": {**row, "state": "visible"}}
        event = (6, 6, "stock-view", area, pawn, board, "-")
        catalog = {native_board_contract.CATALOG_KEY: {
            "map": area, "pawn": "Player_FP_C AuthorityGuest", "board": board, "offers": [], "turnins": [],
        }}
        for resume_epoch, elapsed, resume_pawn, expected in [
            ("visit", 0.4, pawn, True),
            ("other visit", 0.4, pawn, False),
            ("visit", 2.1, pawn, False),
            ("visit", 0.4, "Player_FP_C Replacement", False),
        ]:
            with self.subTest(resume_epoch=resume_epoch, elapsed=elapsed, resume_pawn=resume_pawn):
                bridge = SimpleNamespace(input_namespace=uuid.uuid4(),
                    native_wire_board_requests=Mock(side_effect=[[event], [], []]), command=AsyncMock(return_value=visible))
                view = wire.WireBoardView(bridge, Mock())
                action = AsyncMock(return_value=catalog)
                clock = Mock(side_effect=[10.0, 10.0 + elapsed, 10.1 + elapsed])
                resumed = {**snapshot, "pawns": {"local": {"name": resume_pawn}}}
                with patch.object(wire, "time", SimpleNamespace(monotonic=clock)):
                    await view.sync(snapshot, "visit", False, action)
                    action.assert_not_awaited()
                    result = await view.sync(resumed, resume_epoch, True, action)
                    await view.sync(resumed, resume_epoch, True, action)
                self.assertEqual(action.await_count, int(expected))
                if expected:
                    self.assertEqual(result, visible)
                    self.assertEqual(action.await_args.args[0::2], (native_board_contract.CATALOG, board))

    async def test_board_requires_current_rendered_offer_before_accepting(self):
        pawn = "Player_FP_C test-owner"

        def frame(sequence, opened, state):
            return {
                "map": wire.BOROUGH,
                "pawns": {"local": {"name": pawn}},
                "native_wire_board": {"map": wire.BOROUGH, "pawn": pawn, "board": wire.BOARD,
                                      "quest": wire.QUEST, "sequence": sequence, "open": opened, "state": state},
            }

        def request(sequence, opened, kind):
            return [(sequence, opened, kind, wire.BOROUGH, pawn, wire.BOARD, wire.QUEST)]

        bridge = SimpleNamespace(input_namespace=uuid.uuid4(), native_wire_board_requests=Mock(), command=AsyncMock())
        control = SimpleNamespace(event=Mock())
        view = wire.WireBoardView(bridge, control)
        proof = {"map": wire.BOROUGH, "board": wire.BOARD, "id": wire.QUEST, "pawn": "Player_FP_C authority"}
        action = AsyncMock(return_value={"native_wire_quest": {**proof, "state": "missing"}})
        bridge.native_wire_board_requests.return_value = request(1, 1, "view")
        await view.sync(frame(0, 0, "armed"), "epoch", True, action)
        action.assert_not_awaited()

        bridge.native_wire_board_requests.return_value = []
        bridge.command.return_value = frame(1, 1, "offer")
        await view.sync(frame(1, 1, "loading"), "epoch", True, action)
        self.assertEqual([call.args[0] for call in action.await_args_list], ["native-wire-quest-preflight"])

        bridge.native_wire_board_requests.return_value = request(2, 1, "start")
        bridge.command.return_value = frame(2, 1, "missing")
        action.return_value = {"native_wire_quest": {**proof, "state": "active"}}
        await view.sync(frame(2, 1, "starting"), "epoch", True, action)
        await view.sync(frame(2, 1, "starting"), "epoch", True, action)
        self.assertEqual([call.args[0] for call in action.await_args_list],
                         ["native-wire-quest-preflight", "native-quest-start", "native-wire-quest-preflight"])

        bridge.native_wire_board_requests.return_value = request(3, 1, "turnin")
        bridge.command.return_value = frame(3, 1, "unavailable")
        await view.sync(frame(3, 1, "redeeming"), "epoch", True, action)
        self.assertEqual(action.await_count, 3)
        self.assertIn("native_wire_board_stale_confirmation",
                      [call.kwargs.get("reason") for call in control.event.call_args_list])

    async def test_selection_and_redemption_are_bound_to_the_exact_board_and_contract(self):
        pawn = "Player_FP_C receiving-client"
        computer = wire.native_computer_board.QUEST_ID
        bridge = SimpleNamespace(input_namespace=uuid.uuid4(), native_wire_board_requests=Mock(), command=AsyncMock())
        action = AsyncMock()
        view = wire.WireBoardView(bridge, SimpleNamespace(event=Mock()))

        async def press(area, quest, sequence, opened, kind, expected):
            board = wire.BOARDS[area]
            scope = {"map": area, "pawn": pawn, "board": board, "quest": quest, "sequence": sequence, "open": opened}
            snapshot = {"map": area, "pawns": {"local": {"name": pawn}},
                        "native_wire_board": {**scope, "state": wire.WAITING[kind]}}
            bridge.native_wire_board_requests.return_value = [(sequence, opened, kind, area, pawn, board, quest)]
            bridge.command.return_value = {**snapshot, "native_wire_board": {**scope, "state": expected}}
            result = await view.sync(snapshot, area, True, action)
            return result["native_wire_board"]["state"]

        borough = wire.BOROUGH
        action.return_value = {"native_wire_quest": {"map": borough, "board": wire.BOARD, "id": wire.QUEST, "state": "missing"}}
        self.assertEqual(await press(borough, wire.QUEST, 1, 1, "view", "offer"), "offer")
        self.assertEqual(await press(borough, computer, 2, 1, "start", "unavailable"), "unavailable")
        self.assertEqual(action.await_count, 1)

        proof = {"quest": computer, "step_after": 1, "objective_guid": "A" * 32}
        action.return_value = {"native_computer_board": {**proof, "map": borough, "board": wire.BOARD, "can_turn_in": False}}
        self.assertEqual(await press(borough, computer, 3, 3, "view", "elsewhere"), "elsewhere")
        self.assertEqual(await press(borough, computer, 4, 3, "turnin", "unavailable"), "unavailable")
        self.assertEqual(action.await_count, 2)

        scientist = wire.SCIENTIST_SHOP
        action.return_value = {"native_computer_board": {
            **proof, "map": scientist, "board": wire.BOARDS[scientist], "can_turn_in": True,
        }}
        photo = wire.native_turret_photo.QUEST_ID
        self.assertEqual(await press(scientist, photo, 5, 5, "view", "unavailable"), "loading")
        self.assertEqual(action.await_count, 2)
        self.assertEqual(await press(scientist, computer, 6, 6, "view", "ready"), "ready")
        action.return_value = {"quest_id": computer, "step": -10}
        self.assertEqual(await press(scientist, computer, 7, 6, "turnin", "completed"), "completed")
        self.assertEqual(action.await_args.args[0::2], ("native-quest-turnin", computer))

    async def test_photo_menu_tracks_the_stock_offer_and_final_step(self):
        view = wire.WireBoardView(None, None)
        quest = wire.native_turret_photo.QUEST_ID
        action = AsyncMock(side_effect=wire.party.RuleError("stock_turret_photo_quest_not_offered"))
        self.assertEqual(await view._inspect(wire.BOROUGH, wire.BOARD, quest, "event", action), "not_offered")
        action.side_effect = None
        proof = {"map": wire.BOROUGH, "target": wire.BOARD, "quest": quest}
        for step, expected in ((None, "offer"), (1, "missing"), (2, "missing"), (3, "ready"), (-10, "completed")):
            action.return_value = {"native_turret_photo": {**proof, "step_after": step}}
            self.assertEqual(await view._inspect(wire.BOROUGH, wire.BOARD, quest, "event", action), expected)


    async def test_lake_jammer_menu_uses_the_exact_stock_board_and_objective_step(self):
        view = wire.WireBoardView(None, None)
        spec = wire.LAKE_JAMMER
        self.assertIn(spec.quest, wire.QUESTS[spec.board_map])
        self.assertEqual(spec.board, wire.BOARDS[spec.board_map])
        self.assertNotIn(spec.quest, wire.QUESTS[wire.BOROUGH])
        action = AsyncMock(side_effect=wire.party.RuleError("stock_lake_jammer_quest_not_offered"))
        self.assertEqual(await view._inspect(spec.board_map, spec.board, spec.quest, "event", action), "not_offered")
        action.side_effect = None
        proof = {"map": spec.board_map, "board": spec.board, "quest": spec.quest}
        for step, expected in ((None, "offer"), (1, "missing"), (2, "ready"), (-7, "completed"), (-10, "completed")):
            action.return_value = {spec.key: {**proof, "step_after": step}}
            self.assertEqual(await view._inspect(spec.board_map, spec.board, spec.quest, "event", action), expected)
        with self.assertRaisesRegex(RuntimeError, "did not identify the selected stock contract"):
            await view._inspect(wire.BOROUGH, wire.BOARD, spec.quest, "event", action)

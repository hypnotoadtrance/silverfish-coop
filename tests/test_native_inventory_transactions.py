import tempfile
import time
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import AsyncMock, Mock, patch

from tools.silverfish import native_computer_board, native_finite_shop, native_inventory, party
from tools.silverfish.campaign import CampaignStore
from tools.silverfish.control import Control
from tools.silverfish.guest_weapon_profiles import NINE_MM_BALL
from tools.silverfish.local_bridge import LocalCommandNotSubmitted
from tools.silverfish.multi_host import MultiHost
from tools.silverfish.native_tape_profiles import BLANK_CLASS
from tools.silverfish.runtime import Bridge, read_json, write_json
from tools.silverfish.service import Host
from tools.silverfish.travel import OBSERVATORY, SCIENTIST_SHOP


GUEST, PAWN, HOST_PAWN = "guest-character", "exact guest pawn", "exact host pawn"
GUID, OPERATION_ID = "A" * 32, "b" * 32


class NativeInventoryTransactionTests(unittest.IsolatedAsyncioTestCase):
    def host_without_fresh_guest_frame(self, area):
        state = party.new_party()
        for character in ("host", GUEST):
            party.add_player(state, character)
        state["economy"]["wallet"] = 1000

        async def checkpoint(bridge, proposed=None, *, require_guest_frames=frozenset()):
            if require_guest_frames:
                raise RuntimeError("The checkpoint would omit a newly modified detached guest save")
            return 10 if proposed is None else 11

        return SimpleNamespace(
            native_zones=True, native_guest=True, native_profile=True, stopping=False, transitioning=False,
            native_checkpoint_unsafe=False, last_seen=time.monotonic(), zone_epoch="e" * 32, party=state, control=Mock(),
            last_game={"state": "hosting", "map": area, "pawns": {"local": {"name": HOST_PAWN}}},
            native_recipients=lambda: {GUEST: {"pawn": PAWN, "connected": True}},
            roles=lambda: {"host": "host", "guest": GUEST},
            checkpoint_native=AsyncMock(side_effect=checkpoint), native_pickup=Mock(),
        )

    def shop_frame(self, area, pawn, state, wallet_delta=0, *, item=None, guid=GUID, value=125, price=125, source=None):
        if item is None:
            item = native_finite_shop.CAMERA if area == SCIENTIST_SHOP else "/Game/Classes/Items/Item_Bandage.Item_Bandage_C"
        if source is None:
            source = "backpack" if state in {"sale-quote", "sold"} else "limited"
        offer = {"guid": guid, "class_path": item, "quantity": 1, "value": value, "price": price,
                 "source": source, "ammo": 0, "weight": 1, "never_drop": False, "stackable": False}
        return {"state": "hosting", "map": area, "native_finite_shop": {
            "state": state, "map": area, "pawn": pawn, "actor": native_finite_shop.MERCHANTS[area],
            "wallet_before": 1000, "wallet_after": 1000 + wallet_delta,
            "merchant_cash_before": 500, "merchant_cash_after": 500 - wallet_delta,
            "offers": [offer], "count": 1,
        }}

    async def test_unequip_retains_detached_inventory_and_replays_one_receipt(self):
        host = self.host_without_fresh_guest_frame(OBSERVATORY)
        host.last_game.update({native_inventory.UNEQUIP_CAPABILITY: 1, "native_guest_save_retention": True})
        host.pending_guest_saves = {GUEST: (PAWN,)}
        proof = {"map": OBSERVATORY, "pawn": PAWN, "state": "unequipped", "guid": GUID, "slot": 1, "ammo": 3}
        bridge = SimpleNamespace(command=AsyncMock(return_value={**host.last_game, native_inventory.UNEQUIP_KEY: proof}))
        args = (host, bridge, GUEST, f"{GUID}|1", OPERATION_ID)
        result = await native_inventory.store_equipment(*args, unequip=True)
        self.assertEqual(result[native_inventory.UNEQUIP_KEY], dict(proof, owner=GUEST))
        self.assertEqual(await native_inventory.store_equipment(*args, unequip=True), result)
        with self.assertRaisesRegex(party.RuleError, "operation_id_conflict"):
            await native_inventory.store_equipment(host, bridge, GUEST, f"{GUID}|2", OPERATION_ID, unequip=True)
        bridge.command.assert_awaited_once_with(native_inventory.UNEQUIP, PAWN, GUID, "1", timeout=6)
        host.checkpoint_native.assert_not_awaited()
        self.assertFalse(host.native_checkpoint_unsafe)

    async def test_inventory_action_replies_leave_the_cached_world_snapshot_available(self):
        host = self.host_without_fresh_guest_frame(OBSERVATORY)
        original = host.last_game
        original.update({native_inventory.UNEQUIP_CAPABILITY: 1, "native_guest_save_retention": True})
        host.pending_guest_saves = {GUEST: (PAWN,)}
        seen_at = host.last_seen
        bridge = Bridge(Path("unused"), None)
        bridge._local_status = original
        bandage = "/Game/Classes/Items/Item_Bandage.Item_Bandage_C"
        pistol = "/Game/Classes/Weapons/Wep_Revolver_9mm.Wep_Revolver_9mm_C"
        new_guid = "C" * 32
        rows = {
            native_inventory.SPLIT: (GUID, new_guid, bandage, "5", "3", "2"),
            native_inventory.MERGE: (GUID, new_guid, bandage, "3", "5", "2"),
            native_inventory.TAKE_AMMO: (GUID, new_guid, NINE_MM_BALL.item_path, "3", "0", "3", pistol),
            native_inventory.SORT: ("sorted", "2"),
            native_inventory.STORE_EQUIPMENT: (GUID, "1", pistol, "-"),
            native_inventory.UNEQUIP: (GUID, "1", pistol, "3"),
        }

        async def reply(request, timeout):
            nonce, action, pawn, *_ = request.decode().rstrip("\n").split("\t")
            change = "\t".join((action, OBSERVATORY, PAWN, *rows[action]))
            return (native_inventory.ACTION_REPLY_HEADER + f"schema\t1\nseq\t42\nack\t{nonce}\taccepted\tverified\n"
                    f"session\thost\thosting\t{OBSERVATORY}\t1\t0\n{change}\n")

        bridge.local_bridge = SimpleNamespace(command=reply)
        for action, key in native_inventory.ACTION_KEYS.items():
            with self.subTest(action=action):
                received = await bridge.command(action, PAWN)
                self.assertEqual((received[key]["map"], received[key]["pawn"]), (OBSERVATORY, PAWN))
                self.assertLess(received[native_inventory.ACTION_REPLY_BYTES], 512)
        with self.assertRaisesRegex(RuntimeError, "did not verify the exact stock change"):
            await bridge.command(native_inventory.MERGE, HOST_PAWN)
        result = await native_inventory.store_equipment(
            host, bridge, GUEST, f"{GUID}|1", OPERATION_ID, unequip=True)
        self.assertEqual(result[native_inventory.UNEQUIP_KEY]["ammo"], 3)
        self.assertLess(host.control.event.call_args.kwargs["bridge_reply_bytes"], 512)
        self.assertIs(bridge._local_status, original)
        self.assertIs(host.last_game, original)
        self.assertEqual(host.last_seen, seen_at)
        host.checkpoint_native.assert_not_awaited()

    async def test_reported_quick_slot_move_accepts_stale_downed_state_for_current_visit_only(self):
        routes = ((native_inventory.STORE_EQUIPMENT, native_inventory.STORE_CAPABILITY, native_inventory.STORE_KEY),
                  (native_inventory.UNEQUIP, native_inventory.UNEQUIP_CAPABILITY, native_inventory.UNEQUIP_KEY))
        for action, capability, key in routes:
            with self.subTest(action=action):
                host = self.host_without_fresh_guest_frame(OBSERVATORY)
                host.zone_epoch = "e" * 32
                host.last_game.update({capability: 1, "native_guest_save_retention": True})
                host.pending_guest_saves = {GUEST: (PAWN,)}
                host.party["players"][GUEST]["downed"] = True
                unequip = action == native_inventory.UNEQUIP
                proof = {"map": OBSERVATORY, "pawn": PAWN, "guid": GUID, "slot": 1}
                if unequip:
                    proof.update(state="unequipped", ammo=3)
                bridge = SimpleNamespace(command=AsyncMock(return_value={**host.last_game, key: proof}))
                target = f"{GUID}|1"
                for invalid, reason in ((target, "refused_downed_or_respawning"), (f"{target}|{'d' * 32}", "visit_expired")):
                    with self.assertRaisesRegex(party.RuleError, reason):
                        await native_inventory.store_equipment(host, bridge, GUEST, invalid, OPERATION_ID, unequip=unequip)
                args = (host, bridge, GUEST, f"{target}|{host.zone_epoch}", OPERATION_ID)
                settled = await native_inventory.store_equipment(*args, unequip=unequip)
                self.assertEqual(settled[key], dict(proof, owner=GUEST, reported=True))
                self.assertEqual(await native_inventory.store_equipment(*args, unequip=unequip), settled)
                bridge.command.assert_awaited_once_with(action, PAWN, GUID, "1", "reported", timeout=6)
                host.checkpoint_native.assert_not_awaited()

    async def test_guest_shop_buy_and_sale_require_the_inventory_frame_with_wallet_and_receipt(self):
        for action, before, after, delta in (("buy", "listed", "purchased", -125), ("sell", "sale-quote", "sold", 125)):
            with self.subTest(action=action):
                host = self.host_without_fresh_guest_frame(OBSERVATORY)
                bridge = SimpleNamespace(command=AsyncMock(side_effect=[
                    self.shop_frame(OBSERVATORY, PAWN, before), self.shop_frame(OBSERVATORY, PAWN, after, delta),
                ]))
                with self.assertRaisesRegex(RuntimeError, "omit a newly modified detached guest save"):
                    await native_finite_shop.perform(host, bridge, GUEST, "native-finite-shop-" + action,
                                                     f"{GUID}@125", OPERATION_ID)
                commit = host.checkpoint_native.await_args
                self.assertEqual(commit.kwargs["require_guest_frames"], {GUEST})
                self.assertEqual(commit.args[1]["economy"]["wallet"], 1000 + delta)
                self.assertEqual(commit.args[1]["receipts"][GUEST][0]["id"], OPERATION_ID)
                self.assertEqual(host.party["economy"]["wallet"], 1000)
                self.assertEqual(host.party["receipts"], {})
                self.assertTrue(host.native_checkpoint_unsafe and host.stopping)
                host.native_pickup.forget_committed_row.assert_not_called()

    async def test_canonical_host_purchase_and_read_only_shop_operations_require_no_guest_frame(self):
        for action, target, result in (("list", None, "listed"), ("sale-quote", GUID, "sale-quote")):
            host = self.host_without_fresh_guest_frame(OBSERVATORY)
            bridge = SimpleNamespace(command=AsyncMock(return_value=self.shop_frame(OBSERVATORY, PAWN, result)))
            await native_finite_shop.perform(host, bridge, GUEST, "native-finite-shop-" + action, target, OPERATION_ID)
            host.checkpoint_native.assert_not_awaited()

        host = self.host_without_fresh_guest_frame(SCIENTIST_SHOP)
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[
            self.shop_frame(SCIENTIST_SHOP, HOST_PAWN, "listed"),
            self.shop_frame(SCIENTIST_SHOP, HOST_PAWN, "purchased", -125),
        ]))
        result = await native_finite_shop.perform(host, bridge, "host", "native-finite-shop-buy", f"{GUID}@125", OPERATION_ID)
        self.assertEqual(result["native_finite_purchase"]["wallet_after"], 875)
        self.assertEqual(host.checkpoint_native.await_args.kwargs.get("require_guest_frames", frozenset()), frozenset())

    async def test_resident_trade_drops_quote_if_guest_or_visit_changes_during_retention(self):
        area, action = OBSERVATORY, "native-finite-shop-buy"
        actor = native_finite_shop.MERCHANTS[area]
        for changed in ("disconnect", "pawn", "epoch", "save"):
            with self.subTest(changed=changed):
                host = self.host_without_fresh_guest_frame(area)
                host.resident_native_host = True
                host.last_game["save_scope"] = "1" * 32
                participants = host.native_recipients()
                host.native_recipients = lambda: participants
                listing = self.shop_frame(area, PAWN, "listed")
                purchase = self.shop_frame(area, PAWN, "purchased", wallet_delta=-125)
                offer = purchase["native_finite_shop"]["offers"][0]
                purchase["native_finite_shop"]["inventory_row"] = {"guid": GUID, "class_path": offer["class_path"],
                                                                   "text": "(Stack=1)"}
                for frame in (listing, purchase):
                    frame[native_finite_shop.REPLY] = True
                bridge = SimpleNamespace(local_bridge=object(), command=AsyncMock(side_effect=[listing, purchase]))

                async def retain(*args):
                    if changed == "disconnect":
                        participants[GUEST]["connected"] = False
                    elif changed == "pawn":
                        participants[GUEST]["pawn"] = "replacement pawn"
                    elif changed == "epoch":
                        host.zone_epoch = "f" * 32
                    else:
                        host.last_game["save_scope"] = "2" * 32
                    return True

                with patch.object(native_inventory, "retain_guest_save", side_effect=retain):
                    with self.assertRaisesRegex(party.RuleError, "native_finite_shop_scope_changed"):
                        await native_finite_shop.perform(host, bridge, GUEST, action, f"{GUID}@125", OPERATION_ID,
                                                         merchant=actor)
                bridge.command.assert_awaited_once_with("native-finite-shop-list", PAWN, actor, timeout=6)
                host.checkpoint_native.assert_not_awaited()
                self.assertEqual(host.party["economy"]["wallet"], 1000)
                self.assertFalse(host.party["receipts"])
                self.assertFalse(host.stopping or host.native_checkpoint_unsafe)

    async def test_resident_trade_reports_busy_before_a_mutation_can_start(self):
        area, action = OBSERVATORY, "native-finite-shop-buy"
        actor = native_finite_shop.MERCHANTS[area]
        for blocked in ("quote", "retain"):
            with self.subTest(blocked=blocked):
                host = self.host_without_fresh_guest_frame(area)
                host.resident_native_host = True
                listing = dict(self.shop_frame(area, PAWN, "listed"), **{native_finite_shop.REPLY: True})
                busy = LocalCommandNotSubmitted("game did not claim trade preflight")
                command = AsyncMock(side_effect=[busy if blocked == "quote" else listing])
                bridge = SimpleNamespace(local_bridge=object(), command=command)
                with patch.object(native_inventory, "retain_guest_save", side_effect=busy) as retain:
                    with self.assertRaisesRegex(party.RuleError, "finite_shop_refused_bridge_busy"):
                        await native_finite_shop.perform(host, bridge, GUEST, action, f"{GUID}@125", OPERATION_ID,
                                                         merchant=actor)
                self.assertEqual(retain.await_count, int(blocked == "retain"))
                command.assert_awaited_once_with("native-finite-shop-list", PAWN, actor, timeout=6)
                host.checkpoint_native.assert_not_awaited()
                self.assertFalse(host.stopping or host.native_checkpoint_unsafe)

    async def test_resident_purchase_recovers_the_minted_item_after_an_incomplete_reply_and_readback_timeout(self):
        host = self.host_without_fresh_guest_frame(OBSERVATORY)
        host.resident_native_host = True
        host.last_game["native_guest_save_retention"] = True
        host.pending_guest_saves = {GUEST: (PAWN,)}
        cached_game = host.last_game
        action = "native-finite-shop-buy"
        actor = native_finite_shop.MERCHANTS[OBSERVATORY]
        minted = "C" * 32
        weapon = "/Game/Classes/Weapons/Wep_Revolver_9mm.Wep_Revolver_9mm_C"
        item = {"guid": minted, "class_path": weapon, "text": '(Ammo=4,Example="É")'}
        commands = []

        def compact_report(nonce, state, guid, wallet, cash):
            return (
                f"{native_finite_shop.REPLY}\t1\t{nonce}\thosting\t{OBSERVATORY}\taccepted\tverified\n"
                f"native-finite-shop\t{state}\t{OBSERVATORY}\t{PAWN}\t{actor}\t1000\t{wallet}\t500\t{cash}\t1\n"
                f"native-finite-shop-item\t{guid}\t{weapon}\t1\t125\t125\tshelf\t4\t1\t0\t0\n"
            )

        async def game(command, *arguments, timeout, command_id=None):
            commands.append((command, command_id))
            nonce = command_id or "1" * 32
            if command.endswith("-list"):
                raw = compact_report(nonce, "listed", GUID, 1000, 500)
            else:
                raw = compact_report(nonce, "purchased", minted, 875, 625)
                if command == native_finite_shop.RECOVER:
                    if sum(kind == command for kind, _ in commands) == 1:
                        raise TimeoutError("readback expired")
                    raw += f"{native_finite_shop.PURCHASED_ROW}\t{minted}\t{weapon}\t{item['text']}\n"
                    raw += "wallet\t875\n"
            return native_finite_shop.parse_resident_reply(raw, (nonce, command, *arguments))

        bridge = SimpleNamespace(local_bridge=object(), command=AsyncMock(side_effect=game))
        arguments = (host, bridge, GUEST, action, f"{GUID}@125", OPERATION_ID)
        result = await native_finite_shop.perform(*arguments, merchant=actor)
        self.assertEqual(result["native_finite_purchase"]["inventory_row"], item)
        self.assertEqual(host.party["receipts"][GUEST][0]["result"], result)
        self.assertEqual(await native_finite_shop.perform(*arguments, merchant=actor), result)
        self.assertEqual([command for command, _ in commands],
                         ["native-finite-shop-list", action, native_finite_shop.RECOVER, native_finite_shop.RECOVER])
        self.assertIsNotNone(commands[1][1])
        self.assertEqual({nonce for _, nonce in commands[1:]}, {commands[1][1]})
        self.assertEqual(host.last_game, {**cached_game, "native_wallet": 875, native_finite_shop.STOCK_REVISION: {}})
        self.assertEqual(host.party["economy"]["wallet"], 875)
        self.assertFalse(host.stopping or host.native_checkpoint_unsafe)
        host.checkpoint_native.assert_not_awaited()

    async def test_partial_ammo_sale_recovers_current_balance_and_survives_unrelated_receipt_rollover(self):
        host = self.host_without_fresh_guest_frame(OBSERVATORY)
        host.resident_native_host = True
        host.last_game.update(save_scope="3" * 32, native_guest_save_retention=True)
        host.pending_guest_saves = {GUEST: (PAWN,)}
        actor = native_finite_shop.MERCHANTS[OBSERVATORY]
        action, sold = "native-finite-shop-sell", "C" * 32
        ammo = NINE_MM_BALL.item_path
        calls = []

        async def game(command, *arguments, timeout, command_id=None):
            calls.append(command)
            nonce = command_id or "1" * 32
            header = f"{native_finite_shop.REPLY}\t1\t{nonce}\thosting\t{OBSERVATORY}\taccepted\tverified\n"
            if command == action:
                raise TimeoutError("lost sale receipt")
            if command == native_finite_shop.ACTIONS[2]:
                raw = (f"native-finite-shop\tsale-quote\t{OBSERVATORY}\t{PAWN}\t{actor}\t1000\t1000\t500\t500\t1\n"
                       f"native-finite-shop-item\t{GUID}\t{ammo}\t10\t30\t30\tbackpack\t10\t1\t0\t1\t1\n")
            else:
                raw = (f"native-finite-shop\tsold\t{OBSERVATORY}\t{PAWN}\t{actor}\t1000\t1012\t500\t488\t1\n"
                       f"native-finite-shop-item\t{sold}\t{ammo}\t4\t12\t12\tbackpack\t4\t0.4\t0\t1\t1\n"
                       f"{native_finite_shop.REMAINING_ROW}\t{GUID}\t{ammo}\t(Ammo=6)\n")
                if calls.count(command) > 1:
                    raw += "wallet\t-3\n"
            return native_finite_shop.parse_resident_reply(header + raw, (nonce, command, *arguments))

        bridge = SimpleNamespace(local_bridge=True, command=game)
        args = host, bridge, GUEST, action, f"{GUID}@12/4", OPERATION_ID
        options = {"merchant": actor, "screen": 2}
        first = await native_finite_shop.perform(*args, **options)
        self.assertEqual(calls, [native_finite_shop.ACTIONS[2], action, native_finite_shop.RECOVER, native_finite_shop.RECOVER])
        self.assertEqual(host.party["economy"]["wallet"], -3)
        self.assertEqual(host.last_game["native_wallet"], -3)
        self.assertEqual(first["native_finite_sale"]["remaining_quantity"], 6)
        self.assertEqual(first["native_finite_sale"]["inventory_remainder"]["text"], "(Ammo=6)")
        host.party["receipts"][GUEST] = [{"id": f"{n:032x}"} for n in range(party.RECENT_ACTIONS)]
        host.party["economy"]["wallet"] = 29
        self.assertEqual(await native_finite_shop.perform(*args, **options), first)
        with self.assertRaisesRegex(party.RuleError, "operation_id_conflict"):
            await native_finite_shop.perform(*args, merchant=actor, screen=3)
        with patch.dict(host.last_game, save_scope="4" * 32), self.assertRaisesRegex(party.RuleError, "operation_id_conflict"):
            await native_finite_shop.perform(*args, **options)
        self.assertEqual(len(calls), 4)
        self.assertEqual(host.party["economy"]["wallet"], 29)
        host.native_pickup.forget_committed_row.assert_called_once_with(GUEST, GUID)
        host.checkpoint_native.assert_not_awaited()

    async def test_lost_cash_refusal_cannot_become_a_purchase_after_another_player_releases_stock(self):
        host = self.host_without_fresh_guest_frame(OBSERVATORY)
        host.resident_native_host = True
        host.last_game.update(save_scope="3" * 32, native_guest_save_retention=True)
        host.pending_guest_saves = {GUEST: (PAWN,)}
        actor = native_finite_shop.MERCHANTS[OBSERVATORY]
        reason = native_finite_shop.HOST_TRADING
        listing = self.shop_frame(OBSERVATORY, PAWN, "listed")
        listing[native_finite_shop.REPLY] = True
        bridge = SimpleNamespace(local_bridge=True, command=AsyncMock(side_effect=[listing, RuntimeError(reason)]))
        for _ in range(2):
            with self.assertRaisesRegex(party.RuleError, reason):
                await native_finite_shop.perform(host, bridge, GUEST, "native-finite-shop-buy", f"{GUID}@125",
                                                 OPERATION_ID, merchant=actor, screen=2)
        self.assertEqual(bridge.command.await_count, 2)
        self.assertEqual(host.party["economy"]["wallet"], 1000)
        self.assertFalse(host.stopping or host.native_checkpoint_unsafe)

    async def test_full_cash_history_still_replays_outcomes_until_the_next_zone(self):
        host = self.host_without_fresh_guest_frame(OBSERVATORY)
        host.resident_native_host = True
        host.last_game.update(save_scope="3" * 32, native_guest_save_retention=True)
        actor = native_finite_shop.MERCHANTS[OBSERVATORY]
        bridge = SimpleNamespace(local_bridge=True, command=AsyncMock(side_effect=RuntimeError(native_finite_shop.HOST_TRADING)))
        args = host, bridge, GUEST, "native-finite-shop-buy", f"{GUID}@125"
        with patch.object(native_finite_shop, "_MAX_TRADES_PER_VISIT", 1):
            for operation, reason in ((OPERATION_ID, native_finite_shop.HOST_TRADING),
                                      ("c" * 32, "native_finite_shop_operation_capacity"),
                                      (OPERATION_ID, native_finite_shop.HOST_TRADING)):
                with self.assertRaisesRegex(party.RuleError, reason):
                    await native_finite_shop.perform(*args, operation, merchant=actor, screen=2)
            bridge.command.assert_awaited_once()
            host.zone_epoch = "8" * 32
            with self.assertRaisesRegex(party.RuleError, native_finite_shop.HOST_TRADING):
                await native_finite_shop.perform(*args, "c" * 32, merchant=actor, screen=2)
            self.assertEqual(bridge.command.await_count, 2)

    async def test_cash_confirmation_crossing_a_save_change_only_publishes_in_the_original_save(self):
        host = self.host_without_fresh_guest_frame(OBSERVATORY)
        host.resident_native_host = True
        host.last_game.update(save_scope="3" * 32, native_guest_save_retention=True)
        host.pending_guest_saves = {GUEST: (PAWN,)}
        actor = native_finite_shop.MERCHANTS[OBSERVATORY]
        listing = self.shop_frame(OBSERVATORY, PAWN, "sale-quote")
        sold = self.shop_frame(OBSERVATORY, PAWN, "sold", 125)
        listing[native_finite_shop.REPLY] = sold[native_finite_shop.REPLY] = True

        async def command(action, *args, **kwargs):
            if action == native_finite_shop.ACTIONS[2]:
                return listing
            if action == native_finite_shop.RECOVER:
                return dict(sold, native_wallet=1175)
            host.last_game["save_scope"] = "4" * 32
            return sold

        bridge = SimpleNamespace(local_bridge=True, command=AsyncMock(side_effect=command))
        args = host, bridge, GUEST, "native-finite-shop-sell", f"{GUID}@125", OPERATION_ID
        with self.assertRaisesRegex(party.RuleError, native_finite_shop.PENDING):
            await native_finite_shop.perform(*args, merchant=actor, screen=2)
        with self.assertRaisesRegex(party.RuleError, native_finite_shop.PENDING):
            await native_finite_shop.perform(*args[:-1], "c" * 32, merchant=actor, screen=2)
        await native_finite_shop.reconcile(host, bridge)
        self.assertEqual(host.party["economy"]["wallet"], 1000)
        host.native_pickup.forget_committed_row.assert_not_called()
        host.last_game["save_scope"] = "3" * 32
        await native_finite_shop.reconcile(host, bridge)
        self.assertEqual(host.party["economy"]["wallet"], 1175)
        host.native_pickup.forget_committed_row.assert_called_once_with(GUEST, GUID)
        host.party["receipts"][GUEST].clear()  # general-purpose receipts can roll over before a retry
        result = await native_finite_shop.perform(*args, merchant=actor, screen=2)
        self.assertEqual(result["native_finite_sale"]["wallet_after"], 1125)
        self.assertEqual(bridge.command.await_count, 3)

    async def test_unconfirmed_cash_trade_recovers_without_host_exit_after_guest_disconnect(self):
        area, action = OBSERVATORY, "native-finite-shop-buy"
        actor = native_finite_shop.MERCHANTS[area]
        for refusal in (None, "finite_shop_refused_host_is_trading"):
            with self.subTest(refusal=refusal):
                host = self.host_without_fresh_guest_frame(area)
                host.resident_native_host = True
                host.last_game.update(save_scope="3" * 32, native_guest_save_retention=True)
                host.pending_guest_saves = {GUEST: (PAWN,)}
                listing = dict(self.shop_frame(area, PAWN, "listed"), **{native_finite_shop.REPLY: True})
                item = listing["native_finite_shop"]["offers"][0]["class_path"]
                did_mutate = 0

                async def game(command, *arguments, timeout, command_id=None, update_status=True):
                    nonlocal did_mutate
                    if command == native_finite_shop.ACTIONS[0]:
                        return listing
                    if command == action:
                        did_mutate += 1
                        raise TimeoutError("mutation reply lost")
                    if update_status:
                        raise TimeoutError("immediate receipt read lost")
                    header = f"{native_finite_shop.REPLY}\t1\t{command_id}\thosting\t{area}"
                    if refusal:
                        raw = f"{header}\terror\t{refusal}\n"
                    else:
                        raw = (
                            f"{header}\taccepted\tverified\n"
                            f"native-finite-shop\tpurchased\t{area}\t{PAWN}\t{actor}\t1000\t875\t500\t625\t1\n"
                            f"native-finite-shop-item\t{GUID}\t{item}\t1\t125\t125\tlimited\t0\t1\t0\t0\n"
                            f"{native_finite_shop.PURCHASED_ROW}\t{GUID}\t{item}\t(Ammo=0)\n"
                            "wallet\t913\n"
                        )
                    return native_finite_shop.parse_resident_reply(raw, (command_id, command, *arguments))

                bridge = SimpleNamespace(local_bridge=object(), command=AsyncMock(side_effect=game))
                arguments = host, bridge, GUEST, action, f"{GUID}@125"
                for operation in (OPERATION_ID, OPERATION_ID, "9" * 32):
                    with self.assertRaisesRegex(party.RuleError, native_finite_shop.PENDING):
                        await native_finite_shop.perform(*arguments, operation, merchant=actor)
                self.assertFalse(host.stopping or host.native_checkpoint_unsafe)
                self.assertFalse(host.party["receipts"])
                with self.assertRaisesRegex(party.RuleError, native_finite_shop.PENDING):
                    await Host.checkpoint_native(host, bridge)
                self.assertEqual(bridge.command.await_count, 4)
                host.last_game["save_scope"] = "4" * 32
                await native_finite_shop.reconcile(host, bridge)
                self.assertEqual(bridge.command.await_count, 4)
                host.last_game["save_scope"] = "3" * 32
                recipients = host.native_recipients
                host.native_recipients = lambda: {}
                await native_finite_shop.reconcile(host, bridge)
                self.assertIsNone(host.pending_shop_trade)
                self.assertEqual(host.party["economy"]["wallet"], 1000 if refusal else 913)
                host.native_recipients = recipients
                if refusal:
                    with self.assertRaisesRegex(party.RuleError, refusal):
                        await native_finite_shop.perform(*arguments, OPERATION_ID, merchant=actor)
                else:
                    result = await native_finite_shop.perform(*arguments, OPERATION_ID, merchant=actor)
                    self.assertEqual(result["native_finite_purchase"]["inventory_row"]["guid"], GUID)
                    self.assertEqual(result["native_finite_purchase"]["wallet_after"], 875)
                self.assertEqual(did_mutate, 1)
                self.assertEqual(bridge.command.await_count, 5)
                command, *reads = bridge.command.await_args_list[1:]
                self.assertEqual(len(reads), 3)
                for read in reads:
                    self.assertEqual(read.args, (native_finite_shop.RECOVER, *command.args))
                    self.assertEqual(read.kwargs["command_id"], command.kwargs["command_id"])
                host.checkpoint_native.assert_not_awaited()

    def test_resident_purchase_refuses_missing_duplicate_mismatched_or_truncated_typed_item(self):
        actor = native_finite_shop.MERCHANTS[OBSERVATORY]
        weapon = "/Game/Classes/Weapons/Wep_Revolver_9mm.Wep_Revolver_9mm_C"
        nonce = "1" * 32
        actions = ("native-finite-shop-buy", "native-finite-shop-buy-quantity")
        base = (
            f"{native_finite_shop.REPLY}\t1\t{nonce}\thosting\t{OBSERVATORY}\taccepted\tverified\n"
            f"native-finite-shop\tpurchased\t{OBSERVATORY}\t{PAWN}\t{actor}\t1000\t875\t500\t625\t1\n"
            f"native-finite-shop-item\t{GUID}\t{weapon}\t1\t125\t125\tlimited\t4\t1\t0\t0\n"
        )
        prefix = f"{native_finite_shop.PURCHASED_ROW}\t{GUID}\t{weapon}\t"
        row = prefix + "(Ammo=4)\n"
        invalid = {
            "missing": "",
            "duplicate": row + row,
            "guid": row.replace(GUID, "D" * 32),
            "class": row.replace(weapon, BLANK_CLASS),
            "delimiter": prefix + "(Ammo\t=4)\n",
            "truncated": prefix + "(Ammo=4\n",
            "oversized_utf8": prefix + "(" + "É" * 4096 + ")\n",
        }
        for action in actions:
            for case, suffix in invalid.items():
                with self.subTest(action=action, case=case), self.assertRaisesRegex(RuntimeError, "verify its stock rows"):
                    native_finite_shop.parse_resident_reply(base + suffix, (nonce, action, PAWN))
        with self.assertRaisesRegex(RuntimeError, "verify its stock rows"):
            native_finite_shop.parse_resident_reply(base.replace("\tpurchased\t", "\tlisted\t") + row,
                                                    (nonce, "native-finite-shop-list", PAWN))

    async def test_scientist_guest_blank_reuses_stock_quote_and_commits_minted_guid(self):
        host = self.host_without_fresh_guest_frame(SCIENTIST_SHOP)
        host.checkpoint_native = AsyncMock(side_effect=[10, 11])
        minted = "C" * 32
        blank = {"item": BLANK_CLASS, "value": 30, "price": 47, "source": "shelf"}
        listing = self.shop_frame(SCIENTIST_SHOP, PAWN, "listed", **blank)
        purchase = self.shop_frame(SCIENTIST_SHOP, PAWN, "purchased", -47, guid=minted, **blank)
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[listing, purchase]))

        purchase_action = (host, bridge, GUEST, "native-finite-shop-buy", f"{GUID}@47", OPERATION_ID)
        reply = await native_finite_shop.perform(*purchase_action)
        receipt = reply["native_finite_purchase"]
        self.assertEqual((receipt["offer_guid"], receipt["stock_source"], receipt["offers"][0]["guid"]),
                         (GUID, "stock_shelf", minted))
        self.assertEqual((receipt["wallet_after"], receipt["merchant_cash_after"]), (953, 547))
        bridge.command.assert_awaited_with("native-finite-shop-buy", PAWN, GUID, "1", "47", "1000", timeout=7)
        commit = host.checkpoint_native.await_args
        self.assertEqual(commit.kwargs["require_guest_frames"], {GUEST})
        self.assertEqual(commit.args[1]["receipts"][GUEST][0]["result"], reply)
        self.assertEqual(await native_finite_shop.perform(*purchase_action), reply)
        self.assertEqual((bridge.command.await_count, host.checkpoint_native.await_count), (2, 2))

    async def test_scientist_blank_host_report_and_reused_shelf_guid_fail_closed(self):
        blank = {"item": BLANK_CLASS, "value": 30, "price": 47, "source": "shelf"}
        host = self.host_without_fresh_guest_frame(SCIENTIST_SHOP)
        bridge = SimpleNamespace(command=AsyncMock(return_value=self.shop_frame(SCIENTIST_SHOP, HOST_PAWN, "listed", **blank)))
        with self.assertRaisesRegex(party.RuleError, "native_scientist_purchase_profile_unavailable"):
            await native_finite_shop.perform(host, bridge, "host", "native-finite-shop-buy", f"{GUID}@47", OPERATION_ID)
        host.checkpoint_native.assert_not_awaited()
        self.assertEqual(bridge.command.await_count, 1)

        host = self.host_without_fresh_guest_frame(SCIENTIST_SHOP)
        listing = self.shop_frame(SCIENTIST_SHOP, PAWN, "listed", **blank)
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[
            listing,
            self.shop_frame(SCIENTIST_SHOP, PAWN, "purchased", -47, **blank),
        ]))
        with self.assertRaisesRegex(RuntimeError, "GUID already in stock"):
            await native_finite_shop.perform(host, bridge, GUEST, "native-finite-shop-buy", f"{GUID}@47", OPERATION_ID)
        self.assertEqual(host.party["receipts"], {})
        self.assertEqual(host.checkpoint_native.await_count, 1)
        self.assertTrue(host.native_checkpoint_unsafe and host.stopping)

    @staticmethod
    def enqueue(control, identifier, action, **arguments):
        name = identifier * 32 + ".json"
        write_json(control.run / "requests" / name, {"generation": control.generation, "action": action, **arguments})
        return control.run / "responses" / name

    async def test_unsettled_shop_purchase_cannot_checkpoint_or_run_later_commands(self):
        root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        host = self.host_without_fresh_guest_frame(SCIENTIST_SHOP)
        wallet = 1000

        async def game_command(action, *args, **kwargs):
            nonlocal wallet
            if action == "native-finite-shop-list":
                return self.shop_frame(SCIENTIST_SHOP, HOST_PAWN, "listed")
            self.assertEqual(action, "native-finite-shop-buy")
            wallet -= 125
            return self.shop_frame(SCIENTIST_SHOP, HOST_PAWN, "purchased", -125)

        with Control(root / "run") as control, CampaignStore(root / "save") as store:
            async def checkpoint(_bridge, proposed=None, **kwargs):
                if proposed is not None:
                    raise OSError("simulated paired save failure")
                return store.save_world({"stock_wallet": wallet, "party": host.party})

            host.control = control
            host.checkpoint_native = AsyncMock(side_effect=checkpoint)
            bridge = SimpleNamespace(command=AsyncMock(side_effect=game_command), walk=AsyncMock())
            purchase = self.enqueue(control, "1", "native-finite-shop-buy", target=f"{GUID}@125")
            checkpoint_reply = self.enqueue(control, "2", "checkpoint")
            stop = self.enqueue(control, "3", "stop")
            walk = self.enqueue(control, "4", "walk", x=1, y=0, milliseconds=500)

            await Host.service_requests(host, bridge, None)

            self.assertEqual(read_json(purchase)["error"], "simulated paired save failure")
            self.assertEqual(wallet, 875)
            for reply in (checkpoint_reply, stop, walk):
                self.assertEqual(read_json(reply).get("error"), "native_checkpoint_unsafe")
            bridge.walk.assert_not_awaited()
            self.assertEqual(store.status()["revision"], 1)
            self.assertEqual(store.status()["world"]["stock_wallet"], 1000)
            self.assertEqual(store.status()["world"]["party"]["receipts"], {})
            self.assertTrue(host.stopping)

    async def test_orderly_stop_checkpoints_without_running_later_commands(self):
        root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        host = self.host_without_fresh_guest_frame(SCIENTIST_SHOP)
        host.checkpoint_native.side_effect = (4, 5)
        host.smg_holds = None
        bridge = SimpleNamespace(walk=AsyncMock())
        with Control(root / "run") as control:
            host.control = control
            checkpoint = self.enqueue(control, "1", "checkpoint")
            stop = self.enqueue(control, "2", "stop")
            walk = self.enqueue(control, "3", "walk", x=1, y=0, milliseconds=500)
            await Host.service_requests(host, bridge, None)
            self.assertEqual(read_json(checkpoint)["revision"], 4)
            self.assertEqual(read_json(stop)["revision"], 5)
            self.assertEqual(read_json(walk).get("error"), "host_stopping")
        self.assertEqual(host.checkpoint_native.await_count, 2)
        bridge.walk.assert_not_awaited()
        self.assertTrue(host.stopping)

    def test_concurrent_guest_interaction_and_disconnect_cannot_checkpoint_pending_mutation(self):
        host = self.host_without_fresh_guest_frame(SCIENTIST_SHOP)
        host.native_checkpoint_unsafe = True
        host.checkpoint = Mock()
        host.store = Mock()
        host.guest = {"guest_id": "peer", "character_id": GUEST, "lease_id": "lease", "disconnected": None}
        host.members = Mock(grace_seconds=90)
        host.released_trade_seats = {"peer": "released", "other-peer": "other-seat"}
        member = SimpleNamespace(character_id=GUEST, entered=True, binding=None)
        host.members.get.return_value = member
        host.members.disconnect.return_value = member
        host.enrollment = SimpleNamespace(pending=None)
        host.interrupt_departure_reports = Mock()
        host.consume_guest_leave = lambda guest_id: False

        with self.assertRaisesRegex(party.RuleError, "native_transaction_busy"):
            Host.act(host, GUEST, OPERATION_ID, "interact", None)
        Host.disconnected(host, "peer")
        host.store.disconnect.assert_called_once_with("lease")
        MultiHost.disconnected(host, "peer")
        host.members.disconnect.assert_called_once_with("peer", intentional=False)
        self.assertEqual(host.released_trade_seats, {"other-peer": "other-seat"})
        self.assertEqual([call.args for call in host.interrupt_departure_reports.call_args_list], [(GUEST,), (GUEST,)])
        host.checkpoint.assert_not_called()

        host.stopping = True
        create = {"action": "create-character", "name": "Second scout", "operation_id": OPERATION_ID}
        self.assertEqual(Host.guest_request(host, "peer", create), {"ok": False, "error": "native_checkpoint_unsafe"})
        host.store.create_linked_character.assert_not_called()

    async def test_computer_board_guest_turn_in_requires_the_consumed_board_frame(self):
        host = self.host_without_fresh_guest_frame(SCIENTIST_SHOP)
        host.party["native_quests"] = {native_computer_board.QUEST_ID: {"step": 1}}

        def board_frame(verb, step, cash, xp):
            return {"state": "hosting", "map": SCIENTIST_SHOP, "native_computer_board": {
                "operation": verb, "map": SCIENTIST_SHOP, "pawn": PAWN,
                "board": native_computer_board.BOARDS[SCIENTIST_SHOP], "quest": native_computer_board.QUEST_ID,
                "can_turn_in": True, "step_before": 1, "step_after": step,
                "cash_before": 1000, "cash_after": cash, "xp_before": 3, "xp_after": xp,
                "objective_guid": GUID, "objective_owner": "guest",
                "reputation": {faction: {"before": 0, "after": 0} for faction in native_computer_board.FACTIONS},
            }}

        bridge = SimpleNamespace(command=AsyncMock(side_effect=[
            board_frame(native_computer_board.PREFLIGHT, 1, 1000, 3), board_frame(native_computer_board.TURN_IN, -10, 1800, 4),
        ]))
        with self.assertRaisesRegex(RuntimeError, "omit a newly modified detached guest save"):
            await native_computer_board.turn_in(host, bridge, GUEST)
        commit = host.checkpoint_native.await_args
        self.assertEqual(commit.kwargs["require_guest_frames"], {GUEST})
        self.assertEqual(commit.args[1]["native_quests"][native_computer_board.QUEST_ID]["consumed_board"], GUID)
        self.assertEqual(host.party["native_quests"][native_computer_board.QUEST_ID], {"step": 1})
        self.assertEqual(host.party["economy"]["wallet"], 1000)
        self.assertFalse(host.transitioning)
        self.assertTrue(host.native_checkpoint_unsafe and host.stopping)

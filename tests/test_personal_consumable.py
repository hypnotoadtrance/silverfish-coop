from collections import deque
import time
import uuid
import unittest
from types import SimpleNamespace
from unittest.mock import AsyncMock, Mock, patch

from tools.silverfish import native_guest_consumable as consumable, native_guest_drop_record, native_inventory, party
from tools.silverfish.local_bridge import LocalCommandNotSubmitted, LocalCommandReplyUnavailable
from tools.silverfish.travel import OBSERVATORY


EPOCH = "12" * 16
OPERATION = "34" * 16
GUID = "56" * 16
CHARACTER = "a1e57cdc-94b2-41aa-9f47-c3890eb691dd"
PAWN = f"Player_FP_C {OBSERVATORY}.Observitory_P:PersistentLevel.Player_FP_C_3"
MODDED = "/ExamplePack/Items/Item_Meal.Item_Meal_C"


def use_preview(item=MODDED, before="2", after="1", food="4.25"):
    return [consumable.PERSONAL_PREVIEW, OBSERVATORY, PAWN, GUID, item, before, after, food, "6", "-1", "2"]


class PersonalConsumableTests(unittest.IsolatedAsyncioTestCase):
    def test_preview_requires_one_unrecognized_typed_use_and_bounded_vitals(self):
        preview = consumable.parse_personal(use_preview(), preview=True)
        self.assertEqual(consumable.personal_target(EPOCH, preview), f"{EPOCH}@{GUID}|{MODDED}|2|4.25,6,-1,2,0,0,0")
        for malformed in (use_preview(item=consumable.MRE_CLASS), use_preview(after="0"),
                          use_preview(food="nan"), use_preview(food="200.01")):
            with self.assertRaises(ValueError):
                consumable.parse_personal(malformed, preview=True)
        game = {"state": "connected", "map": OBSERVATORY, "pawns": {"local": {"name": PAWN}}}
        request = [native_guest_drop_record.STOCK_ACTION_ROW, OBSERVATORY, PAWN, EPOCH, "1",
                   consumable.PERSONAL_ENTRY, GUID, "1", "0"]
        self.assertEqual(native_guest_drop_record.parse_stock_action(request, game)["mode"], "use")

    async def test_guest_forwards_only_a_current_preview_of_the_selected_guid(self):
        game = {"state": "connected", "map": OBSERVATORY, "pawns": {"local": {"name": PAWN}}}
        preview = consumable.parse_personal(use_preview(), preview=True)
        receipt = dict(preview, state="used", owner=CHARACTER, epoch=EPOCH)
        client = SimpleNamespace(last_game=game, host_session="host", zone_epoch=EPOCH, suspended=False,
                                 needs_travel=False, server_transitioning=False, invite={"character_id": CHARACTER},
                                 transport=SimpleNamespace(game_access=True),
                                 bridge=SimpleNamespace(command=AsyncMock(return_value={
                                     **game, consumable.PERSONAL_PREVIEW_KEY: preview})),
                                 gameplay_action=AsyncMock(return_value={consumable.PERSONAL_KEY: receipt}))
        self.assertEqual(await consumable.settle_personal_preview(client, OBSERVATORY, EPOCH, OPERATION, GUID, "1"), receipt)
        client.gameplay_action.assert_awaited_once_with(
            consumable.PERSONAL, OPERATION, consumable.personal_target(EPOCH, preview))
        client.gameplay_action.reset_mock()
        client.zone_epoch = "78" * 16
        with self.assertRaisesRegex(ValueError, "personal consumable preview is no longer current"):
            await consumable.settle_personal_preview(client, OBSERVATORY, EPOCH, OPERATION, GUID, "1")
        client.gameplay_action.assert_not_awaited()

    def host(self):
        state = party.new_party()
        party.add_player(state, CHARACTER)
        return SimpleNamespace(zone_epoch=EPOCH, native_guest=True, native_profile=True,
                               stopping=False, transitioning=False, native_checkpoint_unsafe=False,
                               last_game={"state": "hosting", "map": OBSERVATORY}, last_seen=time.monotonic(),
                               native_recipients=lambda: {CHARACTER: {"connected": True, "pawn": PAWN}},
                               cooked_meal_outcomes=(EPOCH, {}), party=state, native_pickup=Mock(),
                               control=Mock(), checkpoint_native=AsyncMock())

    async def test_native_cooked_meal_uses_exact_detached_receipt_without_replacing_status(self):
        host = self.host()
        host.resident_native_host = True
        original_status = host.last_game
        effect = "20,0,1.25,0,-2"
        arguments = (consumable.RESIDENT_COOKED_MEAL, PAWN, CHARACTER, effect, f"op:{OPERATION}")
        fields = (OPERATION, *arguments)
        reply = "\t".join((consumable.COOKED_MEAL_REPLY, "1", OPERATION, OBSERVATORY, PAWN,
                           CHARACTER, f"op:{OPERATION}", "cooked meal 75 100 101.25 40 1", "7")) + "\n"
        bridge = SimpleNamespace(command=AsyncMock(return_value=consumable.parse_cooked_meal_reply(reply, fields)))
        with patch.object(native_inventory, "retain_guest_save", new_callable=AsyncMock, return_value=True):
            accepted = await consumable.use_cooked_meal(host, bridge, CHARACTER, f"{EPOCH}@{effect}", OPERATION)
            self.assertEqual(await consumable.use_cooked_meal(host, bridge, CHARACTER, f"{EPOCH}@{effect}", OPERATION),
                             accepted)
        bridge.command.assert_awaited_once_with(*arguments, timeout=4)
        self.assertIs(host.last_game, original_status)
        self.assertEqual(accepted["cooked_meal"], dict(food=75, health=100, regen=101.25, fatigue=40, intox=1))
        with self.assertRaisesRegex(RuntimeError, "receipt did not match"):
            consumable.parse_cooked_meal_reply(reply.replace(f"op:{OPERATION}", f"op:{GUID}"), fields)
        host.checkpoint_native.assert_not_awaited()

    async def test_cooked_meal_replays_after_the_general_receipt_rotates_out(self):
        host = self.host()
        target = f"{EPOCH}@20,0,0,0,0"
        reply = {**host.last_game, "ack": {"message": "cooked meal 75 100 100 40 0"}}
        bridge = SimpleNamespace(command=AsyncMock(return_value=reply))
        with patch.object(native_inventory, "retain_guest_save", new_callable=AsyncMock, return_value=True):
            original = await consumable.use_cooked_meal(host, bridge, CHARACTER, target, OPERATION)
            host.party["receipts"].clear()
            self.assertEqual(await consumable.use_cooked_meal(host, bridge, CHARACTER, target, OPERATION), original)
            with self.assertRaisesRegex(party.RuleError, "operation_id_conflict"):
                await consumable.use_cooked_meal(host, bridge, CHARACTER, target.replace("@20", "@21"), OPERATION)
        bridge.command.assert_awaited_once()
        host.checkpoint_native.assert_not_awaited()

    async def test_cooked_meal_does_not_reapply_an_uncertain_or_refused_local_command(self):
        for error, outcome in ((TimeoutError(), "guest_cooked_meal_outcome_unavailable"),
                               (RuntimeError("guest_cooked_meal_refused_scope"), "guest_cooked_meal_refused_scope"),
                               (LocalCommandNotSubmitted(), "native_actions_busy")):
            with self.subTest(outcome=outcome):
                host = self.host()
                target = f"{EPOCH}@20,0,0,0,0"
                reply = {**host.last_game, "ack": {"message": "cooked meal 75 100 100 40 0"}}
                bridge = SimpleNamespace(command=AsyncMock(side_effect=[error, reply]))
                with patch.object(native_inventory, "retain_guest_save", new_callable=AsyncMock, return_value=True):
                    error_type = party.RuleError if outcome == "native_actions_busy" else RuntimeError
                    with self.assertRaisesRegex(error_type, outcome):
                        await consumable.use_cooked_meal(host, bridge, CHARACTER, target, OPERATION)
                    if outcome == "native_actions_busy":
                        self.assertEqual((await consumable.use_cooked_meal(host, bridge, CHARACTER, target, OPERATION))
                                         ["cooked_meal"]["food"], 75)
                        self.assertEqual(bridge.command.await_count, 2)
                    else:
                        with self.assertRaisesRegex(RuntimeError, outcome):
                            await consumable.use_cooked_meal(host, bridge, CHARACTER, target, OPERATION)
                        bridge.command.assert_awaited_once()
                host.checkpoint_native.assert_not_awaited()

    async def test_resident_guest_meal_keeps_one_report_through_temporary_owner_gaps(self):
        host = self.host()
        host.resident_native_host = True
        host.party["pending_spawns"][CHARACTER] = {}
        session, save = "9" * 32, CHARACTER.replace("-", "")
        scope = session, EPOCH, OBSERVATORY, PAWN
        effect = "20,0,1.25,0,-2"
        native_input = b"\t".join((consumable.COOKED_MEAL_INPUT[:-1], session.encode(),
                                    EPOCH.encode(), save.encode(), OBSERVATORY.encode(), PAWN.encode(),
                                    b"1", effect.encode()))
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[
            RuntimeError("guest_cooked_meal_owner_unavailable"),
            {**host.last_game, "ack": {"message": "cooked meal 75 100 101.25 40 1"}},
        ]))
        seen = []
        inputs = deque([native_input])

        async def deliver(action, operation, target):
            seen.append((action, operation, target))
            return await consumable.use_cooked_meal(host, bridge, CHARACTER, target, operation)

        guest = SimpleNamespace(
            host_session=session, zone_epoch=EPOCH, expected_zone=OBSERVATORY, suspended=False,
            stock_interaction_scope=lambda: scope, transport=SimpleNamespace(game_access=True),
            last_game={"native_resident_guest_status": True, "save_scope": save},
            bridge=SimpleNamespace(input_namespace=uuid.uuid4(), native_cooked_meals=lambda: (inputs.popleft(),) if inputs else (),
                                   wake_guest_update=Mock()),
            gameplay_action=deliver, gameplay_seen=10, next_snapshot=10.0,
            cancel_gameplay_snapshot=AsyncMock(), control=Mock(),
        )
        relay = consumable.GuestCookedMeals()
        pin = AsyncMock(side_effect=[TimeoutError(), LocalCommandNotSubmitted(),
                                    LocalCommandReplyUnavailable(), True, True])
        with patch.object(native_inventory, "retain_guest_save", pin):
            self.assertTrue(await relay.sync(guest, True))
            for attempt in range(5):
                try:
                    await relay.request
                except party.RuleError:
                    pass
                else:
                    self.fail("The meal completed during a pre-mutation refusal")
                self.assertTrue(await relay.sync(guest, True))
                self.assertTrue(relay.pending)
                guest.cancel_gameplay_snapshot.assert_not_awaited()
                if attempt == 0:
                    pin.assert_not_awaited()
                    host.party["pending_spawns"].clear()
                if attempt < 4:
                    bridge.command.assert_not_awaited()
                relay.retry_after = 0
                self.assertTrue(await relay.sync(guest, True))
            result = await relay.request
            self.assertTrue(await relay.sync(guest, True))
            self.assertFalse(relay.pending)
            guest.cancel_gameplay_snapshot.assert_awaited_once()
            guest.gameplay_seen += 1
            self.assertFalse(await relay.sync(guest, True))

        self.assertEqual(result["cooked_meal"]["food"], 75)
        self.assertEqual(len(seen), 6)
        self.assertEqual(seen, [seen[0]] * 6)
        self.assertEqual(await deliver(*seen[0]), result)
        self.assertEqual(bridge.command.await_count, 2)
        self.assertEqual(bridge.command.await_args_list[0], bridge.command.await_args_list[1])
        host.checkpoint_native.assert_not_awaited()

    async def test_receipt_replay_applies_only_once_and_keeps_checkpoint_deferred(self):
        host = self.host()
        preview = consumable.parse_personal(use_preview(), preview=True)
        target = consumable.personal_target(EPOCH, preview)
        proof = consumable.parse_personal([consumable.PERSONAL, "used", OBSERVATORY, PAWN, GUID, MODDED,
                                          "2", "1", "41.25", "206", "219", "2"])
        bridge = SimpleNamespace(command=AsyncMock(return_value={**host.last_game, consumable.PERSONAL_KEY: proof}))
        with patch.object(native_inventory, "retain_guest_save", new_callable=AsyncMock, return_value=True) as retain:
            accepted = await consumable.use_personal(host, bridge, CHARACTER, target, OPERATION)
            replay = await consumable.use_personal(host, bridge, CHARACTER, target, OPERATION)
            with self.assertRaisesRegex(party.RuleError, "operation_id_conflict"):
                await consumable.use_personal(host, bridge, CHARACTER, target.replace("4.25", "5"), OPERATION)
        self.assertEqual(accepted, replay)
        self.assertEqual(accepted[consumable.PERSONAL_KEY], dict(proof, owner=CHARACTER, epoch=EPOCH))
        retain.assert_awaited_once_with(host, bridge, CHARACTER, PAWN)
        bridge.command.assert_awaited_once_with(consumable.PERSONAL, PAWN, GUID, MODDED, "2", "4.25", "6", "-1", "2",
                                                "0", "0", "0", timeout=6)
        host.checkpoint_native.assert_not_awaited()

    async def test_lua_double_fields_round_trip_through_the_host_command(self):
        host = self.host()
        exact_deltas = ("1.2345678901234567", "-2.2250738585072014e-308", "4.9406564584124654e-324", "-0", "0", "0", "3")
        preview = consumable.parse_personal([*use_preview()[:-4], *exact_deltas], preview=True)
        target = consumable.personal_target(EPOCH, preview)
        self.assertEqual(target.rsplit("|", 1)[1], ",".join(exact_deltas))

        exact_vitals = ("1.2345678901234567", "1.0000000000000002", "2.2250738585072014e-308", "0", "0", "0", "3")
        proof = consumable.parse_personal([consumable.PERSONAL, "used", OBSERVATORY, PAWN, GUID, MODDED,
                                          "2", "1", *exact_vitals])
        bridge = SimpleNamespace(command=AsyncMock(return_value={**host.last_game, consumable.PERSONAL_KEY: proof}))
        with patch.object(native_inventory, "retain_guest_save", new_callable=AsyncMock, return_value=True):
            result = await consumable.use_personal(host, bridge, CHARACTER, target, OPERATION)

        bridge.command.assert_awaited_once_with(consumable.PERSONAL, PAWN, GUID, MODDED, "2", *exact_deltas, timeout=6)
        self.assertEqual(tuple(format(result[consumable.PERSONAL_KEY]["vitals"][name], ".17g")
                               for name in consumable.PERSONAL_VITALS), exact_vitals)

    def test_personal_use_refuses_an_out_of_bounds_infection_delta_or_receipt(self):
        for sickness in ("121", "-121", "3.5"):
            with self.assertRaisesRegex(ValueError, "(?i)personal consumable vitals"):
                consumable.parse_personal([*use_preview(), "0", "0", sickness], preview=True)
        with self.assertRaisesRegex(ValueError, "Personal consumable vitals"):
            consumable.parse_personal([consumable.PERSONAL, "used", OBSERVATORY, PAWN, GUID, MODDED,
                                       "2", "1", "31", "23", "29", "0", "0", "0", "2147483648"])

    async def test_refuses_a_stale_visit_or_unretained_save_without_a_mutation(self):
        host = self.host()
        bridge = SimpleNamespace(command=AsyncMock())
        preview = consumable.parse_personal(use_preview(), preview=True)
        with patch.object(native_inventory, "retain_guest_save", new_callable=AsyncMock, return_value=False) as retain:
            with self.assertRaisesRegex(party.RuleError, "personal_consumable_visit_changed"):
                await consumable.use_personal(host, bridge, CHARACTER, consumable.personal_target("78" * 16, preview), OPERATION)
            retain.assert_not_awaited()
            with self.assertRaisesRegex(party.RuleError, "guest_personal_consumable_refused_working_save_unavailable"):
                await consumable.use_personal(host, bridge, CHARACTER, consumable.personal_target(EPOCH, preview), OPERATION)
        bridge.command.assert_not_awaited()
        host.checkpoint_native.assert_not_awaited()

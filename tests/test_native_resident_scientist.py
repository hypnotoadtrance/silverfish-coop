from types import SimpleNamespace
import unittest
from unittest.mock import AsyncMock, Mock
import uuid

from tools.silverfish import native_resident_scientist as scientist, native_shop_view, party


SESSION, VISIT, SAVE = "a" * 32, "b" * 32, "c" * 32
OWNER = "d" * 32
AREA = scientist.SCIENTIST_SHOP
PAWN = f"Player_FP_C {AREA}.Shop_Scientist_01:PersistentLevel.Player_FP_C_2"
QUEST = "Clt_DrillHead"
OBJECTIVE, REWARD = "F" * 32, "A" * 32
RECIPE = scientist.RECIPES[QUEST]


class ScientistTests(unittest.IsolatedAsyncioTestCase):
    def test_award_verifies_stock_source_recipe_and_debit(self):
        report = {"board": scientist.BOARD, "quest": QUEST, "mode": "apply", "state": "applied", "verb": "turnin",
                  "guid": OBJECTIVE, "units": 0, "consumed": OBJECTIVE, "remaining": 0, "item_rewards": [RECIPE[1]]}
        row = [scientist.AWARD_TAG, QUEST, OBJECTIVE, "0", REWARD, RECIPE[1], "(Ammo=0)"]
        award = scientist.parse_award(row, report)
        self.assertEqual((award["objective"], award["item"]["guid"]), (OBJECTIVE, REWARD))
        with self.assertRaises(ValueError):
            scientist.parse_award(row, {**report, "remaining": 1})
        with self.assertRaises(ValueError):
            scientist.parse_award([*row[:5], RECIPE[0], row[-1]], report)

    async def test_host_checks_same_visit_and_admitted_pawn_before_receiving_stock_topics(self):
        game = {"state": "hosting", "map": AREA, "save_scope": SAVE, scientist.KEY: (0, 1, 0)}
        owner = {"connected": True, "pawn": PAWN}
        host = SimpleNamespace(zone_epoch=VISIT, last_game=game, native_recipients=lambda: {OWNER: owner},
                               transitioning=False, stopping=False, native_checkpoint_unsafe=False, party={},
                               pending_host_save=False)
        bridge = SimpleNamespace(command=AsyncMock(return_value={scientist.KEY: (28, 2, 0)}))
        with self.assertRaises(party.RuleError):
            await scientist.settle(host, bridge, OWNER, f"{SESSION}@28@2@0")
        bridge.command.assert_not_awaited()
        await scientist.settle(host, bridge, OWNER, f"{VISIT}@28@2@0")
        bridge.command.assert_awaited_once_with(scientist.ACTION, AREA, SAVE, OWNER, PAWN, "28", "2", "0",
                                                timeout=1, update_status=False)
        self.assertTrue(host.pending_host_save)
        self.assertEqual(game[scientist.KEY], (28, 2, 0))

    async def test_observer_projects_quinn_closure_only_after_stock_followup(self):
        scope = SESSION, VISIT, AREA, PAWN
        unfinished, drill_topic = (64, 0, 1), 64
        command = AsyncMock(return_value={scientist.KEY: (drill_topic, 0, 3)})
        action = AsyncMock()
        client = SimpleNamespace(
            stock_interaction_scope=lambda: scope, last_game={"save_scope": SAVE, scientist.KEY: unfinished},
            gameplay={"host_world": {scientist.KEY: (drill_topic, 0, 2)}}, control=Mock(),
            bridge=SimpleNamespace(resident_guest_native_status=True, command=command),
            gameplay_action=action,
        )
        worker = scientist.GuestScientist(client)
        await worker.poll(True)
        command.assert_not_awaited()
        action.assert_not_awaited()

        client.gameplay["host_world"][scientist.KEY] = drill_topic, 0, 3
        worker.next_check = 0
        await worker.poll(True)
        command.assert_awaited_once_with(
            scientist.ACTION, AREA, VISIT, f"{SESSION}@{SAVE}@{PAWN}", PAWN,
            str(drill_topic), "0", "3", timeout=1, update_status=False,
        )
        action.assert_not_awaited()

    async def test_acting_guest_reports_quinn_closure_once_for_current_visit(self):
        scope = SESSION, VISIT, AREA, PAWN
        command = AsyncMock()
        action = AsyncMock()
        client = SimpleNamespace(
            stock_interaction_scope=lambda: scope, last_game={"save_scope": SAVE, scientist.KEY: (64, 0, 3)},
            gameplay={"host_world": {scientist.KEY: (64, 0, 2)}}, control=Mock(),
            bridge=SimpleNamespace(resident_guest_native_status=True, command=command,
                                   input_namespace=uuid.uuid4()),
            gameplay_action=action,
        )
        worker = scientist.GuestScientist(client)
        await worker.poll(True)
        worker.next_check = 0
        await worker.poll(True)
        command.assert_not_awaited()
        operation = uuid.uuid5(client.bridge.input_namespace, f"scientist:{VISIT}:(64, 0, 3)").hex
        action.assert_awaited_once_with(scientist.ACTION, operation, f"{VISIT}@64@0@3")

    async def test_guest_reconciles_one_objective_and_reward_for_the_acting_seat(self):
        scope = SESSION, VISIT, AREA, PAWN
        client = SimpleNamespace(stock_interaction_scope=lambda: scope, invite={"character_id": OWNER},
                                 last_game={"save_scope": SAVE}, gameplay={}, control=Mock(),
                                 bridge=SimpleNamespace(resident_guest_native_status=True, command=AsyncMock(),
                                                        input_namespace=uuid.uuid4()))
        worker = scientist.GuestScientist(client)
        award = {"quest": QUEST, "objective": OBJECTIVE, "ammo": 0,
                 "item": {"guid": REWARD, "class_path": RECIPE[1], "text": "(Ammo=0)"}}
        worker.record(scope, "f" * 32, award)
        await worker.poll(True)
        client.bridge.command.assert_not_awaited()
        worker.record(scope, OWNER, award)
        await worker.poll(True)
        commands = [call.args for call in client.bridge.command.await_args_list]
        prefix = (native_shop_view.PROJECT_ITEM, SESSION, VISIT, AREA, SAVE, PAWN)
        self.assertEqual(commands, [(*prefix, "remove", OBJECTIVE, RECIPE[0], "1", "0"),
                                    (*prefix, "receive", REWARD, RECIPE[1], "1", "0", "(Ammo=0)")])
        self.assertFalse(worker.pending)

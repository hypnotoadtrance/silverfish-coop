from types import SimpleNamespace
import unittest
from unittest.mock import AsyncMock, Mock
import uuid

from tools.silverfish import native_resident_scientist as scientist, party


SESSION, VISIT, SAVE = "a" * 32, "b" * 32, "c" * 32
OWNER = "d" * 32
AREA = scientist.SCIENTIST_SHOP
PAWN = f"Player_FP_C {AREA}.Shop_Scientist_01:PersistentLevel.Player_FP_C_2"


class ScientistTests(unittest.IsolatedAsyncioTestCase):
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

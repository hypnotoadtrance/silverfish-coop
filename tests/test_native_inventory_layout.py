import asyncio
from collections import deque
from pathlib import Path
import time
from types import SimpleNamespace
import unittest
from unittest.mock import AsyncMock, Mock, patch
import uuid

from tools.silverfish import native_inventory_layout as layout, native_resident_consumable as consumable, runtime, service
from tools.silverfish import link, native_loot
from tools.silverfish import native_resident_combat as combat
from tools.silverfish import native_resident_passives as passives, party
from tools.silverfish.local_bridge import LocalCommandNotSubmitted, LocalCommandReplyUnavailable


AREA = "/Game/Classes/Maps/Maps_OverWorld/Observitory_P"
PAWN = f"Player_FP_C {AREA}.Observitory_P:PersistentLevel.Player_FP_C_2"
OWNER = "aaaaaaaa-aaaa-4aaa-aaaa-aaaaaaaaaaaa"
SESSION, VISIT, SAVE = "1" * 32, "2" * 32, OWNER.replace("-", "")
FIRST, SECOND = "A" * 32, "B" * 32
THIRD = "C" * 32
DELTA = f"0:{FIRST}:-,1:-:{FIRST},8:-:{SECOND}"
MOVE_BACK = f"0:-:{FIRST},1:{FIRST}:-"
SCOPE = SESSION, VISIT, SAVE, AREA, PAWN
NAMESPACE = uuid.UUID("bbbbbbbb-bbbb-4bbb-bbbb-bbbbbbbbbbbb")
FOOD_CLASS = "/Game/Classes/Items/Item_CannedPeaches.Item_CannedPeaches_C"
MEAL = f"{FIRST}|{FOOD_CLASS}|2|12,1.5,0,0,-2,0,0"
KIT_CLASS = "/Game/Classes/Items/AmmoKit_9mm.AmmoKit_9mm_C"
AMMO_CLASS = "/Game/Classes/Items/Ammo_Pistol_BP.Ammo_Pistol_BP_C"
KIT_ROW = f"{SECOND},{AMMO_CLASS},9,63," + "2A" * 680
KIT = f"kit|{FIRST}|{KIT_CLASS}|0|{KIT_ROW}"
MAIL_CLASS = "/Game/Classes/Items/Package_Mail.Package_Mail_C"
SMALL_MAIL_CLASS = "/Game/Classes/Items/Package_Mail_Small.Package_Mail_Small_C"
MAIL = f"mail|{THIRD}|{MAIL_CLASS}|0|-"
STARTER_CLASS = "/Game/Classes/Items/HyperRandom_GearBag_Starter.HyperRandom_GearBag_Starter_C"
STARTER_ROWS = ";".join(f"{index:032X},{AMMO_CLASS},-,63," + "2A" * 1800 for index in range(1, 9))
STARTER = f"kit|{FIRST}|{STARTER_CLASS}|0|{STARTER_ROWS}"


def record(sequence, delta=DELTA, scope=SCOPE):
    return ("\t".join((layout.ACTION, *scope, str(sequence), delta))).encode("ascii")


def receipt(edit, *, status="applied"):
    return {layout.RESULT: {"session": SESSION, "visit": VISIT, "map": AREA, "character": OWNER,
                            "sequence": edit.sequence, "delta": edit.delta, "operation_id": edit.operation(NAMESPACE),
                            "status": status}}


def meal_receipt(edit, *, health_after=24):
    return {consumable.RESULT: {
        "session": SESSION, "visit": VISIT, "map": AREA, "character": OWNER, "sequence": edit.sequence,
        "operation_id": edit.operation(NAMESPACE), "status": "applied", "consumable": edit.body,
        "health_after": health_after,
    }}


class RequestHost(SimpleNamespace):
    enqueue_native_request = service.Host.enqueue_native_request
    native_request_visit = service.Host.native_request_visit
    next_guest_native_request = service.Host.next_guest_native_request
    native_request_refusal = service.Host.native_request_refusal
    native_checkpoint_unsafe = service.Host.native_checkpoint_unsafe
    _native_checkpoint_unsafe = False
    _checkpoint_guard_scope = None


class NativeInventoryLayoutTests(unittest.IsolatedAsyncioTestCase):
    async def test_replacement_process_can_restart_layout_and_item_use_on_the_same_visit(self):
        old_process = uuid.UUID("11111111-aaaa-4aaa-aaaa-aaaaaaaaaaaa")
        new_process = uuid.UUID("22222222-aaaa-4aaa-aaaa-aaaaaaaaaaaa")
        relay = SimpleNamespace(guest_runtime_id=Mock(return_value=old_process.hex))
        host = SimpleNamespace(
            resident_native_host=True, stopping=False, transitioning=False, native_checkpoint_unsafe=False,
            last_seen=time.monotonic(), control=SimpleNamespace(generation=SESSION, event=Mock()),
            zone_epoch=VISIT, relay=relay, last_game={"state": "hosting", "map": AREA},
            native_recipients=lambda: {OWNER: {"connected": True, "pawn": PAWN}},
            authenticated_guest=lambda key: ("guest", OWNER) if key == "peer" else None,
            guest_lease_ids=lambda: {OWNER: "same-lease"},
            party={"players": {OWNER: {"downed": False}}, "pending_spawns": {}, "wipe": None},
        )
        bridge = SimpleNamespace(local_bridge=object())
        replies = {"map": AREA, "pawn": PAWN, "character": OWNER, "status": "applied", "health_after": 24}
        for module, handler, action in (
            (layout, layout.HostLayouts(), layout.LayoutInput(SCOPE, 1, DELTA)),
            (consumable, consumable.HostConsumables(), consumable.ConsumableInput(SCOPE, 1, MEAL)),
        ):
            with self.subTest(action=action.action):
                relay.guest_runtime_id.return_value = old_process.hex
                with (
                    patch.object(layout.native_inventory, "retain_guest_save", new=AsyncMock(return_value=True)),
                    patch.object(module, "command_with_receipt", new=AsyncMock(return_value=replies)) as dispatch,
                ):
                    old_operation = action.operation(old_process)
                    original = await handler.apply(host, bridge, "peer", OWNER, old_operation, action.target)
                    self.assertEqual(await handler.apply(host, bridge, "peer", OWNER, old_operation, action.target), original)
                    relay.guest_runtime_id.return_value = new_process.hex
                    operation = action.operation(new_process)
                    result = await handler.apply(host, bridge, "peer", OWNER, operation, action.target)
                    self.assertEqual(result[action.result_key]["operation_id"], operation)
                    self.assertEqual(await handler.apply(host, bridge, "peer", OWNER, operation, action.target), result)
                    self.assertEqual(dispatch.await_count, 2)
        self.assertFalse(host.stopping)

    def test_valid_deltas_and_exact_input_scopes(self):
        self.assertEqual(layout.parse_input(record(11)), layout.LayoutInput(SCOPE, 11, DELTA))
        invalid = ("", f"0:{FIRST}:{FIRST}", f"00:-:{FIRST}", f"0:{FIRST.lower()}:-",
                   f"8:{FIRST}:-,3:-:{FIRST}", f"0:-:{FIRST},1:-:{FIRST}", f"9:{'0' * 32}:-",
                   f"0:-:{FIRST},", f"0:{FIRST}:-,0:-:{SECOND}", f"0:{FIRST}:-\n0:-:{SECOND}")
        for delta in invalid:
            with self.subTest(delta=delta):
                self.assertIsNone(layout.parse_input(record(11, delta)))
        for malformed in (record(0), record(2**53), record("0001"), record(11, scope=(*SCOPE[:4], "stale pawn"))):
            self.assertIsNone(layout.parse_input(malformed))
        self.assertIsNone(layout.parse_input(b"\x80"))

    def test_blowtorch_fuel_requires_one_bounded_stock_charge(self):
        for before, after in ((3, 2), (2, 1), (1, 0)):
            delta = f"fuel|{FIRST}|{before}|{after}"
            edit = layout.LayoutInput(SCOPE, 11, delta)
            self.assertEqual(layout.parse_input(record(11, delta)), edit)
            self.assertEqual(layout.parse_target(edit.target), (SESSION, VISIT, 11, delta))
        for pair in ("3|1", "3|3", "4|3", "0|0", "0|-1", "03|2", "1|０"):
            self.assertFalse(layout.valid_body(f"fuel|{FIRST}|{pair}"))
        for guid in ("-", "0" * 32, FIRST.lower()):
            self.assertIsNone(layout.parse_input(record(11, f"fuel|{guid}|1|0")))

    async def test_blowtorch_fuel_is_retained_once_independently_of_host_winning_the_crate(self):
        client_scope = layout.native_guest_inventory.Visit(SESSION, VISIT, AREA, OWNER, PAWN)
        winning_roll = {"id": "f" * 32, "character": "host", "items": []}
        host = SimpleNamespace(resident_native_host=True, last_seen=time.monotonic(), native_checkpoint_unsafe=False,
            party={"wipe": None, native_loot.STATE_KEY: {"stock_trunk": winning_roll}},
            guest_lease_ids=lambda: {OWNER: "lease"})
        bridge = SimpleNamespace(local_bridge=object())
        layouts = layout.HostLayouts()
        edit = layout.LayoutInput(SCOPE, 11, f"fuel|{FIRST}|3|2")
        spent = AsyncMock(return_value={"status": "applied", "map": AREA, "pawn": PAWN, "character": OWNER})

        with (patch.object(layout.native_guest_inventory.HostSnapshots, "visit", return_value=client_scope),
              patch.object(layout.native_inventory, "retain_guest_save", new_callable=AsyncMock, return_value=True),
              patch.object(layout, "command_with_receipt", spent)):
            operation = edit.operation(NAMESPACE)
            self.assertEqual(await layouts.apply(host, bridge, "guest", OWNER, operation, edit.target), receipt(edit))
            self.assertEqual(await layouts.apply(host, bridge, "guest", OWNER, operation, edit.target), receipt(edit))
            conflicting = edit.target.replace("|3|2", "|2|1")
            with self.assertRaisesRegex(party.RuleError, "native_inventory_layout_sequence_conflict"):
                await layouts.apply(host, bridge, "guest", OWNER, operation, conflicting)

        arguments = (PAWN, OWNER, edit.delta, f"op:{operation}")
        spent.assert_awaited_once_with(bridge, (layout.ACTION, *arguments), (layout.RECOVER, *arguments), timeout=.75)
        self.assertEqual(host.party[native_loot.STATE_KEY], {"stock_trunk": winning_roll})
        self.assertFalse(host.native_checkpoint_unsafe)

    def test_workbench_uses_exact_source_debit_and_one_typed_reward(self):
        scrap = "/Game/Classes/Items/Item_ElectronicScrap.Item_ElectronicScrap_C"
        typed = "(Ammo=2)".encode().hex().upper()
        delta = f"bench|{FIRST},1,-1,-,-;{SECOND},1,3,{scrap},{typed}"
        request = layout.parse_input(record(11, delta))
        self.assertEqual(request, layout.LayoutInput(SCOPE, 11, delta))
        self.assertEqual(layout.parse_target(request.target), (SESSION, VISIT, 11, delta))
        last_slot = delta.replace(f"{SECOND},1,3", f"{SECOND},1,4095")
        self.assertEqual(layout.parse_input(record(11, last_slot)), layout.LayoutInput(SCOPE, 11, last_slot))
        for invalid in (
            delta.replace(f"{FIRST},1", f"{FIRST},2"),
            delta.replace(SECOND, FIRST),
            delta.replace(scrap, AMMO_CLASS),
            delta + f";{THIRD},1,-1,-,-",
            delta.replace(f"{SECOND},1,3", f"{SECOND},1,-1"),
            delta.replace(f"{SECOND},1,3", f"{SECOND},1,4096"),
        ):
            self.assertIsNone(layout.parse_input(record(11, invalid)))
        away = "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P"
        other_pawn = f"Player_FP_C {away}.CrossRoads_P:PersistentLevel.Player_FP_C_2"
        self.assertIsNone(layout.parse_input(record(11, delta, (*SCOPE[:3], away, other_pawn))))

    async def test_backpack_split_and_merge_keep_exact_typed_changes_and_reject_stale_sequence(self):
        source = "(Ammo=6)".encode().hex().upper()
        split_row = "(Ammo=3)".encode().hex().upper()
        merged = "(Ammo=9)".encode().hex().upper()
        split = f"pack|{FIRST},9,0,{AMMO_CLASS},{source};{SECOND},0,1,{AMMO_CLASS},{split_row}"
        merge = f"pack|{SECOND},3,-1,-,-;{FIRST},6,0,{AMMO_CLASS},{merged}"
        for body in (split, merge):
            event = layout.parse_input(record(9, body))
            self.assertEqual(event, layout.LayoutInput(SCOPE, 9, body))
            self.assertEqual(layout.parse_target(event.target), (SESSION, VISIT, 9, body))

        invalid = (
            split.replace(f"{SECOND},0,1", f"{FIRST},0,1"),
            split.replace(f"{SECOND},0,1", f"{SECOND},0,0"),
            split.replace(f"{SECOND},0,1", f"{SECOND},0,4096"),
            split.replace(f"{FIRST},9,0", f"{FIRST},2147483648,0"),
            split.replace(AMMO_CLASS, "/Game/Classes/Items/A.B_C"),
            split + "A",
            f"pack|{FIRST},0,-1,-,-;{SECOND},3,0,{AMMO_CLASS},{merged}",
            f"pack|{FIRST},6,-1,-,-;{SECOND},3,-1,-,-",
        )
        for body in invalid:
            with self.subTest(body=body):
                self.assertIsNone(layout.parse_input(record(9, body)))

        host = SimpleNamespace(resident_native_host=True, native_checkpoint_unsafe=False, stopping=False,
                               last_seen=time.monotonic(), party={"wipe": None},
                               guest_lease_ids=lambda: {OWNER: "lease"})
        bridge = SimpleNamespace(local_bridge=object())
        settled = layout.HostLayouts()
        add, remove = layout.LayoutInput(SCOPE, 9, split), layout.LayoutInput(SCOPE, 10, merge)
        with (patch.object(layout.native_guest_inventory.HostSnapshots, "visit",
                           return_value=SimpleNamespace(pawn=PAWN, area=AREA)),
              patch.object(layout.native_inventory, "retain_guest_save", AsyncMock(return_value=True)),
              patch.object(layout, "command_with_receipt", AsyncMock(return_value={
                  "status": "applied", "map": AREA, "pawn": PAWN, "character": OWNER})) as apply):
            for edit in (add, remove, remove):
                result = await settled.apply(host, bridge, "guest", OWNER, edit.operation(NAMESPACE), edit.target)
                self.assertEqual(result, receipt(edit))
            with self.assertRaisesRegex(ValueError, "sequence_conflict"):
                await settled.apply(host, bridge, "guest", OWNER, add.operation(NAMESPACE), add.target)
            self.assertEqual(apply.await_count, 2)
        self.assertFalse(host.native_checkpoint_unsafe)
        self.assertFalse(host.stopping)

    async def test_private_stash_retains_typed_rows_and_replays_the_same_operation(self):
        delta = f"stash|{THIRD}|0|{FIRST},0,1,1,-,-;{SECOND},-1,0,0,{FOOD_CLASS}," + "2829" * 450
        request = layout.parse_input(record(11, delta))
        self.assertEqual(request, layout.LayoutInput(SCOPE, 11, delta))
        self.assertEqual(layout.parse_target(request.target), (SESSION, VISIT, 11, delta))
        for invalid in (
            delta.replace(f"{THIRD}|0|", f"{'0' * 32}|0|"),
            delta.replace(f"{SECOND},-1,0,0", f"{FIRST},-1,0,0"),
            delta.replace(f"{FIRST},0,1,1", f"{FIRST},0,0,1"),
            delta.replace(f"{FIRST},0,1,1", f"{FIRST},0,1,4096"),
            delta.replace(f"{FIRST},0,1,1", f"{FIRST},0,-1,1"),
            delta.replace(FOOD_CLASS, "/Game/Classes/Items/Wrong.NotTheClass_C"),
            delta + "A",
        ):
            self.assertIsNone(layout.parse_input(record(11, invalid)))
        host = SimpleNamespace(resident_native_host=True, native_checkpoint_unsafe=False, stopping=False,
                               last_seen=time.monotonic(), party={"wipe": None},
                               guest_lease_ids=lambda: {OWNER: "lease"})
        bridge = SimpleNamespace(local_bridge=object())
        operation = request.operation(NAMESPACE)
        settled = layout.HostLayouts()
        with (patch.object(layout.native_guest_inventory.HostSnapshots, "visit",
                           return_value=SimpleNamespace(pawn=PAWN, area=AREA)),
              patch.object(layout.native_inventory, "retain_guest_save", AsyncMock(return_value=True)),
              patch.object(layout, "command_with_receipt", AsyncMock(return_value={
                  "status": "applied", "map": AREA, "pawn": PAWN, "character": OWNER})) as apply):
            result = await settled.apply(host, bridge, "guest", OWNER, operation, request.target)
            self.assertEqual(result, receipt(request))
            self.assertEqual(await settled.apply(host, bridge, "guest", OWNER, operation, request.target), result)
            arguments = (PAWN, OWNER, delta, f"op:{operation}")
            apply.assert_awaited_once_with(bridge, (layout.ACTION, *arguments), (layout.RECOVER, *arguments), timeout=.75)
        self.assertFalse(host.native_checkpoint_unsafe)
        self.assertFalse(host.stopping)

    async def test_layout_distinguishes_preflight_rejection_from_unverified_mutation(self):
        visit = layout.native_guest_inventory.Visit(SESSION, VISIT, AREA, OWNER, PAWN)
        host = SimpleNamespace(
            resident_native_host=True, last_seen=time.monotonic(), party={"wipe": None},
            native_checkpoint_unsafe=False, stopping=False, transitioning=False,
            control=SimpleNamespace(generation=SESSION, event=Mock()), zone_epoch=VISIT,
            last_game={"state": "hosting", "map": AREA}, guest_lease_ids=lambda: {OWNER: "lease"},
            native_recipients=lambda: {OWNER: {"connected": True, "pawn": PAWN}},
            authenticated_guest=lambda _: ("guest", OWNER),
        )
        bridge = SimpleNamespace(local_bridge=object())
        layouts = layout.HostLayouts()
        first, second = layout.LayoutInput(SCOPE, 11, DELTA), layout.LayoutInput(SCOPE, 12, MOVE_BACK)
        accepted = {"status": "applied", "map": AREA, "pawn": PAWN, "character": OWNER}
        answers = (layout.LocalCommandInvalidPayload("invalid bridge argument"), accepted,
                   dict(accepted, status="mutation_unverified_native_inventory_layout"))
        self.assertEqual(layout.native_guest_inventory.HostSnapshots.visit(host, "guest", OWNER, SESSION, VISIT), visit)
        with (patch.object(layout.native_inventory, "retain_guest_save", AsyncMock(return_value=True)),
              patch.object(layout, "command_with_receipt", AsyncMock(side_effect=answers)) as settle):
            operation = first.operation(NAMESPACE)
            with self.assertRaisesRegex(party.RuleError, "native_inventory_layout_invalid_request"):
                await layouts.apply(host, bridge, "guest", OWNER, operation, first.target)
            self.assertFalse(host.stopping)
            self.assertFalse(host.native_checkpoint_unsafe)
            self.assertEqual(await layouts.apply(host, bridge, "guest", OWNER, operation, first.target), receipt(first))
            with self.assertRaisesRegex(party.RuleError, "mutation_unverified_native_inventory_layout"):
                await layouts.apply(host, bridge, "guest", OWNER, second.operation(NAMESPACE), second.target)
            self.assertEqual(settle.await_args_list[0], settle.await_args_list[1])
            self.assertEqual(settle.await_count, 3)
        self.assertTrue(host.stopping)
        self.assertTrue(host.native_checkpoint_unsafe)

    async def test_exhausted_layout_readbacks_allow_retry_without_stopping_host(self):
        visit = layout.native_guest_inventory.Visit(SESSION, VISIT, AREA, OWNER, PAWN)
        host = SimpleNamespace(
            resident_native_host=True, last_seen=time.monotonic(), party={"wipe": None},
            native_checkpoint_unsafe=False, stopping=False, control=Mock(), guest_lease_ids=lambda: {OWNER: "lease"},
        )
        commands = []

        async def command(payload, timeout):
            nonce, action, _, _, _, operation = payload.decode("ascii").rstrip("\n").split("\t")
            commands.append((action, nonce, operation))
            if len(commands) <= 3:
                return "truncated\n"
            return f"{layout.REPLY}\t1\t{nonce}\t{AREA}\t{PAWN}\t{OWNER}\t{operation}\tapplied\n"

        bridge = runtime.Bridge(Path("."), None)
        bridge.resident_host_native_status = True
        bridge.local_bridge = SimpleNamespace(command=command)
        request = layout.LayoutInput(SCOPE, 11, DELTA)
        operation = request.operation(NAMESPACE)
        layouts = layout.HostLayouts()

        with (patch.object(layout.native_guest_inventory.HostSnapshots, "visit", return_value=visit),
              patch.object(layout.native_inventory, "retain_guest_save", AsyncMock(return_value=True))):
            with self.assertRaisesRegex(party.RuleError, "native_inventory_layout_reply_unavailable"):
                await layouts.apply(host, bridge, "guest", OWNER, operation, request.target)
            self.assertFalse(host.stopping)
            self.assertFalse(host.native_checkpoint_unsafe)
            self.assertEqual(await layouts.apply(host, bridge, "guest", OWNER, operation, request.target),
                             receipt(request))
            self.assertEqual(await layouts.apply(host, bridge, "guest", OWNER, operation, request.target),
                             receipt(request))

        self.assertEqual([action for action, _, _ in commands],
                         [layout.ACTION, layout.RECOVER, layout.RECOVER, layout.ACTION])
        self.assertEqual(commands[0][1:], commands[1][1:])
        self.assertEqual(commands[0][1:], commands[2][1:])
        self.assertEqual({entry[2] for entry in commands}, {f"op:{operation}"})

    def test_memory_input_router_keeps_personal_actions_ordered_and_separate_from_crates(self):
        bridge = runtime.Bridge(Path("."), None)
        crate = b"loot-crate-open\texact crate"
        meal = "\t".join((consumable.ACTION, *SCOPE, "1", MEAL)).encode("ascii")
        illness = "104,103,7,6,11,15,1"
        tick = "\t".join((passives.ACTION, *SCOPE, "1", illness)).encode("ascii")
        bridge.local_bridge = SimpleNamespace(
            input_ready=Mock(side_effect=(True, False, False)),
            read_input=Mock(return_value=(crate, record(11), meal, tick, record(12, MOVE_BACK),
                                         "\t".join((consumable.ACTION, *SCOPE, "2", KIT)).encode("ascii"))),
        )
        self.assertEqual(bridge.native_crate_inputs(), [crate])
        self.assertTrue(bridge.resident_personal_input_pending())
        self.assertEqual(bridge.resident_personal_inputs(limit=2), [
            layout.LayoutInput(SCOPE, 11, DELTA), consumable.ConsumableInput(SCOPE, 1, MEAL),
        ])
        self.assertTrue(bridge.resident_personal_input_pending())
        self.assertEqual(bridge.resident_personal_inputs(), [
            passives.PassiveInput(SCOPE, 1, illness),
            layout.LayoutInput(SCOPE, 12, MOVE_BACK), consumable.ContainerInput(SCOPE, 2, KIT),
        ])
        self.assertFalse(bridge.resident_personal_input_pending())

    async def test_passive_tick_rejects_invalid_effects_and_settles_once_for_the_same_visit(self):
        body = "104,103,7,6,11,15,1"
        for malformed in ("92,91,0,0,0,0,1", "104,102,0,0,0,0,0", "0,0,7,5,0,0,0",
                          "0,0,0,0,3,16,0", "0,0,0,0,0,0,0", "2147483648,120,0,0,0,0,0"):
            with self.subTest(malformed=malformed):
                self.assertFalse(passives.valid_body(malformed))
        self.assertTrue(passives.valid_body("135,120,0,0,0,0,0"))
        self.assertTrue(passives.valid_body("0,-1,0,0,0,0,0"))

        request = passives.PassiveInput(SCOPE, 4, body)
        operation = request.operation(NAMESPACE)
        owner = passives.HostPassiveTicks()
        seat = SimpleNamespace(pawn=PAWN, area=AREA)
        host = SimpleNamespace(resident_native_host=True, last_seen=time.monotonic(),
                               party={"players": {OWNER: {"downed": False}}},
                               guest_lease_ids=lambda: {OWNER: "lease"},
                               relay=SimpleNamespace(guest_runtime_id=Mock(return_value="runtime1")))
        bridge = SimpleNamespace(local_bridge=object())
        native = {"status": "applied", "map": AREA, "pawn": PAWN, "character": OWNER, "health_after": 12}
        with (patch.object(passives.native_guest_inventory.HostSnapshots, "visit", return_value=seat) as visit,
              patch.object(passives, "combat_command", AsyncMock(return_value=native)) as apply):
            result = await owner.apply(host, bridge, "guest", OWNER, operation, request.target)
            self.assertTrue(request.verifies(result[passives.RESULT], OWNER, operation))
            self.assertEqual(await owner.apply(host, bridge, "guest", OWNER, operation, request.target), result)
            apply.assert_awaited_once_with(bridge, (passives.ACTION, PAWN, OWNER, body), operation, timeout=3)
            with self.assertRaisesRegex(party.RuleError, "sequence_conflict"):
                await owner.apply(host, bridge, "guest", OWNER, "e" * 32, request.target)
            host.relay.guest_runtime_id.return_value = "runtime2"
            rejoined = passives.PassiveInput(SCOPE, 1, body)
            rejoined_nonce = rejoined.operation(uuid.uuid4())
            self.assertTrue(rejoined.verifies(
                (await owner.apply(host, bridge, "guest", OWNER, rejoined_nonce, rejoined.target))[passives.RESULT],
                OWNER, rejoined_nonce))
            self.assertEqual(apply.await_count, 2)
            visit.return_value = None
            with self.assertRaisesRegex(party.RuleError, "host_unavailable"):
                await owner.apply(host, bridge, "guest", OWNER, operation, request.target)

    def test_native_consumables_accept_stock_and_mod_items_with_bounded_effects(self):
        self.assertEqual(consumable.parse_body(MEAL), (FIRST, FOOD_CLASS, 2))
        other = "/MyMod/Items/HealingFood.HealingFood_C"
        self.assertEqual(consumable.parse_body(f"{SECOND}|{other}|1|0,0,0,0,0,0,0"), (SECOND, other, 1))
        invalid = ("", MEAL.replace("1.5", "nan"), MEAL.replace("1.5", "1e100"),
                   MEAL.replace("-2", "-2.0"), MEAL.replace("-2", "-101"),
                   MEAL.replace(",0,0,-2", ",0,-2"), MEAL.replace("|2|", "|0|"),
                   MEAL.replace("|2|", "|01|"), MEAL.replace(FIRST, "0" * 32))
        for body in invalid:
            with self.subTest(body=body):
                with self.assertRaises(ValueError):
                    consumable.parse_body(body)

    def test_native_consumable_receipts_allow_exact_timed_passive_expiry_changes(self):
        hunger = "Hunger".encode().hex().upper()
        cold = "Cold".encode().hex().upper()
        self.assertEqual(consumable.parse_body(f"{MEAL}|{hunger}:1764000000000;{cold}:-1"),
                         consumable.parse_body(MEAL))
        anchored = f"{MEAL}|1150000000000~{hunger}:36000000000;{cold}:-1"
        token = "f" * 32
        scoped = layout.scoped_target(f"{token}@{token}@1@{anchored}", consumable.MAX_CONTAINER_BODY)
        self.assertEqual(scoped, (token, token, 1, anchored))
        self.assertEqual(consumable.parse_body(scoped[3]), consumable.parse_body(MEAL))
        for effects in ("", f"{hunger}:-2", f"{hunger}:9223372036854775808", f"{hunger}:+1",
                        f"{hunger}:1;{hunger.lower()}:2", f"{hunger}:1;{hunger}:2",
                        f"{hunger}:1;", "00:1", "FF:1", "4E6F6E65:1", f"-1~{hunger}:1",
                        f"9223372036854775808~{hunger}:1", f"01~{hunger}:1", f"20~30~{hunger}:1"):
            with self.subTest(effects=effects), self.assertRaises(ValueError):
                consumable.parse_body(f"{MEAL}|{effects}")

    def test_container_report_rejects_duplicate_rows_and_unbounded_typed_text(self):
        self.assertEqual(consumable.parse_container(KIT), (FIRST, KIT_CLASS, 0, (SECOND,)))
        fresh = KIT.replace(",9,63,", ",-,0,")
        self.assertEqual(consumable.parse_container(fresh), (FIRST, KIT_CLASS, 0, ()))
        for malformed in (KIT + ";" + KIT_ROW, KIT.replace(SECOND, FIRST), KIT.replace("|0|", "|2|"),
                          KIT.replace(",9,63,", ",9,9,"), KIT[:-1], KIT + "AB" * 1300, KIT + "\n"):
            with self.subTest(size=len(malformed)), self.assertRaises(ValueError):
                consumable.parse_container(malformed)

    def test_full_starter_and_mail_records_preserve_stock_source_and_result_shape(self):
        mounted_mail = "/CoopPack/Items/WrappedParcel.WrappedParcel_C"
        cases = ((STARTER, (FIRST, STARTER_CLASS, 0, ())), (MAIL, (THIRD, MAIL_CLASS, 0, ())),
                 (MAIL.replace(MAIL_CLASS, SMALL_MAIL_CLASS), (THIRD, SMALL_MAIL_CLASS, 0, ())),
                 (MAIL.replace(MAIL_CLASS, mounted_mail), (THIRD, mounted_mail, 0, ())))
        for body, parsed in cases:
            with self.subTest(source=parsed[1]):
                frame = "\t".join((consumable.ACTION, *SCOPE, "3", body)).encode("ascii")
                self.assertEqual(consumable.parse_container(body), parsed)
                self.assertEqual(consumable.parse_input(frame), consumable.ContainerInput(SCOPE, 3, body))
        for invalid in (MAIL.replace(MAIL_CLASS, mounted_mail.replace(".WrappedParcel_C", ".OtherItem_C")),
                        MAIL.replace("|0|-", "|1|" + KIT_ROW),
                        MAIL.replace("|0|-", "|2|-"), MAIL + ";", STARTER + ";" + KIT_ROW):
            with self.subTest(size=len(invalid)), self.assertRaises(ValueError):
                consumable.parse_container(invalid)

    async def test_host_dispatch_authenticates_deduplicates_and_retains_without_a_checkpoint(self):
        host = RequestHost(
            resident_native_host=True, stopping=False, native_checkpoint_unsafe=False, transitioning=False,
            native_requests=asyncio.Queue(), native_request_ready=asyncio.Event(),
            guest_inventory_layouts=layout.HostLayouts(),
            control=SimpleNamespace(generation=SESSION, event=Mock()),
            native_recipients=lambda: {OWNER: {"connected": True, "pawn": PAWN}},
            authenticated_guest=lambda key: ("guest", OWNER) if key == "peer" else None,
            guest_leave_pending=lambda peer: False, guest_lease_ids=lambda: {OWNER: "lease"},
            zone_epoch=VISIT, party={"wipe": None}, last_seen=time.monotonic(), pending_guest_saves={},
            last_game={"mode": "host", "state": "hosting", "map": AREA, "native_guest_save_retention": True},
            pickup_audio=SimpleNamespace(frame=Mock(return_value=None)), checkpoint_native=AsyncMock(),
        )
        def queue_save(character, pawn, *, game):
            self.assertIs(game, host.last_game)
            host.pending_guest_saves[character] = pawn, {}
        host.queue_guest_save = Mock(side_effect=queue_save)
        stack_data = "2829" * 240
        split = f"pack|{FIRST},9,0,{AMMO_CLASS},{stack_data};{SECOND},0,1,{AMMO_CLASS},{stack_data}"
        self.assertGreater(len(split), 1024)
        edit = layout.LayoutInput(SCOPE, 11, split)
        commands = []

        async def command(payload, timeout, **kwargs):
            nonce, action, *args = payload.decode("ascii").rstrip("\n").split("\t")
            commands.append((nonce, action, *args))
            if action == "native-guest-save-retain":
                self.assertEqual(args, [PAWN, OWNER])
                return (f"native-guest-save-retention-reply\t1\t{nonce}\t{AREA}\t{PAWN}\t{OWNER}\taccepted\t"
                        "retained exact co-op guest inventory\n")
            self.assertEqual(args, [PAWN, OWNER, split, f"op:{edit.operation(NAMESPACE)}"])
            if len(commands) == 2:
                raise TimeoutError
            return f"{layout.REPLY}\t1\t{nonce}\t{AREA}\t{PAWN}\t{OWNER}\t{args[-1]}\talready-applied\n"

        bridge = runtime.Bridge(Path("."), None)
        bridge.local_bridge = SimpleNamespace(command=command)
        bridge.resident_host_native_status = True
        request = {"action": layout.ACTION, "target": edit.target, "operation_id": edit.operation(NAMESPACE), "zone_epoch": VISIT}

        async def dispatch(request):
            current = asyncio.create_task(service.Host.guest_request(host, "peer", request))
            await asyncio.wait_for(host.native_request_ready.wait(), 1)
            await service.Host.service_guest_native_requests(host, bridge)
            return await current

        self.assertEqual(service.Host.guest_request(host, "unknown", request), {"ok": False, "error": "guest_not_active"})
        result = await dispatch(request)
        self.assertEqual(result, {"ok": True, **receipt(edit, status="already-applied")})
        self.assertEqual(host.pending_guest_saves, {OWNER: (PAWN, {})})
        self.assertEqual(await dispatch(request), result)
        conflict = dict(request, target=edit.target.replace(split, MOVE_BACK))
        self.assertEqual(await dispatch(conflict), {"ok": False, "error": "native_inventory_layout_sequence_conflict"})
        stale = dict(request, target=edit.target.replace(VISIT, "3" * 32))
        self.assertEqual(await dispatch(stale), {"ok": False, "error": "native_inventory_layout_host_unavailable"})
        self.assertEqual(len(commands), 3)
        self.assertEqual(commands[1][1], layout.ACTION)
        self.assertEqual(commands[2], (commands[1][0], layout.RECOVER, *commands[1][2:]))
        self.assertFalse(host.native_checkpoint_unsafe)
        self.assertFalse(host.stopping)
        host.queue_guest_save.assert_called_once()
        host.checkpoint_native.assert_not_awaited()

    async def test_guest_checkpoint_waits_for_a_stock_consumable_callback(self):
        relay = layout.GuestPersonalActions()
        observed = asyncio.Event()
        completed = asyncio.Event()
        record = consumable.ConsumableInput(SCOPE, 1, MEAL)
        queued = deque([record])

        def snapshot():
            observed.set()
            return {"native_resident_consumable_waiting": not completed.is_set()}

        def read_inputs(**_):
            return [queued.popleft()] if completed.is_set() and queued else []

        client = SimpleNamespace(
            last_game={"native_resident_guest_status": True, "save_scope": SAVE},
            stock_interaction_scope=lambda: (SESSION, VISIT, AREA, PAWN), invite={"character_id": OWNER}, control=Mock(),
            bridge=SimpleNamespace(local_bridge=object(), input_namespace=NAMESPACE, snapshot=snapshot,
                                   resident_personal_inputs=read_inputs, wake_guest_update=Mock()),
            gameplay_action=AsyncMock(return_value=meal_receipt(record)),
        )
        flush = asyncio.create_task(relay.flush(client))
        await observed.wait()
        self.assertFalse(flush.done())
        client.gameplay_action.assert_not_awaited()
        completed.set()
        await flush
        client.gameplay_action.assert_awaited_once_with(record.action, record.operation(NAMESPACE), record.target)
        self.assertEqual(relay.last_vitals_use, record.sequence)
        self.assertFalse(relay.pending)

    async def test_guest_retries_a_stale_snapshot_in_order_and_flushes_before_leave(self):
        relay = layout.GuestPersonalActions()
        edits = [layout.LayoutInput(SCOPE, 11, DELTA), consumable.ConsumableInput(SCOPE, 1, MEAL),
                 layout.LayoutInput(SCOPE, 12, MOVE_BACK)]
        queued = deque([edits])
        first_replied = asyncio.Event()

        async def deliver(action, operation, target):
            edit = next(candidate for candidate in edits if candidate.operation(NAMESPACE) == operation)
            self.assertEqual((action, target), (edit.action, edit.target))
            if edit is edits[0] and not first_replied.is_set():
                await first_replied.wait()
                raise ValueError("game_snapshot_unavailable")
            return meal_receipt(edit) if edit.affects_health else receipt(edit)

        client = SimpleNamespace(
            last_game={"native_resident_guest_status": True, "save_scope": SAVE},
            stock_interaction_scope=lambda: (SESSION, VISIT, AREA, PAWN), invite={"character_id": OWNER}, control=Mock(),
            bridge=SimpleNamespace(local_bridge=object(), input_namespace=NAMESPACE, snapshot=lambda: {},
                                   resident_personal_inputs=Mock(side_effect=lambda **_: queued.popleft() if queued else []),
                                   wake_guest_update=Mock()),
            gameplay_action=AsyncMock(side_effect=deliver),
        )
        self.assertTrue(await relay.poll(client, True))
        await asyncio.sleep(0)
        self.assertTrue(await relay.poll(client, True))
        self.assertFalse(relay.can_project_health({"sequence": 100}))
        self.assertEqual(relay.last_vitals_use, edits[1].sequence)
        client.gameplay_action.assert_awaited_once_with(layout.ACTION, edits[0].operation(NAMESPACE), edits[0].target)
        first_replied.set()
        self.assertTrue(await relay.task)
        self.assertTrue(await relay.poll(client, True))
        self.assertEqual(list(relay.pending), edits)
        self.assertGreater(relay._attempt(edits[0]).retry_at, time.monotonic())
        relay._attempt(edits[0]).retry_at = 0.0
        await relay.flush(client)
        sent = client.gameplay_action.await_args_list
        self.assertEqual(sent[0], sent[1])
        self.assertEqual([call.args[1] for call in sent[1:]], [edit.operation(NAMESPACE) for edit in edits])
        self.assertFalse(relay.pending)
        self.assertFalse(relay.can_project_health({"sequence": 24}))
        self.assertTrue(relay.can_project_health({"sequence": 25}))
        await relay.close()
        self.assertEqual(relay.last_vitals_use, 0)

    async def test_slow_shot_receipt_does_not_trap_stock_door_input(self):
        relay = layout.GuestPersonalActions()
        self.addAsyncCleanup(relay.close)
        bridge = runtime.Bridge(Path("."), None)
        bridge.input_namespace = NAMESPACE
        native_fifo = deque()
        bridge.local_bridge = SimpleNamespace(
            input_ready=lambda: bool(native_fifo),
            read_input=lambda limit: [native_fifo.popleft() for _ in range(min(limit, len(native_fifo)))],
            read_status=lambda: None,
        )
        shot = combat.ShotInput(SCOPE, 1, f"{FIRST}|8|7")
        contact = combat.ContactInput(SCOPE, 2, f"1|{FIRST}|npc:1|1,2,3|4000,0,-10")
        native_fifo.append("\t".join((shot.action, *SCOPE, "1", shot.body)).encode("ascii"))
        response_lost = asyncio.Event()
        sent = []
        later_edits = [layout.LayoutInput(SCOPE, i, DELTA if i % 2 else MOVE_BACK) for i in range(1, 97)]
        operations = {entry.operation(NAMESPACE): entry for entry in (shot, contact, *later_edits)}

        async def deliver(action, operation, target):
            sent.append(operation)
            entry = operations[operation]
            self.assertEqual((action, target), (entry.action, entry.target))
            if len(sent) == 1:
                await response_lost.wait()
                raise link.LinkError("lost reply after settlement")
            return {entry.result_key: {
                "session": SESSION, "visit": VISIT, "map": AREA, "character": OWNER,
                "sequence": entry.sequence, "operation_id": operation, entry.body_key: entry.body,
                "status": "already-applied" if entry is shot else "applied", "effect": "damaged",
            }}

        client = SimpleNamespace(
            last_game={"native_resident_guest_status": True, "save_scope": SAVE},
            stock_interaction_scope=lambda: (SESSION, VISIT, AREA, PAWN),
            invite={"character_id": OWNER}, control=Mock(), bridge=bridge, gameplay_action=deliver,
        )
        self.assertTrue(await relay.poll(client, True))
        await asyncio.sleep(0)
        self.assertEqual(sent, [shot.operation(NAMESPACE)])
        native_fifo.append("\t".join((contact.action, *SCOPE, "2", contact.body)).encode("ascii"))
        native_fifo.extend(record(entry.sequence, entry.delta) for entry in later_edits)
        target = f"stock-door:BasicDoor_Master_BP_C {AREA}.Observitory_P:PersistentLevel.BasicDoor_Master_BP_C_1|open"
        door = "\t".join(("native-stock-door-press", *SCOPE, "1", target)).encode("ascii")
        native_fifo.append(door)
        self.assertEqual(bridge.stock_door_presses(), [])
        self.assertTrue(await relay.poll(client, True))
        self.assertEqual(bridge.stock_door_presses(), [(*SCOPE, 1, target)])
        self.assertTrue(await relay.poll(client, True))
        self.assertEqual(list(relay.pending), [shot, contact, *later_edits])
        self.assertEqual(sent, [shot.operation(NAMESPACE)])

        self.assertFalse(await relay.poll(client, False))
        response_lost.set()
        self.assertTrue(await relay.task)
        self.assertTrue(await relay.poll(client, True))
        self.assertGreater(relay._attempt(shot).retry_at, time.monotonic())
        relay._attempt(shot).retry_at = 0.0
        await relay.flush(client)
        self.assertEqual(sent, [entry.operation(NAMESPACE) for entry in (shot, shot, contact, *later_edits)])
        self.assertFalse(relay.pending)

    async def test_stalled_melee_allows_independent_firearm_reports_in_order(self):
        relay = layout.GuestPersonalActions()
        self.addAsyncCleanup(relay.close)
        first = combat.MeleeContactInput(SCOPE, 1, f"{FIRST}|contact")
        second = combat.MeleeContactInput(SCOPE, 2, f"{FIRST}|contact")
        shot = combat.ShotInput(SCOPE, 1, f"{SECOND}|8|7")
        contact = combat.ContactInput(SCOPE, 2, f"1|{SECOND}|npc:1|1,2,3|4000,0,-10")
        reload = combat.ReloadInput(SCOPE, 3, f"{SECOND}|{AMMO_CLASS}|7|8|9|8|{THIRD},9,8")
        records = [first, second, shot, contact, reload]
        requests = []
        owner_available = False

        async def deliver(action, operation, target):
            report = next(record for record in records if record.operation(NAMESPACE) == operation)
            self.assertEqual((action, target), (report.action, report.target))
            requests.append(report)
            if report is first and not owner_available:
                raise party.RuleError("native_melee_contact_owner_unavailable")
            return {report.result_key: {
                "session": SESSION, "visit": VISIT, "map": AREA, "character": OWNER,
                "sequence": report.sequence, "operation_id": operation, report.body_key: report.body,
                "status": "applied", "effect": "hit" if report.combat_lane == combat.MELEE else "damaged",
            }}

        client = SimpleNamespace(
            last_game={"native_resident_guest_status": True, "save_scope": SAVE},
            stock_interaction_scope=lambda: (SESSION, VISIT, AREA, PAWN),
            invite={"character_id": OWNER}, control=Mock(), gameplay_action=deliver,
            bridge=SimpleNamespace(local_bridge=object(), input_namespace=NAMESPACE,
                                   resident_personal_inputs=Mock(side_effect=[records, [], [], [], [], [], []]),
                                   wake_guest_update=Mock()),
        )
        clock = Mock(return_value=10.)
        with patch.object(layout, "time", SimpleNamespace(monotonic=clock)):
            for retry in (True, False, False, False):
                self.assertTrue(await relay.poll(client, True))
                self.assertIs(await relay.task, retry)
            self.assertTrue(await relay.poll(client, True))
            self.assertIsNone(relay.task)
            self.assertEqual(requests, [first, shot, contact, reload])
            self.assertEqual(list(relay.pending), [first, second])
            clock.return_value = 11.
            owner_available = True
            self.assertTrue(await relay.poll(client, True))
            self.assertFalse(await relay.task)
            self.assertTrue(await relay.poll(client, True))
            self.assertFalse(await relay.task)
        self.assertEqual(requests, [first, shot, contact, reload, first, second])

    async def test_melee_expiry_keeps_uncertain_operations_for_recovery(self):
        for lost_receipt in (False, True):
            with self.subTest(lost_receipt=lost_receipt):
                relay = layout.GuestPersonalActions()
                self.addAsyncCleanup(relay.close)
                report = combat.MeleeContactInput(SCOPE, 1, f"{FIRST}|contact")
                refusal = party.RuleError("native_melee_contact_owner_unavailable")
                client = SimpleNamespace(
                    last_game={"native_resident_guest_status": True, "save_scope": SAVE},
                    stock_interaction_scope=lambda: (SESSION, VISIT, AREA, PAWN),
                    invite={"character_id": OWNER}, control=Mock(),
                    gameplay_action=AsyncMock(side_effect=[{} if lost_receipt else refusal, refusal]),
                    bridge=SimpleNamespace(local_bridge=object(), input_namespace=NAMESPACE,
                                           resident_personal_inputs=Mock(side_effect=[[report], [], []]),
                                           wake_guest_update=Mock()),
                )
                clock = Mock(return_value=10.)
                with patch.object(layout, "time", SimpleNamespace(monotonic=clock)):
                    self.assertTrue(await relay.poll(client, True))
                    self.assertTrue(await relay.task)
                    deadline = 10. + layout._PERSONAL_RECOVERY_SECONDS
                    clock.return_value = deadline
                    self.assertTrue(await relay.poll(client, True))
                    self.assertIs(await relay.task, lost_receipt)
                    self.assertIs(await relay.poll(client, True), lost_receipt)
                    if lost_receipt:
                        self.assertEqual(relay._attempt(report).retry_at, deadline + layout._PERSONAL_DEFERRED_RETRY_DELAY)
                    self.assertEqual(client.gameplay_action.await_args_list, [client.gameplay_action.await_args] * 2)
                    kind = "recovery_deferred" if lost_receipt else "retry_expired"
                    client.control.event.assert_any_call(f"{report.event}_{kind}", sequence=report.sequence,
                                                         operation_id=report.operation(NAMESPACE), reason=str(refusal))

    async def test_consumable_settles_once_in_the_exact_retained_save(self):
        event = consumable.ConsumableInput(SCOPE, 1, MEAL.replace("|2|", "|1|"))
        request = {"action": consumable.ACTION, "operation_id": event.operation(NAMESPACE), "target": event.target, "zone_epoch": VISIT}
        host = RequestHost(
            resident_native_host=True, stopping=False, native_checkpoint_unsafe=False, transitioning=False,
            native_requests=asyncio.Queue(), native_request_ready=asyncio.Event(), last_seen=time.monotonic(),
            guest_personal_consumables=consumable.HostConsumables(),
            control=SimpleNamespace(generation=SESSION, event=Mock()), zone_epoch=VISIT, pending_guest_saves={},
            native_recipients=lambda: {OWNER: {"connected": True, "pawn": PAWN}},
            authenticated_guest=lambda key: ("guest", OWNER) if key == "peer" else None,
            guest_leave_pending=lambda peer: False, guest_lease_ids=lambda: {OWNER: "lease"},
            party={"wipe": None, "players": {OWNER: {"native_inventory": {FIRST: {}, SECOND: {}}}}, "pending_spawns": {}},
            last_game={"mode": "host", "state": "hosting", "map": AREA, "native_guest_save_retention": True},
            pickup_audio=SimpleNamespace(frame=Mock(return_value=None)), checkpoint_native=AsyncMock(),
            native_pickup=SimpleNamespace(forget_committed_row=Mock()),
        )
        def queue_save(character, pawn, *, game):
            self.assertIs(game, host.last_game)
            host.pending_guest_saves[character] = pawn, {}
        host.queue_guest_save = Mock(side_effect=queue_save)

        settlement_commands = []

        async def command(payload, timeout, **kwargs):
            nonce, action, *args = payload.decode("ascii").rstrip("\n").split("\t")
            if action == "native-guest-save-retain":
                self.assertEqual(args, [PAWN, OWNER])
                return (f"native-guest-save-retention-reply\t1\t{nonce}\t{AREA}\t{PAWN}\t{OWNER}\taccepted\t"
                        "retained exact co-op guest inventory\n")
            self.assertEqual(args, [PAWN, OWNER, event.body, f'op:{request["operation_id"]}'])
            settlement_commands.append((action, nonce))
            if action == consumable.ACTION:
                return f"{consumable.REPLY}\t1\t{nonce}\t{AREA}\t{PAWN}\t{OWNER}\t{args[-1]}\tapplied\n"
            return f"{consumable.REPLY}\t1\t{nonce}\t{AREA}\t{PAWN}\t{OWNER}\t{args[-1]}\tapplied\t24\n"

        bridge = runtime.Bridge(Path("."), None)
        bridge.local_bridge = SimpleNamespace(command=AsyncMock(side_effect=command))
        bridge.resident_host_native_status = True

        async def dispatch(payload):
            pending = asyncio.create_task(service.Host.guest_request(host, "peer", payload))
            await asyncio.wait_for(host.native_request_ready.wait(), 1)
            await service.Host.service_guest_native_requests(host, bridge)
            return await pending

        self.assertEqual(service.Host.guest_request(host, "unknown", request), {"ok": False, "error": "guest_not_active"})
        self.assertEqual(await dispatch(request), {"ok": True, **meal_receipt(event)})
        self.assertEqual(await dispatch(request), {"ok": True, **meal_receipt(event)})
        conflict = dict(request, target=event.target.replace("|12,", "|13,"))
        self.assertEqual(await dispatch(conflict), {"ok": False, "error": "native_personal_consumable_sequence_conflict"})
        stale = dict(request, target=event.target.replace(VISIT, "3" * 32))
        self.assertEqual(await dispatch(stale), {"ok": False, "error": "native_personal_consumable_host_unavailable"})
        self.assertEqual(bridge.local_bridge.command.await_count, 3)
        mutation, recovery = settlement_commands
        self.assertEqual(mutation[0], consumable.ACTION)
        self.assertEqual(recovery, (consumable.RECOVER, mutation[1]))
        self.assertEqual(host.party["players"][OWNER]["native_inventory"], {SECOND: {}})
        host.native_pickup.forget_committed_row.assert_called_once_with(OWNER, FIRST)
        host.queue_guest_save.assert_called_once()
        host.checkpoint_native.assert_not_awaited()
        self.assertFalse(host.stopping)
        self.assertFalse(host.native_checkpoint_unsafe)

    async def test_stock_item_reports_survive_pre_mutation_scope_gaps(self):
        cases = (
            (consumable.ConsumableInput(SCOPE, 1, MEAL), "native_personal_consumable_scope"),
            (consumable.ContainerInput(SCOPE, 1, KIT), "native_personal_consumable_container_scope"),
            (consumable.ContainerInput(SCOPE, 1, MAIL), "native_personal_consumable_mail_scope"),
        )
        for event, scope_error in cases:
            with self.subTest(scope=scope_error):
                player = {"native_inventory": {FIRST: {}, SECOND: {}, THIRD: {}}}
                host = SimpleNamespace(
                    resident_native_host=True, native_checkpoint_unsafe=False, transitioning=False, stopping=False,
                    control=SimpleNamespace(generation=SESSION, event=Mock()), zone_epoch=VISIT,
                    last_seen=time.monotonic(), last_game={"map": AREA, "state": "hosting"},
                    authenticated_guest=lambda _: ("guest", OWNER), guest_lease_ids=lambda: {OWNER: "lease"},
                    native_recipients=lambda: {OWNER: {"connected": True, "pawn": PAWN}},
                    party={"wipe": None, "players": {OWNER: player}, "pending_spawns": {OWNER: {}}},
                    native_pickup=SimpleNamespace(forget_committed_row=Mock()), checkpoint_native=AsyncMock(),
                )
                bridge = SimpleNamespace(local_bridge=object(), input_namespace=NAMESPACE, command=AsyncMock(
                    side_effect=[
                        {"status": scope_error},
                        {"status": "applied", "map": AREA, "pawn": PAWN, "character": OWNER, "health_after": 24},
                    ]))
                settler = consumable.HostConsumables()
                operations = []

                async def deliver(action, operation, target):
                    operations.append(operation)
                    return await settler.apply(host, bridge, "peer", OWNER, operation, target)

                client = SimpleNamespace(
                    last_game={"native_resident_guest_status": True, "save_scope": SAVE},
                    stock_interaction_scope=lambda: (SESSION, VISIT, AREA, PAWN),
                    invite={"character_id": OWNER}, control=Mock(), bridge=bridge, gameplay_action=deliver,
                )
                relay = layout.GuestPersonalActions()
                relay.pending.append(event)
                retain = AsyncMock(side_effect=[TimeoutError(), LocalCommandNotSubmitted(),
                                                LocalCommandReplyUnavailable(),
                                                RuntimeError("The guest retention roster is unavailable"),
                                                True, True])
                with patch.object(consumable.native_inventory, "retain_guest_save", retain):
                    self.assertTrue(await relay._send(client, event))
                    retain.assert_not_awaited()
                    host.party["pending_spawns"].clear()
                    for _ in range(4):
                        self.assertTrue(await relay._send(client, event))
                    bridge.command.assert_not_awaited()
                    self.assertTrue(await relay._send(client, event))
                    self.assertEqual(relay.can_project_health({"sequence": 23}), not event.affects_health)
                    self.assertFalse(await relay._send(client, event))
                    self.assertFalse(await relay._send(client, event))

                self.assertEqual(operations, [event.operation(NAMESPACE)] * 8)
                self.assertEqual(bridge.command.await_count, 2)
                self.assertEqual(bridge.command.await_args_list[0].args, bridge.command.await_args_list[1].args)
                host.checkpoint_native.assert_not_awaited()
                if event.affects_health:
                    self.assertEqual(relay.health_after, 24)
                    self.assertFalse(relay.can_project_health({"sequence": 24}))
                else:
                    self.assertEqual(relay.health_after, 0)

    async def test_container_settlement_replays_exact_receipt_and_scopes_unverified_mutation(self):
        host = SimpleNamespace(
            resident_native_host=True, stopping=False, native_checkpoint_unsafe=False, transitioning=False,
            last_seen=time.monotonic(), control=SimpleNamespace(generation=SESSION, event=Mock()), zone_epoch=VISIT,
            guest_lease_ids=lambda: {OWNER: "lease"}, checkpoint_native=AsyncMock(),
            native_recipients=lambda: {OWNER: {"connected": True, "pawn": PAWN}},
            authenticated_guest=lambda key: ("guest", OWNER) if key == "peer" else None,
            party={"players": {OWNER: {"native_inventory": {FIRST: {}, SECOND: {}, THIRD: {}}}},
                   "wipe": None, "pending_spawns": {}},
            last_game={"mode": "host", "state": "hosting", "map": AREA, "native_guest_save_retention": True},
            native_pickup=SimpleNamespace(forget_committed_row=Mock()),
        )
        host.queue_guest_save = Mock()
        bridge = runtime.Bridge(Path("."), None)
        statuses = iter(("applied", "applied", "mutation_unverified_native_personal_consumable_container_test"))

        async def command(payload, timeout):
            nonce, action, pawn, owner, body, operation = payload.decode().rstrip("\n").split("\t")
            self.assertEqual((action, pawn, owner), (consumable.ACTION, PAWN, OWNER))
            self.assertIn(body, (STARTER, MAIL, KIT))
            return f"{consumable.REPLY}\t1\t{nonce}\t{AREA}\t{pawn}\t{owner}\t{operation}\t{next(statuses)}\t24\n"

        bridge.local_bridge = SimpleNamespace(command=AsyncMock(side_effect=command))
        events = [consumable.ContainerInput(SCOPE, sequence, body)
                  for sequence, body in enumerate((STARTER, MAIL, KIT, KIT), 1)]
        settler = consumable.HostConsumables()

        async def deliver(event):
            return await settler.apply(host, bridge, "peer", OWNER, event.operation(NAMESPACE), event.target)

        with unittest.mock.patch.object(consumable.native_inventory, "retain_guest_save", AsyncMock(return_value=True)):
            proof = (await deliver(events[0]))[consumable.RESULT]
            self.assertTrue(events[0].verifies(proof, OWNER, events[0].operation(NAMESPACE)))
            self.assertNotIn("consumable", proof)
            self.assertNotIn("health_after", proof)
            await deliver(events[1])
            self.assertEqual((await deliver(events[0]))[consumable.RESULT], proof)
            with self.assertRaisesRegex(ValueError, "mutation_unverified_"):
                await deliver(events[2])
            with self.assertRaisesRegex(ValueError, "verification_required"):
                await deliver(events[3])
        self.assertEqual(bridge.local_bridge.command.await_count, 3)
        self.assertEqual(host.party["players"][OWNER]["native_inventory"], {SECOND: {}})
        host.checkpoint_native.assert_not_awaited()
        self.assertFalse(host.native_checkpoint_unsafe)
        self.assertFalse(host.stopping)

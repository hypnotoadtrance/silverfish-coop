import asyncio
from pathlib import Path
import time
import unittest
from uuid import UUID
from types import SimpleNamespace
from unittest.mock import AsyncMock, Mock, call, patch

from tools.silverfish import (
    native_guest_inventory, native_inventory_layout as layout, native_resident_combat as combat, runtime,
)
from tools.silverfish.local_bridge import LocalCommandDeferred, LocalCommandReplyUnavailable


AREA = "/Game/Classes/Maps/Maps_Dungeons/Tut_Dock_P"
LEVEL = AREA + ".Tut_Dock_P:PersistentLevel."
PAWN = "Player_FP_C " + LEVEL + "Player_FP_C_1"
TARGET = LEVEL + "NPC_Stock_C_2"
SESSION, EPOCH, OP = "1" * 32, "2" * 32, "3" * 32
OWNER = "77777777-7777-4777-8777-777777777777"
GUID = "ABCDEF0123456789" * 2
SHOT = f"{GUID}|8|7"
CONTACT = f"1|{GUID}|{TARGET}|1,2,3|4000.25,0,-10"
SKELETAL_CONTACT = CONTACT + "|Spine1"
DEFEAT_CONTACT = SKELETAL_CONTACT + "|35.135023,-7.297336"
PLAYER_CONTACT = CONTACT.replace(TARGET, "player:42")
SPAWNED_CONTACT = CONTACT.replace(TARGET, "npc:65535")
PELLETS = f"1|{GUID}|#7|npc:65535|1,2,3|4000.25,0,-10;#2|{TARGET}|1,2,4|4001,0,-10|Spine1"

DETONATION = (f"1|{GUID}|!blast|0|projectilefrag|1,2,3|1,0.8,800,0|5|"
              "800,0,0,0,0,0,0,0,0,0,500|400,0,0,0,0,0,0,0,0,0,250")
PAYLOAD_CLASS = "/Game/Assets/StaticMeshes/Mesh_Props/Prop_GasGren_40mm.Prop_GasGren_40mm_C"
PROP_CONTACT = f"1|{GUID}|!prop|0|0|{PAYLOAD_CLASS}|1,2,3|10,20,30|1,1,1|4.5,5,6|0,0,0|0"
MELEE_CONTACT = f"{GUID}|{TARGET};Mesh;0;0;8;1;0;0;750;0;" + ";".join(["0"] * 10 + ["12", "spine_02"])
DIG_CONTACT = f"{GUID}|contact:1.0000,2.0000,-3.0000,0.000000,0.000000,1.000000:/Game/Physics/Dirt.Dirt"


def recovery(command):
    return command[0] + combat.RECOVER_SUFFIX, *command[1:]


class ResidentCombatTests(unittest.IsolatedAsyncioTestCase):
    async def test_replacement_process_can_restart_combat_sequences_on_the_same_visit(self):
        visit = native_guest_inventory.Visit(SESSION, EPOCH, AREA, OWNER, PAWN)
        scope = SESSION, EPOCH, OWNER.replace("-", ""), AREA, PAWN
        old_process = UUID("11111111-aaaa-4aaa-aaaa-aaaaaaaaaaaa")
        new_process = UUID("22222222-aaaa-4aaa-aaaa-aaaaaaaaaaaa")
        relay = SimpleNamespace(guest_runtime_id=Mock(return_value=old_process.hex))
        host = SimpleNamespace(last_seen=time.monotonic(), resident_native_host=True, relay=relay,
                               party={"players": {OWNER: {"downed": False}}, "pending_spawns": {}, "wipe": None},
                               guest_lease_ids=lambda: {OWNER: "same-lease"})
        bridge = SimpleNamespace(local_bridge=object())
        ammo = combat.native_guest_weapon.guest_weapon_profiles.NINE_MM_BALL.item_path
        actions = (
            combat.ShotInput(scope, 1, SHOT),
            combat.ContactInput(scope, 2, CONTACT),
            combat.ReloadInput(scope, 3, f"{GUID}|{ammo}|0|3|64|61|{'1' * 32},64,61"),
            combat.MeleeContactInput(scope, 4, MELEE_CONTACT),
            combat.DigInput(scope, 5, DIG_CONTACT),
        )
        state = combat.HostCombat()
        submitted = []

        async def native(bridge, command, read, **kwargs):
            self.assertEqual(read, recovery(command))
            submitted.append(command)
            return {"map": AREA, "pawn": PAWN, "character": OWNER, "status": "applied", "effect": "-"}

        async def report(record, process):
            return await state.apply(host, bridge, "peer", OWNER, record.operation(process), record.target, record.action)

        with (
            patch.object(native_guest_inventory.HostSnapshots, "visit", return_value=visit),
            patch.object(combat.native_inventory, "retain_guest_save", new=AsyncMock(return_value=True)),
            patch.object(combat, "command_with_receipt", new=native),
        ):
            original = [await report(record, old_process) for record in actions]
            self.assertEqual([await report(record, old_process) for record in actions], original)
            self.assertEqual(len(submitted), len(actions))
            relay.guest_runtime_id.return_value = new_process.hex
            for record in actions:
                with self.subTest(action=record.action):
                    result = await report(record, new_process)
                    self.assertEqual(result[record.result_key]["visit"], EPOCH)
                    self.assertEqual(result[record.result_key]["operation_id"], record.operation(new_process))
                    self.assertEqual(await report(record, new_process), result)
        self.assertEqual(len(submitted), 2 * len(actions))
        old_native_scope = {command[3] for command in submitted[:len(actions)]}
        new_native_scope = {command[3] for command in submitted[len(actions):]}
        self.assertEqual((len(old_native_scope), len(new_native_scope)), (1, 1))
        self.assertNotEqual(old_native_scope, new_native_scope)

    async def test_replacement_process_does_not_inherit_unverified_combat_state(self):
        visit = native_guest_inventory.Visit(SESSION, EPOCH, AREA, OWNER, PAWN)
        target = f"{SESSION}@{EPOCH}@1@{SHOT}"
        accepted = {"map": AREA, "pawn": PAWN, "character": OWNER, "status": "applied", "effect": "-"}
        for missing in (True, False):
            with self.subTest(missing_reply=missing):
                relay = SimpleNamespace(guest_runtime_id=Mock(return_value="4" * 32))
                host = SimpleNamespace(last_seen=time.monotonic(), resident_native_host=True, relay=relay, control=Mock(),
                                       party={"players": {OWNER: {"downed": False}}, "pending_spawns": {}, "wipe": None},
                                       guest_lease_ids=lambda: {OWNER: "same-lease"})
                bridge = SimpleNamespace(local_bridge=object(), command=AsyncMock(return_value=accepted))
                state = combat.HostCombat()
                unverified = "mutation_unverified_weapon_shot_ammo"
                first = TimeoutError() if missing else {"status": unverified}
                retry_error = "reply_unavailable" if missing else unverified
                with (
                    patch.object(native_guest_inventory.HostSnapshots, "visit", return_value=visit),
                    patch.object(combat.native_inventory, "retain_guest_save", new=AsyncMock(return_value=True)),
                    patch.object(combat, "command_with_receipt", new=AsyncMock(side_effect=(first, accepted))) as dispatch,
                ):
                    with self.assertRaisesRegex(combat.party.RuleError, retry_error):
                        await state.apply(host, bridge, "peer", OWNER, OP, target, combat.SHOT)
                    if not missing:
                        with self.assertRaisesRegex(combat.party.RuleError, "verification_required"):
                            await state.apply(host, bridge, "peer", OWNER, OP, target, combat.SHOT)
                    relay.guest_runtime_id.return_value = "5" * 32
                    new_operation = "6" * 32
                    result = await state.apply(host, bridge, "peer", OWNER, new_operation, target, combat.SHOT)
                    self.assertEqual(result[combat.ShotInput.result_key]["operation_id"], new_operation)
                self.assertEqual(dispatch.await_count, 2)
                bridge.command.assert_not_awaited()

    async def test_guest_impact_retry_is_prompt_then_backs_off_without_reordering(self):
        save = OWNER.replace("-", "")
        scope = SESSION, EPOCH, save, AREA, PAWN
        namespace = UUID(OWNER)
        shot = combat.ShotInput(scope, 1, SHOT)
        contact = combat.ContactInput(scope, 2, CONTACT)
        melee = combat.MeleeContactInput(scope, 3, MELEE_CONTACT)
        for impact, effect, refusal, room_wait in (
            (contact, "damaged", "native_weapon_contact_owner_unavailable", False),
            (contact, "damaged", "native_weapon_contact_owner_unavailable", True),
            (melee, "hit", "native_melee_contact_owner_unavailable", False),
            (melee, "hit", "native_melee_contact_owner_unavailable", True),
        ):
            with self.subTest(action=impact.action, room_wait=room_wait):
                later_shot = combat.ShotInput(scope, 4, f"{GUID}|7|6")
                records = iter(([shot, impact, later_shot],))
                sent = []

                async def deliver(action, operation, target):
                    report = next(r for r in (shot, impact, later_shot) if r.operation(namespace) == operation)
                    self.assertEqual((action, target), (report.action, report.target))
                    sent.append(operation)
                    if report is impact and sent.count(operation) <= 2:
                        raise combat.party.RuleError(refusal)
                    if room_wait and report is impact and sent.count(operation) in (3, 4):
                        raise combat.party.RuleError("native_weapon_contact_room_pending")
                    return {report.result_key: {
                        "session": SESSION, "visit": EPOCH, "map": AREA, "character": OWNER,
                        "sequence": report.sequence, "operation_id": operation, report.body_key: report.body,
                        "status": "applied", "effect": effect if report is impact else "-",
                    }}

                client = SimpleNamespace(
                    last_game={"native_resident_guest_status": True, "save_scope": save},
                    stock_interaction_scope=lambda: (SESSION, EPOCH, AREA, PAWN),
                    invite={"character_id": OWNER}, control=Mock(), gameplay_action=deliver,
                    bridge=SimpleNamespace(local_bridge=object(), input_namespace=namespace,
                                           resident_personal_inputs=lambda **_: next(records, []), wake_guest_update=Mock()),
                )
                relay = layout.GuestPersonalActions()
                self.addAsyncCleanup(relay.close)
                clock = Mock(return_value=10.)
                with patch.object(layout, "time", SimpleNamespace(monotonic=clock)):
                    await relay.poll(client, True)
                    self.assertFalse(await relay.task)
                    await relay.poll(client, True)
                    self.assertTrue(await relay.task)
                    await relay.poll(client, True)
                    self.assertIsNone(relay.task)
                    clock.return_value = 10.2
                    await relay.poll(client, True)
                    self.assertIsNotNone(relay.task, "A newly available combat owner should be retried promptly")
                    self.assertTrue(await relay.task)
                    await relay.poll(client, False)
                    clock.return_value = 10.8
                    await relay.poll(client, True)
                    self.assertIsNone(relay.task, "A persistent refusal should use the remaining backoff")
                    clock.return_value = 11.
                    await relay.poll(client, True)
                    self.assertIsNotNone(relay.task, "Time spent disconnected should count toward retry backoff")
                    if room_wait:
                        self.assertTrue(await relay.task)
                        clock.return_value = 11.02
                        await relay.poll(client, True)
                        self.assertIsNone(relay.task, "Room retries must still be paced")
                        clock.return_value = 11.06
                        await relay.poll(client, True)
                        self.assertIsNotNone(relay.task, "A new room wait needs a retry before the host deadline")
                        self.assertTrue(await relay.task)
                        clock.return_value = 11.08
                        await relay.poll(client, True)
                        self.assertIsNone(relay.task, "The same pending room still needs a paced retry")
                        clock.return_value = 11.12
                        await relay.poll(client, True)
                        self.assertIsNotNone(relay.task, "A second pending response must not back off past the deadline")
                    self.assertFalse(await relay.task)
                    await relay.poll(client, True)
                    self.assertFalse(await relay.task)
                    self.assertFalse(await relay.poll(client, True))
                expected = [shot, impact, impact, impact]
                if room_wait:
                    expected.extend((impact, impact))
                self.assertEqual(sent, [r.operation(namespace) for r in (*expected, later_shot)])

    async def test_guest_retries_combat_after_an_incomplete_owner_observation(self):
        save = OWNER.replace("-", "")
        scope = SESSION, EPOCH, save, AREA, PAWN
        visit = native_guest_inventory.Visit(SESSION, EPOCH, AREA, OWNER, PAWN)
        for record, refusal, effect in (
            (combat.MeleeContactInput(scope, 1, MELEE_CONTACT), "native_melee_contact_owner_unavailable", "hit"),
            (combat.DigInput(scope, 2, DIG_CONTACT), "stock_guest_dig_owner_unqualified", "-"),
            (combat.ContactInput(scope, 3, PELLETS), "native_weapon_contact_owner_unavailable", "pellets:dk"),
            (combat.ContactInput(scope, 3, PELLETS), "native_weapon_contact_room_pending", "pellets:dk"),
        ):
            with self.subTest(action=record.action):
                host = SimpleNamespace(last_seen=time.monotonic(), resident_native_host=True,
                                       party={"players": {OWNER: {"downed": False}}, "pending_spawns": {OWNER: {}}, "wipe": None},
                                       guest_lease_ids=lambda: {OWNER: "peer"})
                bridge = SimpleNamespace(local_bridge=object())
                state = combat.HostCombat()

                async def deliver(action, operation, target):
                    return await state.apply(host, bridge, "peer", OWNER, operation, target, action)

                client = SimpleNamespace(
                    last_game={"native_resident_guest_status": True, "save_scope": save},
                    stock_interaction_scope=lambda: (SESSION, EPOCH, AREA, PAWN),
                    invite={"character_id": OWNER}, control=Mock(),
                    bridge=SimpleNamespace(input_namespace=UUID(OWNER)),
                    gameplay_action=AsyncMock(side_effect=deliver),
                )
                relay = layout.GuestPersonalActions()
                receipt = {"map": AREA, "pawn": PAWN, "character": OWNER, "status": "applied", "effect": effect}
                retain = AsyncMock(side_effect=(TimeoutError(), LocalCommandDeferred(), LocalCommandReplyUnavailable(),
                                                 True, True))
                dispatch = AsyncMock(side_effect=({"status": refusal}, receipt))
                with (
                    patch.object(native_guest_inventory.HostSnapshots, "visit", return_value=visit),
                    patch.object(combat.native_inventory, "retain_guest_save", new=retain),
                    patch.object(combat, "command_with_receipt", new=dispatch),
                ):
                    self.assertTrue(await relay._send(client, record))
                    retain.assert_not_awaited()
                    host.party["pending_spawns"].clear()
                    for _ in range(3):
                        self.assertTrue(await relay._send(client, record))
                        dispatch.assert_not_awaited()
                    self.assertTrue(await relay._send(client, record))
                    self.assertFalse(await relay._send(client, record))
                    self.assertFalse(await relay._send(client, record))
                operation = record.operation(UUID(OWNER))
                self.assertEqual([request.args for request in client.gameplay_action.await_args_list],
                                 [(record.action, operation, record.target)] * 7)
                self.assertEqual([invocation.args for invocation in dispatch.await_args_list], [dispatch.await_args.args] * 2)
                self.assertEqual(dispatch.await_args.args[1][-2:], (record.body, f"op:{operation}"))
                self.assertEqual(retain.await_count, 5)

    async def test_dig_waits_briefly_for_its_matching_equipment_report(self):
        scope = SESSION, EPOCH, OWNER.replace("-", ""), AREA, PAWN
        record = combat.DigInput(scope, 1, DIG_CONTACT)
        selection = {"sequence": 7, "map": AREA, "pawn": PAWN, "guid": GUID}
        client = SimpleNamespace(
            last_game={"native_resident_guest_status": True, "save_scope": scope[2],
                       "native_guest_equipment_selection": selection},
            stock_interaction_scope=lambda: (SESSION, EPOCH, AREA, PAWN),
            invite={"character_id": OWNER}, control=Mock(),
            bridge=SimpleNamespace(input_namespace=UUID(OWNER)),
            gameplay_action=AsyncMock(side_effect=combat.party.RuleError("stock_guest_dig_equipment_changed")),
        )
        relay = layout.GuestPersonalActions()
        clock = Mock(return_value=10.)
        with patch.object(layout, "time", SimpleNamespace(monotonic=clock)):
            self.assertTrue(await relay._send(client, record))
            clock.return_value = 11.
            self.assertTrue(await relay._send(client, record))
            client.last_game["native_guest_equipment_selection"] = {**selection, "guid": "C" * 32}
            self.assertFalse(await relay._send(client, record))
            client.last_game["native_guest_equipment_selection"] = selection
            clock.return_value = 12.
            self.assertFalse(await relay._send(client, record))
        self.assertEqual([request.args for request in client.gameplay_action.await_args_list],
                         [(combat.DIG, record.operation(UUID(OWNER)), record.target)] * 4)

    async def test_pending_dig_allows_its_equipment_report_to_reach_host(self):
        scope = SESSION, EPOCH, OWNER.replace("-", ""), AREA, PAWN
        visit = native_guest_inventory.Visit(SESSION, EPOCH, AREA, OWNER, PAWN)
        record = combat.DigInput(scope, 1, DIG_CONTACT)
        selection = {"sequence": 7, "map": AREA, "pawn": PAWN, "guid": GUID}
        current_tool = None
        host = SimpleNamespace(last_seen=time.monotonic(), resident_native_host=True,
                               party={"players": {OWNER: {"downed": False}}, "pending_spawns": {}, "wipe": None},
                               guest_lease_ids=lambda: {OWNER: "peer"})
        bridge = SimpleNamespace(local_bridge=object())
        state = combat.HostCombat()
        weapon = combat.native_guest_weapon

        async def deliver(action, operation, target):
            nonlocal current_tool
            if action == weapon.SELECT_EQUIPMENT:
                current_tool = target.partition("@")[2]
                return {"native_guest_weapon": {"guid": current_tool, "status": "equipped"}}
            return await state.apply(host, bridge, "peer", OWNER, operation, target, action)

        async def stock_command(_bridge, command, _recovery, **_kwargs):
            self.assertEqual(command[-2], DIG_CONTACT)
            if current_tool != GUID:
                return {"status": "stock_guest_dig_equipment_changed"}
            return {"map": AREA, "pawn": PAWN, "character": OWNER, "status": "applied", "effect": "-"}

        client = SimpleNamespace(
            last_game={"native_resident_guest_status": True, "save_scope": scope[2], "map": AREA,
                       "pawns": {"local": {"name": PAWN}}, "native_guest_equipment_selection": selection},
            stock_interaction_scope=lambda: (SESSION, EPOCH, AREA, PAWN),
            host_session=SESSION, zone_epoch=EPOCH, expected_zone=AREA, stopping=False,
            last_equipment_selection=None, equipment_selection_retry=(None, 0.),
            invite={"character_id": OWNER}, control=Mock(),
            bridge=SimpleNamespace(input_namespace=UUID(OWNER)),
            gameplay_action=AsyncMock(side_effect=deliver),
        )
        relay = layout.GuestPersonalActions()
        relay.pending.extend((layout.LayoutInput(scope, 1, f"0:-:{GUID}"), record))
        with (
            patch.object(native_guest_inventory.HostSnapshots, "visit", return_value=visit),
            patch.object(combat.native_inventory, "retain_guest_save", new=AsyncMock(return_value=True)),
            patch.object(combat, "command_with_receipt", new=AsyncMock(side_effect=stock_command)) as dispatch,
        ):
            await weapon.service_equipment_selection(client, True, pending_actions=relay)
            client.gameplay_action.assert_not_awaited()
            relay.pending.popleft()
            self.assertTrue(await relay._send(client, record))
            client.last_game["native_guest_equipment_selection"] = {**selection, "guid": "C" * 32}
            await weapon.service_equipment_selection(client, True, pending_actions=relay)
            self.assertIsNone(current_tool)
            client.last_game["native_guest_equipment_selection"] = selection
            await weapon.service_equipment_selection(client, True, pending_actions=relay)
            self.assertEqual(current_tool, GUID)
            self.assertFalse(await relay._send(client, record))
            self.assertFalse(await relay._send(client, record))
        first, selected, retry, replay = (call.args for call in client.gameplay_action.await_args_list)
        self.assertEqual(first, retry)
        self.assertEqual(first, replay)
        self.assertEqual(selected[0], weapon.SELECT_EQUIPMENT)
        self.assertEqual(dispatch.await_count, 2)

    async def test_reload_report_preserves_large_typed_stack_transfers(self):
        ammo = combat.native_guest_weapon.guest_weapon_profiles.NINE_MM_BALL.item_path
        stacks = ";".join(f"{index:032X},2,1" for index in range(1, 65))
        body = f"{GUID}|{ammo}|0|64|128|64|{stacks}"

        def wire(report):
            return "\t".join((combat.RELOAD, SESSION, EPOCH, OWNER.replace("-", ""), AREA, PAWN, "2",
                              report)).encode("ascii")

        self.assertGreater(len(wire(body)), 1536)
        record = combat.parse_input(wire(body))
        self.assertEqual(record.target, f"{SESSION}@{EPOCH}@2@{body}")

        commands = []

        async def command(payload, timeout):
            nonce, action, pawn, character, visit, sequence, sent, operation = payload.decode("ascii").rstrip("\n").split("\t")
            self.assertEqual((pawn, character, visit, sequence, sent, operation),
                             (PAWN, OWNER, EPOCH, "2", body, f"op:{OP}"))
            commands.append((nonce, action))
            if action == combat.RELOAD:
                return "malformed reply\n"
            return f"{combat.RELOAD}-reply\t1\t{nonce}\t{AREA}\t{pawn}\t{character}\t{visit}\t{sequence}\t{operation}\tapplied\t-\n"

        bridge = runtime.Bridge(Path("."), None)
        bridge.local_bridge = SimpleNamespace(command=command)
        requested = (combat.RELOAD, PAWN, OWNER, EPOCH, "2", body, f"op:{OP}")
        result = await combat.command_with_receipt(bridge, requested, recovery(requested), timeout=.75)
        self.assertEqual(result["status"], "applied")
        self.assertEqual(commands, [(commands[0][0], combat.RELOAD), (commands[0][0], recovery(requested)[0])])
        for malformed in (body.replace("|128|64|", "|128|63|"), body + ";" + stacks.split(";")[0],
                          body.replace(stacks[:32], GUID), body.replace("|0|64|", "|00|64|"),
                          body.replace(ammo, ammo + "_unknown")):
            with self.subTest(report=malformed[:112]):
                self.assertIsNone(combat.parse_input(wire(malformed)))

    def test_reload_switch_preserves_merged_and_new_reserve_rows(self):
        ball = combat.native_guest_weapon.guest_weapon_profiles.NINE_MM_BALL.item_path
        ap = combat.native_guest_weapon.guest_weapon_profiles.NINE_MM_AP.item_path
        merged, new, spent = "A" * 32, "B" * 32, "C" * 32
        credits = f"{merged},5,11,-;{new},0,2,2829"
        empty_switch = f"{GUID}|{ap}|0|0|40|40|-|{ball}|8|{credits}"
        self.assertEqual(combat.parse_body(combat.RELOAD, empty_switch, 1)[-3:], (ball, "8", credits))
        loaded_switch = empty_switch.replace("|0|0|40|40|-|", f"|0|8|40|32|{spent},40,32|")
        self.assertEqual(combat.parse_body(combat.RELOAD, loaded_switch, 1)[2:6], (0, 8, 40, 32))
        for malformed in (
            empty_switch.replace(",0,2,", ",0,3,"),
            empty_switch.replace(merged, new),
            empty_switch.replace(merged, GUID),
            empty_switch.replace("2829", "-"),
            empty_switch.replace(",5,11,-", ",5,11,2829"),
            empty_switch.replace("|40|40|", "|40|39|"),
            loaded_switch.replace(merged, spent),
        ):
            with self.subTest(report=malformed), self.assertRaises(ValueError):
                combat.parse_body(combat.RELOAD, malformed, 1)

    def test_reflected_ammo_reload_keeps_the_native_scope_and_legacy_round_qualification(self):
        ammo = "/CoopContent/Ammo/Ammo_Test.Ammo_Test_C"
        previous = "/CoopContent/Ammo/Ammo_Original.Ammo_Original_C"
        stacks = f"{'1' * 32},9,8"
        reload = f"{GUID}|{ammo}|7|8|9|8|{stacks}"
        raw = "\t".join((combat.RELOAD, SESSION, EPOCH, OWNER.replace("-", ""), AREA, PAWN, "1", reload))
        self.assertIsInstance(combat.parse_input(raw.encode("ascii")), combat.ReloadInput)
        self.assertEqual(combat.parse_body(combat.RELOAD, reload, 1)[1], ammo)
        with self.assertRaisesRegex(ValueError, "unrecognized round"):
            combat.native_guest_weapon.reload_transfer({
                "transfer": f"same@{ammo}@{stacks}", "before": 7, "after": 8, "reserve_before": 9, "reserve_after": 8,
            })
        switch = f"{GUID}|{ammo}|0|0|9|9|-|{previous}|0|-"
        self.assertEqual(combat.parse_body(combat.RELOAD, switch, 2)[7], previous)
        for malformed in (reload.replace(ammo, ammo + "_other"), switch.replace(previous, ammo),
                          reload.replace(",9,8", ",9,7"), switch.replace(previous, "../Ammo_Original_C")):
            with self.subTest(malformed=malformed), self.assertRaises(ValueError):
                combat.parse_body(combat.RELOAD, malformed, 1)

    async def test_reload_and_subsequent_shot_share_a_sequence_and_replay(self):
        host = SimpleNamespace(last_seen=time.monotonic(), resident_native_host=True,
                               party={"players": {OWNER: {}}, "pending_spawns": {}, "wipe": None},
                               guest_lease_ids=lambda: {OWNER: "peer"})
        bridge = SimpleNamespace(local_bridge=object())
        visit = native_guest_inventory.Visit(SESSION, EPOCH, AREA, OWNER, PAWN)
        state = combat.HostCombat()
        ammo = combat.native_guest_weapon.guest_weapon_profiles.NINE_MM_BALL.item_path
        reload = f"{GUID}|{ammo}|7|8|9|8|{'1' * 32},9,8"
        receipt = {"map": AREA, "pawn": PAWN, "character": OWNER, "status": "applied", "effect": "-"}
        with (
            patch.object(native_guest_inventory.HostSnapshots, "visit", return_value=visit),
            patch.object(combat.native_inventory, "retain_guest_save", new_callable=AsyncMock, return_value=True),
            patch.object(combat, "command_with_receipt", new_callable=AsyncMock, side_effect=(
                receipt, receipt,
            )) as dispatch,
        ):
            before = f"{SESSION}@{EPOCH}@1@{reload}"
            after = f"{SESSION}@{EPOCH}@2@{SHOT}"
            settled = await state.apply(host, bridge, "peer", OWNER, OP, before, combat.RELOAD)
            self.assertEqual(await state.apply(host, bridge, "peer", OWNER, OP, before, combat.RELOAD), settled)
            self.assertEqual(settled[combat.ReloadInput.result_key]["reload"], reload)
            with self.assertRaisesRegex(combat.party.RuleError, "sequence_conflict"):
                await state.apply(host, bridge, "peer", OWNER, OP, after.replace("@2@", "@1@"), combat.SHOT)
            await state.apply(host, bridge, "peer", OWNER, "4" * 32, after, combat.SHOT)
            self.assertEqual([call.args[1][0] for call in dispatch.await_args_list],
                             [combat.RELOAD, combat.SHOT])
            for invocation in dispatch.await_args_list:
                self.assertEqual(invocation.args[2], recovery(invocation.args[1]))

    def test_resident_melee_accepts_bounded_runtime_prop_references(self):
        guid, hit = MELEE_CONTACT.replace(TARGET, "runtime:65535").rsplit(";", 1)[0].split("|")
        body = f"{guid}|{hit};-"
        self.assertEqual(combat.parse_body(combat.MELEE, body, 1), (guid, f"{hit};-"))
        self.assertFalse(combat.native_guest_melee.contact_payload(hit))
        for invalid in ("runtime:0", "runtime:01", "runtime:65536", "runtime:+1", "runtime:1.0"):
            with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                combat.parse_body(combat.MELEE, body.replace("runtime:65535", invalid), 1)

    def test_live_report_status_shows_first_blocked_action_without_payload(self):
        queue = layout.GuestPersonalActions()
        self.assertIsNone(queue.progress())
        scope = SESSION, EPOCH, OWNER, AREA, PAWN
        contact = combat.MeleeContactInput(scope, 1, MELEE_CONTACT)
        queue.pending.append(contact)
        self.assertIsNone(queue.progress()["wait_seconds"])
        self.assertFalse(queue._attempts)
        attempt = queue._attempt(contact)
        attempt.reason = "native_melee_contact_owner_unavailable"
        attempt.deferred = True
        state = queue.progress()
        self.assertEqual((state["first"], state["sequence"], state["reason"]),
                         (contact.action, 1, attempt.reason))
        self.assertTrue(state["deferred"])
        self.assertNotIn(MELEE_CONTACT, str(state))

    def test_two_stock_events_use_the_same_scoped_fifo(self):
        def wire(action, sequence, payload):
            fields = action, SESSION, EPOCH, OWNER.replace("-", ""), AREA, PAWN, str(sequence), payload
            return "\t".join(fields).encode("ascii")

        for index in range(1, 18):
            keyed = combat.parse_input(wire(combat.SHOT, 1, f"{SHOT}|{index}"))
            self.assertEqual(keyed.target, f"{SESSION}@{EPOCH}@1@{SHOT}|{index}")
        for invalid in ("", "0", "01", "-1", "18", "999", "1|2", "/Game/Weapon"):
            self.assertIsNone(combat.parse_input(wire(combat.SHOT, 1, f"{SHOT}|{invalid}")))
        shot = combat.parse_input(wire(combat.SHOT, 1, SHOT))
        contact = combat.parse_input(wire(combat.CONTACT, 2, CONTACT))
        self.assertEqual(shot.target, f"{SESSION}@{EPOCH}@1@{SHOT}")
        self.assertEqual(contact.target, f"{SESSION}@{EPOCH}@2@{CONTACT}")
        player_hit = combat.parse_input(wire(combat.CONTACT, 2, PLAYER_CONTACT))
        self.assertEqual(player_hit.target, f"{SESSION}@{EPOCH}@2@{PLAYER_CONTACT}")
        for invalid_id in ("player:-1", "player:0042", "player:2147483648"):
            self.assertIsNone(combat.parse_input(wire(combat.CONTACT, 2, CONTACT.replace(TARGET, invalid_id))))
        spawned_hit = combat.parse_input(wire(combat.CONTACT, 2, SPAWNED_CONTACT))
        self.assertEqual(spawned_hit.target, f"{SESSION}@{EPOCH}@2@{SPAWNED_CONTACT}")
        for invalid_id in ("npc:0", "npc:0001", "npc:65536", "npc:2.5", "npc:-3", "npc:forty"):
            self.assertIsNone(combat.parse_input(wire(combat.CONTACT, 2, CONTACT.replace(TARGET, invalid_id))))
        for details in ("|Spine1", "|-|12,5", "|-|12,-5", "|Spine1|12,-5"):
            body = SPAWNED_CONTACT + details
            self.assertEqual(combat.parse_input(wire(combat.CONTACT, 2, body)).target, f"{SESSION}@{EPOCH}@2@{body}")
        self.assertIsNone(combat.parse_input(wire(combat.CONTACT, 2, SPAWNED_CONTACT + "|-|5,12")))
        melee = combat.parse_input(wire(combat.MELEE, 2, MELEE_CONTACT))
        self.assertEqual(melee.target, f"{SESSION}@{EPOCH}@2@{MELEE_CONTACT}")
        streamed = "/Coop-Pack/Maps/Coop-Dock-Wing_Instance3.Dock-Wing:PersistentLevel.Worker-"
        streamed = streamed.ljust(384, "A")
        body = MELEE_CONTACT.replace(TARGET, streamed)
        self.assertEqual(combat.parse_input(wire(combat.MELEE, 2, body)).target, f"{SESSION}@{EPOCH}@2@{body}")
        for invalid_actor in (streamed + "A", streamed.replace(".Dock-Wing:", ".Dock.Wing:"),
                              streamed.replace("/Maps/", "/Maps//")):
            self.assertIsNone(combat.parse_input(wire(combat.MELEE, 2, MELEE_CONTACT.replace(TARGET, invalid_actor))))
        self.assertIsNone(combat.parse_input(wire(combat.MELEE, 2, MELEE_CONTACT.replace(";750;0;", ";nan;0;"))))
        legacy = MELEE_CONTACT.rsplit(";", 1)[0]
        self.assertTrue(combat.native_guest_melee.contact_payload(legacy.partition("|")[2]))
        self.assertIsNone(combat.parse_input(wire(combat.MELEE, 2, legacy)))
        self.assertIsNotNone(combat.parse_input(wire(combat.MELEE, 2, legacy + ";-")))
        for invalid in ("", "1" * 128, "spine\n02", "spine;02", "spine|02", "spine@02"):
            self.assertIsNone(combat.parse_input(wire(combat.MELEE, 2, legacy + ";" + invalid)))
        self.assertIsNone(combat.parse_input(wire(combat.SHOT, 1, f"{GUID}|8|6")))
        self.assertIsNone(combat.parse_input(wire(combat.CONTACT, 1, CONTACT)))
        self.assertIsNone(combat.parse_input(wire(combat.CONTACT, 2, CONTACT.replace("4000.25", "nan"))))
        self.assertIsNone(combat.parse_input(wire(combat.CONTACT, 2, CONTACT.replace(TARGET, "NPC_Stock_C " + TARGET))))
        instanced = CONTACT.replace("/Tut_Dock_P.", "/CoopDockWing.")
        contact = combat.parse_input(wire(combat.CONTACT, 2, instanced))
        self.assertEqual(contact.target, f"{SESSION}@{EPOCH}@2@{instanced}")
        invalid_export = CONTACT.replace(".Tut_Dock_P:", ".Invalid.Extra:")
        self.assertIsNone(combat.parse_input(wire(combat.CONTACT, 2, invalid_export)))
        dig = combat.parse_input(wire(combat.DIG, 2, DIG_CONTACT))
        self.assertEqual(dig.target, f"{SESSION}@{EPOCH}@2@{DIG_CONTACT}")
        self.assertIsNone(combat.parse_input(wire(combat.DIG, 2, DIG_CONTACT.replace("1.000000", "0.600000"))))

    def test_local_contact_receipt_requires_effect_and_exact_visit(self):
        fields = OP, combat.CONTACT, PAWN, OWNER, EPOCH, "2", CONTACT, f"op:{OP}"
        receipt = "\t".join((combat.CONTACT + "-reply", "1", OP, AREA, PAWN, OWNER,
                             EPOCH, "2", "op:" + OP, "applied", "damaged")) + "\n"
        self.assertEqual(combat.parse_reply(receipt, fields)["effect"], "damaged")
        with self.assertRaises(combat.ShotReceiptError):
            combat.parse_reply(receipt.replace(EPOCH, "7" * 32), fields)
        with self.assertRaises(combat.ShotReceiptError):
            combat.parse_reply(receipt.replace("damaged", "-"), fields)

    def test_stock_projectile_can_report_an_impulse_on_a_shared_runtime_body(self):
        body = CONTACT.replace(TARGET, "runtime:65535")
        scope = (combat.CONTACT, SESSION, EPOCH, OWNER.replace("-", ""), AREA, PAWN, "2")
        record = combat.parse_input("\t".join((*scope, body)).encode("ascii"))
        self.assertIsInstance(record, combat.ContactInput)
        self.assertEqual(combat.parse_body(combat.CONTACT, record.body, 2)[2], "runtime:65535")
        self.assertTrue(combat._contact_effect(record.body, "impacted"))
        for invalid in (body.replace("65535", "65536"), body.replace("65535", "0123"), body + "|Spine1"):
            self.assertIsNone(combat.parse_input("\t".join((*scope, invalid)).encode("ascii")))
        pellets = PELLETS.replace("npc:65535", "runtime:65535")
        self.assertTrue(combat._contact_effect(pellets, "pellets:id"))
        self.assertFalse(combat._contact_effect(pellets, "pellets:i"))

    async def test_projectile_prop_report_and_ack_use_the_exact_receipt_identity(self):
        record = combat.parse_input("\t".join((combat.CONTACT, SESSION, EPOCH, OWNER.replace("-", ""),
                                                AREA, PAWN, "2", PROP_CONTACT)).encode("ascii"))
        self.assertIsInstance(record, combat.ProjectilePropInput)
        self.assertEqual(combat.parse_body(combat.CONTACT, record.body, 2)[:7],
                         (1, GUID, "!prop", 0, 0, PAYLOAD_CLASS, (1, 2, 3)))
        for malformed in (PROP_CONTACT.replace("!prop|0|0", "!prop|0|4"),
                          PROP_CONTACT.replace("4.5,5,6", "24001,5,6"),
                          PROP_CONTACT.replace(PAYLOAD_CLASS, "/Script/Engine.Actor")):
            with self.subTest(body=malformed), self.assertRaises(ValueError):
                combat.parse_body(combat.CONTACT, malformed, 2)

        fields = OP, combat.CONTACT, PAWN, OWNER, EPOCH, "2", PROP_CONTACT, f"op:{OP}"
        receipt = (combat.CONTACT + f"-reply\t1\t{OP}\t{AREA}\t{PAWN}\t{OWNER}\t{EPOCH}\t2\top:{OP}"
                   "\tapplied\tprop:19\n")
        proof = combat.parse_reply(receipt, fields)
        with self.assertRaises(combat.ShotReceiptError):
            combat.parse_reply(receipt.replace("prop:19", "prop:65536"), fields)
        client = SimpleNamespace(projectile_prop_acks=combat.GuestProjectilePropAcks())
        await record.project(client, proof)
        self.assertEqual(client.projectile_prop_acks.scope, record.scope)
        self.assertEqual(dict(client.projectile_prop_acks.pending), {2: ("19", 0.)})
        ack = OP, combat.PROP_ACK, SESSION, EPOCH, "2", "19"
        ack_reply = "\t".join((combat.PROP_ACK + "-reply", "1", OP, *ack[2:], "accepted")) + "\n"
        self.assertEqual(combat.parse_reply(ack_reply, ack), {"status": "accepted"})
        with self.assertRaises(combat.ShotReceiptError):
            combat.parse_reply(ack_reply.replace("\t19\t", "\t18\t"), ack)

    async def test_projectile_prop_ack_retry_leaves_later_reports_available(self):
        save = OWNER.replace("-", "")
        record = combat.ProjectilePropInput((SESSION, EPOCH, save, AREA, PAWN), 2, PROP_CONTACT)
        namespace = UUID(int=1)
        operation = record.operation(namespace)
        proof = {"session": SESSION, "visit": EPOCH, "map": AREA, "character": OWNER, "sequence": 2,
                 "operation_id": operation, "contact": PROP_CONTACT, "status": "applied", "effect": "prop:19"}
        shot = combat.ShotInput(record.scope, 3, SHOT)
        shot_proof = {"session": SESSION, "visit": EPOCH, "map": AREA, "character": OWNER, "sequence": 3,
                      "operation_id": shot.operation(namespace), "shot": SHOT, "status": "applied", "effect": "-"}
        second_prop = combat.ProjectilePropInput(record.scope, 4, PROP_CONTACT)
        second_proof = {**proof, "operation_id": second_prop.operation(namespace), "sequence": 4, "effect": "prop:20"}
        client = SimpleNamespace(
            last_game={"native_resident_guest_status": True, "save_scope": save},
            stock_interaction_scope=Mock(return_value=(SESSION, EPOCH, AREA, PAWN)),
            invite={"character_id": OWNER}, control=SimpleNamespace(event=Mock()),
            projectile_prop_acks=combat.GuestProjectilePropAcks(),
            gameplay_action=AsyncMock(side_effect=[
                {record.result_key: proof}, {shot.result_key: shot_proof}, {second_prop.result_key: second_proof},
            ]),
            bridge=SimpleNamespace(input_namespace=namespace, local_bridge=object(), wake_guest_update=Mock(),
                                   command=AsyncMock(side_effect=[
                                       LocalCommandDeferred("local bridge busy"),
                                       {"status": "accepted"}, {"status": "accepted"},
                                   ])),
        )
        worker = layout.GuestPersonalActions()
        acknowledgments = client.projectile_prop_acks
        self.addAsyncCleanup(acknowledgments.close)
        clock = Mock(return_value=10.)
        with patch.object(combat, "time", SimpleNamespace(monotonic=clock)):
            self.assertFalse(await worker._send(client, record))
            await acknowledgments.sync(client, True)
            await acknowledgments.task
            self.assertFalse(await worker._send(client, shot))
            self.assertFalse(await worker._send(client, second_prop))
            await acknowledgments.sync(client, True)
            await acknowledgments.task
            self.assertEqual(tuple(acknowledgments.pending), (2,))
            clock.return_value = 10.3
            await acknowledgments.sync(client, True)
            await acknowledgments.task
        self.assertEqual(len(acknowledgments.pending), 0)
        self.assertEqual(client.gameplay_action.await_args_list, [
            call(combat.CONTACT, operation, record.target),
            call(combat.SHOT, shot.operation(namespace), shot.target),
            call(combat.CONTACT, second_prop.operation(namespace), second_prop.target),
        ])
        self.assertEqual(client.bridge.command.await_args_list, [
            call(combat.PROP_ACK, SESSION, EPOCH, str(sequence), reference,
                 timeout=.18, update_status=False, skip_if_busy=True)
            for sequence, reference in ((2, "19"), (4, "20"), (2, "19"))
        ])

        acknowledgments.queue(record.scope, 5, "21")
        client.stock_interaction_scope.return_value = None
        await acknowledgments.sync(client, False)
        self.assertIn(5, acknowledgments.pending)
        client.stock_interaction_scope.return_value = SESSION, "4" * 32, AREA, PAWN
        await acknowledgments.sync(client, True)
        self.assertFalse(acknowledgments.pending)
        self.assertEqual(client.bridge.command.await_count, 3)

    async def test_projectile_prop_ack_does_not_wait_in_guest_gameplay_poll(self):
        save = OWNER.replace("-", "")
        started, release = asyncio.Event(), asyncio.Event()

        async def slow_receipt(*args, **options):
            started.set()
            await release.wait()
            return {"status": "accepted"}

        bridge = SimpleNamespace(local_bridge=object(), command=AsyncMock(side_effect=slow_receipt),
                                 wake_guest_update=Mock())
        visit = SESSION, EPOCH, AREA, PAWN
        client = SimpleNamespace(bridge=bridge, last_game={"native_resident_guest_status": True, "save_scope": save},
                                 stock_interaction_scope=lambda: visit)
        acknowledgments = combat.GuestProjectilePropAcks()
        self.addAsyncCleanup(acknowledgments.close)
        scope = SESSION, EPOCH, save, AREA, PAWN
        acknowledgments.queue(scope, 2, "19")
        try:
            await asyncio.wait_for(acknowledgments.sync(client, True), .05)
            await asyncio.wait_for(started.wait(), 1)
            acknowledgments.queue(scope, 3, "20")
            await asyncio.wait_for(acknowledgments.sync(client, True), .05)
            bridge.command.assert_awaited_once()
            self.assertEqual(tuple(acknowledgments.pending), (2, 3))
        finally:
            release.set()
        await asyncio.wait_for(acknowledgments.task, 1)
        self.assertEqual(tuple(acknowledgments.pending), (3,))
        bridge.wake_guest_update.assert_called_once()

        started.clear()
        release.clear()
        await acknowledgments.sync(client, True)
        old_task = acknowledgments.task
        await asyncio.wait_for(started.wait(), 1)
        visit = SESSION, "4" * 32, AREA, PAWN
        await acknowledgments.sync(client, True)
        self.assertTrue(old_task.cancelled())
        self.assertFalse(acknowledgments.pending)
        self.assertIsNone(acknowledgments.task)

    async def test_projectile_detonation_uses_existing_shot_sequence_and_exact_replay(self):
        record = combat.parse_input("\t".join((combat.CONTACT, SESSION, EPOCH, OWNER.replace("-", ""),
                                                AREA, PAWN, "2", DETONATION)).encode("ascii"))
        self.assertEqual(record.target, f"{SESSION}@{EPOCH}@2@{DETONATION}")
        payload = combat.parse_body(combat.CONTACT, DETONATION, 2)
        self.assertEqual(payload[:6], (1, GUID, "!blast", 0, "projectilefrag", (1, 2, 3)))
        self.assertEqual(payload[-2][::10], (800, 500))
        self.assertEqual(payload[-1][::10], (400, 250))
        for malformed in (DETONATION + ",0", DETONATION.replace("!blast|0", "!blast|32"),
                          DETONATION.replace("projectilefrag", "pipebomb"),
                          DETONATION.replace("|1,2,3|", "|1,2,nan|"), DETONATION.replace("|5|", "|8|")):
            with self.subTest(body=malformed), self.assertRaises(ValueError):
                combat.parse_body(combat.CONTACT, malformed, 2)
        with self.assertRaises(ValueError):
            combat.parse_body(combat.CONTACT, DETONATION, 1)

        host = SimpleNamespace(last_seen=time.monotonic(), resident_native_host=True,
                               party={"players": {OWNER: {"downed": False}}, "pending_spawns": {}, "wipe": None},
                               guest_lease_ids=lambda: {OWNER: "peer"})
        bridge = SimpleNamespace(local_bridge=object())
        visit = native_guest_inventory.Visit(SESSION, EPOCH, AREA, OWNER, PAWN)
        worker = combat.HostCombat()
        local = OP, combat.CONTACT, PAWN, OWNER, EPOCH, "2", DETONATION, f"op:{OP}"
        receipt = "\t".join((combat.CONTACT + "-reply", "1", OP, AREA, PAWN, OWNER,
                             EPOCH, "2", f"op:{OP}", "applied", "detonated")) + "\n"
        with self.assertRaises(combat.ShotReceiptError):
            combat.parse_reply(receipt.replace("detonated", "damaged"), local)
        reply = combat.parse_reply(receipt, local)
        with (
            patch.object(native_guest_inventory.HostSnapshots, "visit", return_value=visit),
            patch.object(combat.native_inventory, "retain_guest_save", new_callable=AsyncMock, return_value=True),
            patch.object(combat, "command_with_receipt", new_callable=AsyncMock, return_value=reply) as dispatch,
        ):
            result = await worker.apply(host, bridge, "peer", OWNER, OP, record.target, combat.CONTACT)
            proof = result[combat.ContactInput.result_key]
            self.assertTrue(record.verifies(proof, OWNER, OP))
            self.assertEqual(await worker.apply(host, bridge, "peer", OWNER, OP, record.target, combat.CONTACT), result)
            with self.assertRaisesRegex(combat.party.RuleError, "sequence_conflict"):
                await worker.apply(host, bridge, "peer", OWNER, OP, record.target.replace("1,2,3", "1,2,4"), combat.CONTACT)
            dispatch.assert_awaited_once()

    def test_pellet_batch_preserves_stock_impact_order_and_requires_unique_ordinals(self):
        def wire(body):
            return "\t".join((combat.CONTACT, SESSION, EPOCH, OWNER.replace("-", ""), AREA, PAWN, "2",
                               body)).encode("ascii")

        shot, guid, contacts = combat.parse_body(combat.CONTACT, PELLETS, 2)
        self.assertEqual((shot, guid), (1, GUID))
        self.assertEqual([(row[0], row[1]) for row in contacts], [(7, "npc:65535"), (2, TARGET)])
        self.assertEqual(contacts[1][-1], "Spine1")
        self.assertIsNotNone(combat.parse_input(wire(PELLETS.split(";")[0])))
        report = combat.parse_input(wire(PELLETS))
        self.assertEqual(report.target, f"{SESSION}@{EPOCH}@2@{PELLETS}")
        large_shot = PELLETS.replace("#7|", "#29|").replace("#2|", "#10|")
        _, _, large_contacts = combat.parse_body(combat.CONTACT, large_shot, 2)
        self.assertEqual([contact[0] for contact in large_contacts], [29, 10])
        self.assertEqual(combat.parse_input(wire(large_shot)).body, large_shot)
        for malformed in (PELLETS + ";", PELLETS.replace("#2", "#7"), PELLETS.replace("#2", "#32"),
                          large_shot.replace("#10|", "#29|"),
                          PELLETS.replace("#2", "#02"), PELLETS.replace("#2", "2"),
                          PELLETS.replace("4001,0,-10", "nan,0,-10"), PELLETS.replace(";#", ";\n#")):
            with self.subTest(body=malformed):
                self.assertIsNone(combat.parse_input(wire(malformed)))

    def test_pellet_reply_requires_one_exact_disposition_per_impact(self):
        command = OP, combat.CONTACT, PAWN, OWNER, EPOCH, "2", PELLETS, f"op:{OP}"

        def receipt(effect):
            return "\t".join((combat.CONTACT + "-reply", "1", OP, AREA, PAWN, OWNER, EPOCH, "2",
                              "op:" + OP, "applied", effect)) + "\n"

        self.assertEqual(combat.parse_reply(receipt("pellets:dx"), command)["effect"], "pellets:dx")
        for malformed in ("pellets:d", "pellets:dxd", "pellets:dz", "damaged", "-"):
            with self.subTest(effect=malformed), self.assertRaises(combat.ShotReceiptError):
                combat.parse_reply(receipt(malformed), command)
        with self.assertRaises(combat.ShotReceiptError):
            combat.parse_reply(receipt("pellets:dx"), (*command[:6], CONTACT, command[-1]))

    def test_skeletal_projectile_contact_preserves_only_a_bounded_npc_bone(self):
        def wire(body):
            fields = combat.CONTACT, SESSION, EPOCH, OWNER.replace("-", ""), AREA, PAWN, "2", body
            return "\t".join(fields).encode("utf-8")

        original = combat.parse_body(combat.CONTACT, CONTACT, 2)
        self.assertEqual(len(original), 5)
        for bone in ("Spine1", "Upper Spine-02", "A" * 127):
            body = f"{CONTACT}|{bone}"
            self.assertEqual(combat.parse_body(combat.CONTACT, body, 2), (*original, bone))
            self.assertEqual(combat.parse_input(wire(body)).target, f"{SESSION}@{EPOCH}@2@{body}")
        for bone in ("", "-", "nOnE", "A" * 128, "spine\n1", "spine\t1", "spine;1", "spine|1", "spine@1", "é"):
            self.assertIsNone(combat.parse_input(wire(f"{CONTACT}|{bone}")))
        self.assertIsNone(combat.parse_input(wire(PLAYER_CONTACT + "|Spine1")))

    def test_spawned_npc_contact_preserves_live_damage_without_allowing_healing(self):
        for bone in ("-", "Spine1"):
            payload = f"{SPAWNED_CONTACT}|{bone}|350,230.45180723"
            self.assertEqual(combat.parse_body(combat.CONTACT, payload, 2)[-2:], (bone, "350,230.45180723"))
        for target in (CONTACT, PLAYER_CONTACT, SPAWNED_CONTACT.replace("npc:", "runtime:")):
            with self.assertRaises(ValueError):
                combat.parse_body(combat.CONTACT, target + "|-|350,230", 2)
        for values in ("1,1", "1,2", "0,2", "10000001,1", "1,nan"):
            with self.assertRaises(ValueError):
                combat.parse_body(combat.CONTACT, SPAWNED_CONTACT + "|-|" + values, 2)

    def test_projectile_defeat_requires_a_bounded_npc_health_crossing(self):
        original = combat.parse_body(combat.CONTACT, CONTACT, 2)
        for bone in ("RightForeArm", "-"):
            payload = f"{CONTACT}|{bone}|35.135023,-7.297336"
            self.assertEqual(combat.parse_body(combat.CONTACT, payload, 2),
                             (*original, bone, "35.135023,-7.297336"))
        for health in ("0,0", "-1,-2", "5,4", "nan,-1", "1,-inf", "1e2,-1", "1,-10000001", "1,-1,0"):
            with self.subTest(health=health), self.assertRaises(ValueError):
                combat.parse_body(combat.CONTACT, f"{SKELETAL_CONTACT}|{health}", 2)
        with self.assertRaises(ValueError):
            combat.parse_body(combat.CONTACT, PLAYER_CONTACT + "|-|5,-1", 2)

    async def test_mounted_npc_defeat_keeps_the_full_actor_and_bone_in_the_receipt(self):
        level = "/Custom-Campaign/Maps/Streamed_Room.Streamed_Room:PersistentLevel."
        actor = level + "Enemy" + "X" * (384 - len(level) - len("Enemy"))
        bone = "Spine_" + "B" * 121
        sequence = 2**53 - 1
        point = "-1999999.8750,-1999499.1875,-1800000.1250"
        velocity = "-120000.2500,-65000.3125,99550.1250"
        body = f"{sequence - 1}|{GUID}|#17|{actor}|{point}|{velocity}|{bone}|100000.12345678,-100000.23456789"
        fields = combat.CONTACT, SESSION, EPOCH, OWNER.replace("-", ""), AREA, PAWN, str(sequence), body
        self.assertGreater(len(body), 640)
        report = combat.parse_input("\t".join(fields).encode("ascii"))
        self.assertIsInstance(report, combat.ContactInput)
        self.assertEqual(report.body, body)

        visit = native_guest_inventory.Visit(SESSION, EPOCH, AREA, OWNER, PAWN)
        host = SimpleNamespace(last_seen=time.monotonic(), resident_native_host=True, control=Mock(),
                               party={"players": {OWNER: {"downed": False}}, "pending_spawns": {}, "wipe": None},
                               guest_lease_ids=lambda: {OWNER: "lease"})
        bridge = runtime.Bridge(Path("unused"), None)

        async def settle(request, timeout):
            nonce, action, pawn, owner, epoch, sent_sequence, sent_body, operation = request.decode("ascii").strip().split("\t")
            self.assertEqual((action, pawn, owner, epoch, sent_sequence, sent_body, operation),
                             (combat.CONTACT, PAWN, OWNER, EPOCH, str(sequence), body, f"op:{OP}"))
            fields = combat.CONTACT + "-reply", "1", nonce, AREA, pawn, owner, epoch, sent_sequence, operation, "applied", "pellets:k"
            return "\t".join(fields) + "\n"

        bridge.local_bridge = SimpleNamespace(command=AsyncMock(side_effect=settle))
        state = combat.HostCombat()
        with (patch.object(native_guest_inventory.HostSnapshots, "visit", return_value=visit),
              patch.object(combat.native_inventory, "retain_guest_save", new=AsyncMock(return_value=True))):
            result = await state.apply(host, bridge, "peer", OWNER, OP, report.target, combat.CONTACT)
            self.assertTrue(report.verifies(result[report.result_key], OWNER, OP))
            self.assertEqual(result[report.result_key]["effect"], "pellets:k")
            self.assertEqual(await state.apply(host, bridge, "peer", OWNER, OP, report.target, combat.CONTACT), result)
        bridge.local_bridge.command.assert_awaited_once()

    async def test_mounted_melee_keeps_full_component_and_bone_through_receipt_recovery(self):
        area = "/Custom-Campaign/" + "LongPath" * 18 + "/Foundry"
        pawn = f"Player_FP_C {area}.Foundry:PersistentLevel.Player_FP_C_2147483647"
        room = "/Custom-Campaign/Maps/Streamed_Foundry.Streamed_Foundry:PersistentLevel."
        actor = room + "E" * (384 - len(room))
        component = "Imported Mesh-" + "C" * 113
        bone = "Large Bone-" + "B" * 116
        direction = "0.5773502691896258"
        scalar = "-1.2345678912345678912345e-307"
        body = f"{GUID}|" + ";".join((actor, component, *([scalar] * 3), *([direction] * 3), scalar,
                                      "0", *([scalar] * 11), bone))
        fields = combat.MELEE, SESSION, EPOCH, OWNER.replace("-", ""), area, pawn, "2", body
        wire = "\t".join(fields).encode("ascii")
        self.assertGreater(len(wire), 1536)
        self.assertGreater(len(body), 1024)
        report = combat.parse_input(wire)
        self.assertIsInstance(report, combat.MeleeContactInput)
        self.assertEqual(report.body, body)

        visit = native_guest_inventory.Visit(SESSION, EPOCH, area, OWNER, pawn)
        host = SimpleNamespace(last_seen=time.monotonic(), resident_native_host=True, control=Mock(),
                               party={"players": {OWNER: {"downed": False}}, "pending_spawns": {}, "wipe": None},
                               guest_lease_ids=lambda: {OWNER: "lease"})
        bridge = runtime.Bridge(Path("unused"), None)
        dispatched = []

        async def settle(request, timeout):
            self.assertGreater(len(request), 1536)
            nonce, action, target, owner, epoch, sequence, sent_body, operation = request.decode("ascii").strip().split("\t")
            self.assertEqual((target, owner, epoch, sequence, sent_body, operation),
                             (pawn, OWNER, EPOCH, "2", body, f"op:{OP}"))
            dispatched.append(action)
            if action == combat.MELEE:
                raise LocalCommandReplyUnavailable("Stock death receipt was delayed")
            reply = combat.MELEE + "-reply", "1", nonce, area, target, owner, epoch, sequence, operation, "applied", "defeated"
            return "\t".join(reply) + "\n"

        bridge.local_bridge = SimpleNamespace(command=AsyncMock(side_effect=settle))
        state = combat.HostCombat()
        with (patch.object(native_guest_inventory.HostSnapshots, "visit", return_value=visit),
              patch.object(combat.native_inventory, "retain_guest_save", new=AsyncMock(return_value=True))):
            result = await state.apply(host, bridge, "peer", OWNER, OP, report.target, combat.MELEE)
            self.assertEqual(result[report.result_key]["effect"], "defeated")
            self.assertEqual(await state.apply(host, bridge, "peer", OWNER, OP, report.target, combat.MELEE), result)
        self.assertEqual(dispatched, [combat.MELEE, combat.MELEE + combat.RECOVER_SUFFIX])

    async def test_contact_replays_and_defers_live_level_membership_to_native(self):
        host = SimpleNamespace(last_seen=time.monotonic(), resident_native_host=True,
                               party={"players": {OWNER: {"downed": False}}, "pending_spawns": {}, "wipe": None},
                               guest_lease_ids=lambda: {OWNER: "peer"})
        bridge = SimpleNamespace(local_bridge=object())
        visit = native_guest_inventory.Visit(SESSION, EPOCH, AREA, OWNER, PAWN)
        state = combat.HostCombat()
        with (
            patch.object(native_guest_inventory.HostSnapshots, "visit", return_value=visit),
            patch.object(combat.native_inventory, "retain_guest_save", new_callable=AsyncMock, return_value=True),
            patch.object(combat, "command_with_receipt", new_callable=AsyncMock, side_effect=(
                {"map": AREA, "pawn": PAWN, "character": OWNER, "status": "applied", "effect": "pellets:dk"},
                {"status": "native_weapon_contact_target"},
                {"map": AREA, "pawn": PAWN, "character": OWNER, "status": "applied", "effect": "pellets:dx"},
            )) as dispatch,
        ):
            streamed_actor = ("/Game/Classes/Maps/Maps_Dungeons/Coop-Dock-Wing_Instance3.Dock-Wing:PersistentLevel."
                              + "MountedNPC_" + "A" * 180)
            self.assertGreater(len(streamed_actor), 256)
            streamed = PELLETS.replace(TARGET, streamed_actor)
            target = f"{SESSION}@{EPOCH}@2@{streamed}"
            result = await state.apply(host, bridge, "peer", OWNER, OP, target, combat.CONTACT)
            self.assertEqual(result[combat.ContactInput.result_key]["effect"], "pellets:dk")
            self.assertEqual(await state.apply(host, bridge, "peer", OWNER, OP, target, combat.CONTACT), result)
            dispatch.assert_awaited_once()

            foreign = CONTACT.replace("Tut_Dock_P", "CrossRoads_P")
            with self.assertRaisesRegex(combat.party.RuleError, "^native_weapon_contact_target$"):
                await state.apply(host, bridge, "peer", OWNER, OP, f"{SESSION}@{EPOCH}@3@{foreign}", combat.CONTACT)
            mixed = PELLETS.replace("Tut_Dock_P", "CrossRoads_P")
            result = await state.apply(host, bridge, "peer", OWNER, OP, f"{SESSION}@{EPOCH}@4@{mixed}", combat.CONTACT)
            self.assertEqual(result[combat.ContactInput.result_key]["effect"], "pellets:dx")
            self.assertEqual([call.args[1][-2] for call in dispatch.await_args_list], [streamed, foreign, mixed])

    async def test_native_combat_refusal_keeps_a_bounded_host_diagnostic(self):
        host = SimpleNamespace(last_seen=time.monotonic(), resident_native_host=True, control=Mock(),
                               party={"players": {OWNER: {"downed": False}}, "pending_spawns": {}, "wipe": None},
                               guest_lease_ids=lambda: {OWNER: "peer"})
        bridge = SimpleNamespace(local_bridge=object())
        visit = native_guest_inventory.Visit(SESSION, EPOCH, AREA, OWNER, PAWN)
        state = combat.HostCombat()
        reason = "native_weapon_contact_target"
        with (
            patch.object(native_guest_inventory.HostSnapshots, "visit", return_value=visit),
            patch.object(combat.native_inventory, "retain_guest_save", new=AsyncMock(return_value=True)),
            patch.object(combat, "command_with_receipt", new=AsyncMock(return_value={"status": reason})),
        ):
            for sequence in (2, 3):
                with self.assertRaisesRegex(combat.party.RuleError, reason):
                    await state.apply(host, bridge, "peer", OWNER, OP, f"{SESSION}@{EPOCH}@{sequence}@{CONTACT}",
                                      combat.CONTACT)
        host.control.event.assert_called_once_with("native_combat_refused", retain_fault=True, character_id=OWNER,
                                                    map=AREA, action=combat.CONTACT, sequence=2, reason=reason)

    async def test_unverified_melee_is_not_replayed_and_keeps_later_swings_available(self):
        host = SimpleNamespace(last_seen=time.monotonic(), resident_native_host=True, control=Mock(),
                               party={"players": {OWNER: {"downed": False}}, "pending_spawns": {}, "wipe": None},
                               guest_lease_ids=lambda: {OWNER: "peer"})
        bridge = SimpleNamespace(local_bridge=object())
        visit = native_guest_inventory.Visit(SESSION, EPOCH, AREA, OWNER, PAWN)
        state = combat.HostCombat()
        source = f"{SESSION}@{EPOCH}"
        accepted = {"map": AREA, "pawn": PAWN, "character": OWNER, "status": "applied"}
        unverified = "mutation_unverified_guest_melee_contact_readback"
        with (
            patch.object(native_guest_inventory.HostSnapshots, "visit", return_value=visit) as lookup,
            patch.object(combat.native_inventory, "retain_guest_save", new=AsyncMock(return_value=True)),
            patch.object(combat, "command_with_receipt", new=AsyncMock(side_effect=(
                {**accepted, "effect": "hit"}, {"status": unverified}, {**accepted, "effect": "defeated"},
                {**accepted, "effect": "-"},
                {**accepted, "effect": "-"}, {**accepted, "effect": "hit"},
            ))) as dispatch,
        ):
            original = f"{source}@1@{MELEE_CONTACT}"
            uncertain = f"{source}@2@{MELEE_CONTACT}"
            uncertain_operation = "4" * 32
            receipt = await state.apply(host, bridge, "peer", OWNER, OP, original, combat.MELEE)
            with self.assertRaisesRegex(combat.party.RuleError, unverified):
                await state.apply(host, bridge, "peer", OWNER, uncertain_operation, uncertain, combat.MELEE)
            next_swing = await state.apply(
                host, bridge, "peer", OWNER, "5" * 32, f"{source}@3@{MELEE_CONTACT}", combat.MELEE)
            self.assertEqual(next_swing[combat.MeleeContactInput.result_key]["effect"], "defeated")
            self.assertEqual(await state.apply(host, bridge, "peer", OWNER, OP, original, combat.MELEE), receipt)
            with self.assertRaisesRegex(combat.party.RuleError, unverified):
                await state.apply(host, bridge, "peer", OWNER, uncertain_operation, uncertain, combat.MELEE)
            with self.assertRaisesRegex(combat.party.RuleError, "sequence_conflict"):
                await state.apply(host, bridge, "peer", OWNER, "a" * 32, uncertain, combat.MELEE)
            await state.apply(host, bridge, "peer", OWNER, "6" * 32, f"{source}@4@{SHOT}", combat.SHOT)
            await state.apply(host, bridge, "peer", OWNER, "7" * 32, f"{source}@5@{DIG_CONTACT}", combat.DIG)
            destination = "8" * 32
            lookup.return_value = native_guest_inventory.Visit(SESSION, destination, AREA, OWNER, PAWN)
            returned = await state.apply(
                host, bridge, "peer", OWNER, "9" * 32, f"{SESSION}@{destination}@1@{MELEE_CONTACT}", combat.MELEE)
            self.assertEqual(returned[combat.MeleeContactInput.result_key]["effect"], "hit")
            self.assertEqual([call.args[1][0] for call in dispatch.await_args_list],
                             [combat.MELEE, combat.MELEE, combat.MELEE, combat.SHOT, combat.DIG, combat.MELEE])
        host.control.event.assert_called_once_with("native_weapon_shot_unverified", character_id=OWNER,
                                                   action=combat.MELEE, operation_id="4" * 32, reason=unverified)

    async def test_unverified_dig_receipt_stays_exact_without_blocking_the_next_contact(self):
        host = SimpleNamespace(last_seen=time.monotonic(), resident_native_host=True, control=Mock(),
                               party={"players": {OWNER: {"downed": False}}, "pending_spawns": {}, "wipe": None},
                               guest_lease_ids=lambda: {OWNER: "peer"})
        bridge = SimpleNamespace(local_bridge=object())
        visit = native_guest_inventory.Visit(SESSION, EPOCH, AREA, OWNER, PAWN)
        state = combat.HostCombat()
        rejected = "mutation_unverified_stock_guest_dig_contact"
        first = f"{SESSION}@{EPOCH}@1@{DIG_CONTACT}"
        elsewhere = DIG_CONTACT.replace("1.0000,2.0000", "120.0000,200.0000")
        second = f"{SESSION}@{EPOCH}@2@{elsewhere}"
        next_operation = "4" * 32
        with (
            patch.object(native_guest_inventory.HostSnapshots, "visit", return_value=visit),
            patch.object(combat.native_inventory, "retain_guest_save", new=AsyncMock(return_value=True)),
            patch.object(combat, "command_with_receipt", new=AsyncMock(side_effect=(
                {"status": rejected},
                {"map": AREA, "pawn": PAWN, "character": OWNER, "status": "applied", "effect": "-"},
            ))) as dispatch,
        ):
            with self.assertRaisesRegex(combat.party.RuleError, rejected):
                await state.apply(host, bridge, "peer", OWNER, OP, first, combat.DIG)
            result = await state.apply(host, bridge, "peer", OWNER, next_operation, second, combat.DIG)
            self.assertEqual(result[combat.DigInput.result_key]["contact"], elsewhere)
            with self.assertRaisesRegex(combat.party.RuleError, rejected):
                await state.apply(host, bridge, "peer", OWNER, OP, first, combat.DIG)
            self.assertEqual(await state.apply(host, bridge, "peer", OWNER, next_operation, second, combat.DIG), result)
            self.assertEqual([call.args[1][-2] for call in dispatch.await_args_list], [DIG_CONTACT, elsewhere])
        host.control.event.assert_called_once_with("native_weapon_shot_unverified", character_id=OWNER,
                                                   action=combat.DIG, operation_id=OP, reason=rejected)

    async def test_unverified_ammo_debit_still_blocks_reload_and_projectile_contact(self):
        host = SimpleNamespace(last_seen=time.monotonic(), resident_native_host=True, control=Mock(),
                               party={"players": {OWNER: {"downed": False}}, "pending_spawns": {}, "wipe": None},
                               guest_lease_ids=lambda: {OWNER: "peer"})
        bridge = SimpleNamespace(local_bridge=object())
        visit = native_guest_inventory.Visit(SESSION, EPOCH, AREA, OWNER, PAWN)
        state = combat.HostCombat()
        source = f"{SESSION}@{EPOCH}"
        ammo = combat.native_guest_weapon.guest_weapon_profiles.NINE_MM_BALL.item_path
        reload = f"{GUID}|{ammo}|0|3|64|61|{'1' * 32},64,61"
        unverified = "mutation_unverified_weapon_shot_ammo"
        with (
            patch.object(native_guest_inventory.HostSnapshots, "visit", return_value=visit),
            patch.object(combat.native_inventory, "retain_guest_save", new=AsyncMock(return_value=True)),
            patch.object(combat, "command_with_receipt", new=AsyncMock(side_effect=(
                {"status": unverified},
                {"map": AREA, "pawn": PAWN, "character": OWNER, "status": "applied", "effect": "hit"},
            ))) as dispatch,
        ):
            with self.assertRaisesRegex(combat.party.RuleError, unverified):
                await state.apply(host, bridge, "peer", OWNER, OP, f"{source}@1@{SHOT}", combat.SHOT)
            for action, body in ((combat.CONTACT, CONTACT), (combat.RELOAD, reload)):
                with self.assertRaisesRegex(combat.party.RuleError, "verification_required"):
                    await state.apply(host, bridge, "peer", OWNER, "4" * 32, f"{source}@2@{body}", action)
            await state.apply(host, bridge, "peer", OWNER, "5" * 32, f"{source}@3@{MELEE_CONTACT}", combat.MELEE)
            self.assertEqual([call.args[1][0] for call in dispatch.await_args_list], [combat.SHOT, combat.MELEE])

    async def test_unverified_contact_is_not_reapplied_and_leaves_ammo_and_later_hits_available(self):
        host = SimpleNamespace(last_seen=time.monotonic(), resident_native_host=True, control=Mock(),
                               party={"players": {OWNER: {"downed": False}}, "pending_spawns": {}, "wipe": None},
                               guest_lease_ids=lambda: {OWNER: "peer"})
        visit = native_guest_inventory.Visit(SESSION, EPOCH, AREA, OWNER, PAWN)
        state = combat.HostCombat()
        source = f"{SESSION}@{EPOCH}"
        ammo = combat.native_guest_weapon.guest_weapon_profiles.NINE_MM_BALL.item_path
        reload = f"{GUID}|{ammo}|7|8|9|8|{'1' * 32},9,8"
        unverified = "mutation_unverified_guest_weapon_contact"
        commands = []

        async def command(payload, timeout):
            nonce, action, pawn, character, epoch, sequence, body, operation = (
                payload.decode("ascii").removesuffix("\n").split("\t"))
            commands.append((action, sequence, nonce))
            kind = action.removesuffix(combat.RECOVER_SUFFIX)
            if action == combat.CONTACT and sequence == "2":
                raise TimeoutError
            status = unverified if sequence == "2" else "applied"
            effect = "damaged" if kind == combat.CONTACT and status == "applied" else "-"
            return "\t".join((kind + "-reply", "1", nonce, AREA, pawn, character, epoch,
                              sequence, operation, status, effect)) + "\n"

        bridge = runtime.Bridge(Path("."), None)
        bridge.local_bridge = SimpleNamespace(command=command)
        impact = f"{source}@2@{CONTACT}"
        impact_op = "8" * 32
        with (
            patch.object(native_guest_inventory.HostSnapshots, "visit", return_value=visit),
            patch.object(combat.native_inventory, "retain_guest_save", new=AsyncMock(return_value=True)),
        ):
            await state.apply(host, bridge, "peer", OWNER, OP, f"{source}@1@{SHOT}", combat.SHOT)
            with self.assertRaisesRegex(combat.party.RuleError, unverified):
                await state.apply(host, bridge, "peer", OWNER, impact_op, impact, combat.CONTACT)
            self.assertEqual(commands[1][2], commands[2][2])
            await state.apply(host, bridge, "peer", OWNER, "4" * 32, f"{source}@3@{reload}", combat.RELOAD)
            await state.apply(host, bridge, "peer", OWNER, "5" * 32, f"{source}@4@{SHOT}", combat.SHOT)
            following = CONTACT.replace("1|", "4|", 1)
            result = await state.apply(
                host, bridge, "peer", OWNER, "6" * 32, f"{source}@5@{following}", combat.CONTACT)
            self.assertEqual(result[combat.ContactInput.result_key]["effect"], "damaged")
            with self.assertRaisesRegex(combat.party.RuleError, unverified):
                await state.apply(host, bridge, "peer", OWNER, impact_op, impact, combat.CONTACT)
            with self.assertRaisesRegex(combat.party.RuleError, "sequence_conflict"):
                await state.apply(host, bridge, "peer", OWNER, "7" * 32, impact, combat.CONTACT)
        self.assertEqual([(action, sequence) for action, sequence, _ in commands], [
            (combat.SHOT, "1"), (combat.CONTACT, "2"), (combat.CONTACT + combat.RECOVER_SUFFIX, "2"),
            (combat.RELOAD, "3"), (combat.SHOT, "4"), (combat.CONTACT, "5"),
        ])
        host.control.event.assert_called_once_with("native_weapon_shot_unverified", character_id=OWNER,
                                                   action=combat.CONTACT, operation_id=impact_op, reason=unverified)

    async def test_ammo_and_impact_retries_are_exact_and_leave_campaign_running(self):
        host = SimpleNamespace(last_game={"map": AREA}, last_seen=time.monotonic(), resident_native_host=True,
                               stopping=False, party={"players": {OWNER: {"downed": False}},
                                                      "pending_spawns": {}, "wipe": None},
                               control=SimpleNamespace(event=Mock()), guest_lease_ids=lambda: {OWNER: "peer"})
        bridge = SimpleNamespace(local_bridge=object(), command=AsyncMock())
        visit = native_guest_inventory.Visit(SESSION, EPOCH, AREA, OWNER, PAWN)
        state = combat.HostCombat()
        next_op = "4" * 32
        receipt = {"map": AREA, "pawn": PAWN, "character": OWNER, "status": "applied"}
        with (
            patch.object(native_guest_inventory.HostSnapshots, "visit", return_value=visit),
            patch.object(combat.native_inventory, "retain_guest_save", new_callable=AsyncMock, return_value=True),
            patch.object(combat, "command_with_receipt", new_callable=AsyncMock, side_effect=(
                {**receipt, "effect": "-"}, {**receipt, "effect": "defeated"},
                {**receipt, "effect": "hit"}, {**receipt, "effect": "-"}, {**receipt, "effect": "damaged"},
                {**receipt, "effect": "damaged"},
            )) as dispatch,
        ):
            shot = f"{SESSION}@{EPOCH}@1@{SHOT}"
            shot_result = await state.apply(host, bridge, "peer", OWNER, OP, shot, combat.SHOT)
            self.assertEqual(await state.apply(host, bridge, "peer", OWNER, OP, shot, combat.SHOT), shot_result)
            contact = f"{SESSION}@{EPOCH}@2@{DEFEAT_CONTACT}"
            result = await state.apply(host, bridge, "peer", OWNER, next_op, contact, combat.CONTACT)
            self.assertEqual(await state.apply(host, bridge, "peer", OWNER, next_op, contact, combat.CONTACT), result)
            self.assertEqual(result[combat.ContactInput.result_key]["effect"], "defeated")
            self.assertEqual(result[combat.ContactInput.result_key]["contact"], DEFEAT_CONTACT)
            self.assertEqual(dispatch.await_args.args[1][-2], DEFEAT_CONTACT)
            with self.assertRaisesRegex(combat.party.RuleError, "sequence_conflict"):
                await state.apply(host, bridge, "peer", OWNER, next_op, contact.replace("Spine1", "Head"), combat.CONTACT)
            self.assertEqual(dispatch.await_count, 2)
            melee = f"{SESSION}@{EPOCH}@2@{MELEE_CONTACT}"
            strike = await state.apply(host, bridge, "peer", OWNER, "5" * 32, melee, combat.MELEE)
            self.assertEqual(strike[combat.MeleeContactInput.result_key]["effect"], "hit")
            self.assertEqual(await state.apply(host, bridge, "peer", OWNER, "5" * 32, melee, combat.MELEE), strike)
            with self.assertRaisesRegex(combat.party.RuleError, "sequence_conflict"):
                await state.apply(host, bridge, "peer", OWNER, "5" * 32, melee.replace("spine_02", "head"), combat.MELEE)
            self.assertEqual(dispatch.await_count, 3)
            dig = f"{SESSION}@{EPOCH}@1@{DIG_CONTACT}"
            dig_op = "6" * 32
            hole = await state.apply(host, bridge, "peer", OWNER, dig_op, dig, combat.DIG)
            self.assertEqual(hole[combat.DigInput.result_key]["contact"], DIG_CONTACT)
            self.assertEqual(await state.apply(host, bridge, "peer", OWNER, dig_op, dig, combat.DIG), hole)
            self.assertEqual(dispatch.await_count, 4)
            host.party["players"][OWNER]["downed"] = True
            with self.assertRaisesRegex(combat.party.RuleError, "player_unavailable"):
                await state.apply(host, bridge, "peer", OWNER, "7" * 32, dig.replace("@1@", "@2@"), combat.DIG)
            with self.assertRaisesRegex(combat.party.RuleError, "sequence_conflict"):
                await state.apply(host, bridge, "peer", OWNER, OP, contact, combat.CONTACT)
            with self.assertRaisesRegex(combat.party.RuleError, "sequence_conflict"):
                foreign = contact.replace("Tut_Dock_P", "CrossRoads_P")
                await state.apply(host, bridge, "peer", OWNER, next_op, foreign, combat.CONTACT)
            player_hit = f"{SESSION}@{EPOCH}@3@{PLAYER_CONTACT}"
            result = await state.apply(host, bridge, "peer", OWNER, "8" * 32, player_hit, combat.CONTACT)
            self.assertEqual(result[combat.ContactInput.result_key]["effect"], "damaged")
            self.assertEqual(dispatch.await_args.args[1][-2], PLAYER_CONTACT)
            spawned_hit = f"{SESSION}@{EPOCH}@4@{SPAWNED_CONTACT}"
            result = await state.apply(host, bridge, "peer", OWNER, "9" * 32, spawned_hit, combat.CONTACT)
            self.assertEqual(result[combat.ContactInput.result_key]["effect"], "damaged")
            self.assertEqual(dispatch.await_args.args[1],
                             (combat.CONTACT, PAWN, OWNER, EPOCH, "4", SPAWNED_CONTACT, "op:" + "9" * 32))
            self.assertEqual(await state.apply(host, bridge, "peer", OWNER, "9" * 32, spawned_hit, combat.CONTACT),
                             result)
            self.assertEqual(dispatch.await_count, 6)
            for invocation in dispatch.await_args_list:
                self.assertEqual(invocation.args[2], recovery(invocation.args[1]))
        self.assertFalse(host.stopping)

    async def test_delayed_contact_reads_the_exact_receipt_without_repeating_the_mutation(self):
        host = SimpleNamespace(last_seen=time.monotonic(), resident_native_host=True, control=Mock(),
                               party={"players": {OWNER: {"downed": False}}, "pending_spawns": {}, "wipe": None},
                               guest_lease_ids=lambda: {OWNER: "lease"})
        visit = native_guest_inventory.Visit(SESSION, EPOCH, AREA, OWNER, PAWN)
        state = combat.HostCombat()
        report = f"{SESSION}@{EPOCH}@2@{CONTACT}"
        ammo = combat.native_guest_weapon.guest_weapon_profiles.NINE_MM_BALL.item_path
        reload = f"{GUID}|{ammo}|7|8|9|8|{'1' * 32},9,8"
        accepted = {"map": AREA, "pawn": PAWN, "character": OWNER, "status": "applied"}
        calls = []

        async def command(action, *arguments, **options):
            calls.append((action, arguments, options))
            if action == combat.CONTACT:
                raise LocalCommandReplyUnavailable("the impact applied but its reply was lost")
            if action == combat.CONTACT + combat.RECOVER_SUFFIX:
                if len([entry for entry in calls if entry[0] == action]) <= 2:
                    raise TimeoutError
                return {**accepted, "effect": "damaged"}
            return {**accepted, "effect": "hit"}

        bridge = SimpleNamespace(local_bridge=object(), command=command)
        with (patch.object(native_guest_inventory.HostSnapshots, "visit", return_value=visit),
              patch.object(combat.native_inventory, "retain_guest_save", new=AsyncMock(return_value=True))):
            with self.assertRaisesRegex(combat.party.RuleError, combat._REPLY_UNAVAILABLE):
                await state.apply(host, bridge, "peer", OWNER, OP, report, combat.CONTACT)
            self.assertEqual([options["timeout"] for _, _, options in calls], [.75, .125, .125])
            with self.assertRaisesRegex(combat.party.RuleError, "sequence_conflict"):
                await state.apply(host, bridge, "peer", OWNER, "5" * 32, report, combat.CONTACT)
            await state.apply(host, bridge, "peer", OWNER, "4" * 32,
                              f"{SESSION}@{EPOCH}@3@{MELEE_CONTACT}", combat.MELEE)
            receipt = await state.apply(host, bridge, "peer", OWNER, OP, report, combat.CONTACT)
            self.assertEqual(receipt[combat.ContactInput.result_key]["effect"], "damaged")
            self.assertEqual(await state.apply(host, bridge, "peer", OWNER, OP, report, combat.CONTACT), receipt)
            await state.apply(host, bridge, "peer", OWNER, "7" * 32,
                              f"{SESSION}@{EPOCH}@3@{reload}", combat.RELOAD)
            await state.apply(host, bridge, "peer", OWNER, "8" * 32,
                              f"{SESSION}@{EPOCH}@4@{SHOT}", combat.SHOT)
        read = combat.CONTACT + combat.RECOVER_SUFFIX
        self.assertEqual([action for action, _, _ in calls],
                         [combat.CONTACT, read, read, combat.MELEE, read, combat.RELOAD, combat.SHOT])
        for action, arguments, options in calls:
            if action == read:
                self.assertEqual((arguments, options["command_id"]), (calls[0][1], calls[0][2]["command_id"]))

    async def test_recovered_room_wait_retries_the_same_contact_at_the_network_tick(self):
        save = OWNER.replace("-", "")
        scope = SESSION, EPOCH, save, AREA, PAWN
        impact = combat.ContactInput(scope, 3, PELLETS)
        visit = native_guest_inventory.Visit(SESSION, EPOCH, AREA, OWNER, PAWN)
        host = SimpleNamespace(last_seen=time.monotonic(), resident_native_host=True, control=Mock(),
                               party={"players": {OWNER: {"downed": False}}, "pending_spawns": {}, "wipe": None},
                               guest_lease_ids=lambda: {OWNER: "lease"})
        state = combat.HostCombat()
        receipt = {"map": AREA, "pawn": PAWN, "character": OWNER, "status": "applied", "effect": "pellets:dk"}
        bridge = SimpleNamespace(local_bridge=object(), command=AsyncMock(side_effect=[
            LocalCommandReplyUnavailable("the pending room reply was lost"),
            {"status": "native_weapon_contact_room_pending"}, receipt,
        ]))

        async def deliver(action, operation, target):
            return await state.apply(host, bridge, "peer", OWNER, operation, target, action)

        client = SimpleNamespace(last_game={"native_resident_guest_status": True, "save_scope": save},
                                 stock_interaction_scope=lambda: (SESSION, EPOCH, AREA, PAWN),
                                 invite={"character_id": OWNER}, control=Mock(), gameplay_action=deliver,
                                 bridge=SimpleNamespace(input_namespace=UUID(OWNER)))
        relay = layout.GuestPersonalActions()
        with (patch.object(native_guest_inventory.HostSnapshots, "visit", return_value=visit),
              patch.object(combat.native_inventory, "retain_guest_save", new=AsyncMock(return_value=True))):
            self.assertEqual(await relay._send(client, impact), layout._ROOM_CONTACT_RETRY_DELAY)
            self.assertFalse(await relay._send(client, impact))
            self.assertFalse(await relay._send(client, impact))
        apply, read, resumed = bridge.command.await_args_list
        self.assertEqual(read.args, recovery(apply.args))
        self.assertEqual((read.kwargs["command_id"], resumed.args), (apply.kwargs["command_id"], apply.args))

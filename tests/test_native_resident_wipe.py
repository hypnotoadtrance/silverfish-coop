import unittest
from unittest.mock import AsyncMock, Mock, call
from types import SimpleNamespace

from tools.silverfish import native_resident_party as recovery
from tools.silverfish import native_resident_wipe as wipe
from tools.silverfish import native_dream, native_mindcore_carry, party
from tools.silverfish.travel import EXCHANGE, OBSERVATORY
from tools.silverfish.service import Host

from tests.test_native_resident_party import (
    AREA, BRIDGE, EPOCH, FAR, FAR_PAWN, HOST_PAWN, HOST_VISIT, LOCAL_GUEST_PAWN, NEAR, NEAR_PAWN,
    OPERATION, SAVE, SESSION,
    PartyHost,
)


IDENTIFIER = "9" * 32
DESTINATION = "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P"
DESTINATION_VISIT = "8" * 32
HOST_ITEM, GUEST_ITEM, LOCKED = "A" * 32, "B" * 32, "C" * 32
ANCHOR = ["rest", f"SavePoint_BP_C {AREA}.Observitory_P:PersistentLevel.SavePoint_BP_C_3",
          "arrow", "SavePoint_BP_C_3-Bed", "1", "2", "3", "0", "90", "0", "1", "0", "0", "1"]
POSITIONS = {"host": (HOST_PAWN, ["1", "2", "3", "100"]), NEAR: (NEAR_PAWN, ["116", "2", "3", "100"])}


class WipeIdentityTests(unittest.TestCase):
    @staticmethod
    def captured(guid, slot=1, item="/Game/Weapons/Rifle", quantity=1, policy="selectable"):
        request = ("probe", wipe.GUEST, "", "", "", "", "", IDENTIFIER, "capture")
        raw = (f"{wipe.REPLY}\t1\tprobe\t{wipe.GUEST}\t{IDENTIFIER}\tcapture\tcaptured\t-\n"
               f"{guid}\t{policy}\tequipment\t{slot}\t{item}\t{quantity}\n{LOCKED}\tselectable\n")
        return wipe.parse_reply(raw, request)

    def test_backpack_aliases_follow_unique_frozen_payloads_only(self):
        def capture(*items):
            request = ("probe", wipe.GUEST, "", "", "", "", "", IDENTIFIER, "capture")
            raw = f"{wipe.REPLY}\t1\tprobe\t{wipe.GUEST}\t{IDENTIFIER}\tcapture\tcaptured\t-\n"
            for guid, payload in items:
                raw += f"{guid}\tselectable\tbackpack\t{payload}\t/Game/Items/Ammo\t44\n"
            return wipe.parse_reply(raw, request)
        key = "1" * 16
        guest = capture((GUEST_ITEM, key))
        host = capture((HOST_ITEM, key))
        self.assertEqual(guest.aliases(host.slots), {GUEST_ITEM: HOST_ITEM})
        self.assertFalse(guest.aliases(capture((HOST_ITEM, "2" * 16)).slots))
        repeated = capture((HOST_ITEM, key), (LOCKED, key))
        self.assertFalse(guest.aliases(repeated.slots))
        self.assertFalse(repeated.aliases(guest.slots))

    def test_translate_only_matching_frozen_equipment(self):
        local = self.captured(GUEST_ITEM)
        remote = self.captured(HOST_ITEM)
        self.assertEqual(local.aliases(remote.slots), {GUEST_ITEM: HOST_ITEM})
        self.assertEqual(local.aliases(local.slots), {})
        self.assertEqual(local, {GUEST_ITEM: "selectable", LOCKED: "selectable"})
        for change in (dict(slot=2), dict(item="/Game/Weapons/Pipe"), dict(quantity=2), dict(policy="excluded")):
            self.assertEqual(local.aliases(self.captured(HOST_ITEM, **change).slots), {})
        with self.assertRaises(RuntimeError):
            local.aliases({next(iter(remote.slots)): LOCKED})


class WipeDraftTests(unittest.TestCase):
    def setUp(self):
        self.draft = wipe.Draft(IDENTIFIER, (AREA, SAVE, HOST_VISIT), EPOCH,
                                {"host": wipe.Binding(HOST_PAWN, "1"), NEAR: wipe.Binding(NEAR_PAWN, "2")},
                                wipe.Rules(2, False, False))
        self.draft.capture("host", {HOST_ITEM: "selectable", LOCKED: "locked"})
        self.draft.capture(NEAR, {GUEST_ITEM: "selectable"})

    def test_rejects_cross_owner_forced_and_changed_choices(self):
        self.assertRaisesRegex(party.RuleError, "selection_refused",
                               self.draft.confirm, NEAR, OPERATION, [HOST_ITEM])
        self.assertRaisesRegex(party.RuleError, "selection_refused",
                               self.draft.confirm, "host", OPERATION, [LOCKED])
        self.assertTrue(self.draft.confirm(NEAR, OPERATION, [GUEST_ITEM]))
        self.assertFalse(self.draft.confirm(NEAR, SESSION, [GUEST_ITEM]))
        self.assertRaisesRegex(party.RuleError, "selection_already_confirmed",
                               self.draft.confirm, NEAR, SESSION, ())
        self.assertEqual(self.draft.view("host")["confirmed"], None)
        self.assertEqual(self.draft.view(NEAR)["confirmed"], [GUEST_ITEM])
        self.assertRaisesRegex(party.RuleError, "prepare_unconfirmed",
                               self.draft.prepare, "host", (HOST_ITEM,))
        self.assertFalse(self.draft.can_commit)

        self.draft.confirm("host", SESSION, [HOST_ITEM])
        self.draft.prepare("host", (HOST_ITEM,))
        self.assertFalse(self.draft.can_commit)
        self.draft.prepare(NEAR, (GUEST_ITEM,))
        self.assertTrue(self.draft.can_commit)

    def test_live_progress_tracks_actual_confirmations_without_item_details(self):
        host = wipe.HostWipe()
        self.assertIsNone(host.progress())
        host.draft = self.draft
        self.draft.confirm("host", OPERATION, (HOST_ITEM,))
        progress = host.progress()
        self.assertTrue(progress["host_confirmed"])
        self.assertEqual((progress["confirmed"], progress["seats"]), (1, 2))
        self.draft.confirm(NEAR, SESSION, (GUEST_ITEM,))
        host.last_error = "native_wipe_partition_mismatch"
        self.assertEqual(host.progress()["confirmed"], 2)
        self.assertEqual(host.progress()["last_error"], host.last_error)
        for sensitive in (HOST_ITEM, GUEST_ITEM, NEAR):
            self.assertNotIn(sensitive, str(host.progress()))
        host.reset()
        self.assertIsNone(host.progress())
        self.assertIsNone(host.last_error)

    def test_final_guest_preparation_changes_the_departure_notice(self):
        host = wipe.HostWipe()
        host.draft = self.draft
        self.draft.confirm("host", OPERATION, (HOST_ITEM,))
        self.draft.confirm(NEAR, SESSION, (GUEST_ITEM,))
        self.draft.record_partition("host", wipe.PreparedPartition((HOST_ITEM, LOCKED), (), (), None))
        self.draft.record_partition(NEAR, wipe.PreparedPartition((GUEST_ITEM,), (), (), None))
        self.draft.prepare("host", (HOST_ITEM,))
        before = host.signature()
        self.assertFalse(self.draft.can_commit)
        self.draft.prepare(NEAR, (GUEST_ITEM,))
        self.assertTrue(self.draft.can_commit)
        self.assertNotEqual(host.signature(), before)

    def test_bag_keeps_verified_source_generation_between_checkpoints(self):
        draft = self.draft
        draft.rules = wipe.Rules(2, True, False)
        draft.confirm("host", OPERATION, ())
        draft.confirm(NEAR, OPERATION, (GUEST_ITEM,))
        identifier = draft.bag_id("host")
        plan = wipe.PreparedPartition((LOCKED,), (HOST_ITEM,), (), (identifier, (1, 2, 3)))
        draft.record_partition("host", plan)
        draft.record_partition(NEAR, wipe.PreparedPartition((GUEST_ITEM,), (), ()))
        source, destination = {}, {}
        draft.publish_bags(source)
        escrow = source["native_backpacks"][identifier]["escrow"]
        self.assertEqual(escrow, {"slot": f"SFCoop_{identifier}", "map": AREA, "pending": True})
        frame = {"slot": escrow["slot"], "map": AREA, "sha256": "a" * 64, "size": 100}
        source["native_backpacks"][identifier]["escrow"] = frame
        draft.publish_bags(destination)
        self.assertEqual(destination["native_backpacks"][identifier]["escrow"], frame)
        self.assertEqual(destination["native_backpacks"][identifier]["owner_id"], "host")
        self.assertEqual(destination["native_backpacks"][identifier]["count"], 1)
        with self.assertRaisesRegex(party.RuleError, "partition_mismatch"):
            draft.record_partition("host", wipe.PreparedPartition((LOCKED,), (), (HOST_ITEM,)))

    def test_preserve_layout_still_requires_each_continue(self):
        self.draft.rules = wipe.Rules(None, False, False)
        self.assertRaisesRegex(party.RuleError, "selection_refused",
                               self.draft.confirm, "host", OPERATION, [HOST_ITEM])
        self.draft.confirm("host", OPERATION, ())
        self.assertFalse(self.draft.confirmed)
        self.draft.confirm(NEAR, OPERATION, ())
        self.assertTrue(self.draft.confirmed)
        self.assertFalse(self.draft.can_commit)


class HostWipeTests(unittest.IsolatedAsyncioTestCase):
    def test_dream_wipe_keeps_recoverable_source_until_the_stock_rest_arrival(self):
        pending = native_dream.begin(party.new_party(), HOST_ITEM, 1, "", OBSERVATORY, "")
        pool = native_dream.arrived(native_dream.effects_applied(pending), 300)
        party.add_player(pool, "host")
        worker = wipe.HostWipe()
        worker.draft = SimpleNamespace(visit=(EXCHANGE,), publish_bags=Mock())
        travel = SimpleNamespace(route=SimpleNamespace(destination=OBSERVATORY), vitals={"host": 100})
        host = SimpleNamespace(party=pool, last_game={"map": EXCHANGE})
        self.assertEqual(native_dream.visit(worker.checkpoint_party(host, travel)), native_dream.visit(pool))
        host.last_game["map"] = OBSERVATORY
        arrived = worker.checkpoint_party(host, travel)
        self.assertIsNone(native_dream.visit(arrived))
        self.assertEqual(arrived["last_stardust_visit"]["return_map"], OBSERVATORY)

    def test_cross_map_arrival_verifies_the_single_stock_retention_debit(self):
        worker = wipe.HostWipe()
        worker.draft = SimpleNamespace(identifier=IDENTIFIER)
        for keeps, extra, expected in ((2, True, "1"), (0, True, "0"), (2, False, "2")):
            with self.subTest(keeps=keeps, extraction=extra):
                rules = wipe.Rules(keeps if extra else None, False, True)
                route = wipe.TravelRoute(DESTINATION, ANCHOR[3], False, extra, keeps, rules)
                travel = wipe.WipeTravel(route, DESTINATION_VISIT)
                anchor = [*ANCHOR[:10], str(int(extra)), "0", "1", str(keeps)]
                observed = {"map": DESTINATION, wipe.STOCK_ARRIVAL: {
                    "id": IDENTIFIER, "map": DESTINATION, "anchor": anchor,
                }}
                if expected != str(keeps):
                    with self.assertRaisesRegex(RuntimeError, "saved stock rest arrival"):
                        worker.confirm_arrival(observed, travel)
                anchor[-1] = expected
                worker.confirm_arrival(observed, travel)
                self.assertEqual(travel.anchor, anchor)
                self.assertEqual(route.slots, keeps)

    async def test_resident_host_advances_wipe_after_requests_before_publication(self):
        for capable, has_draft, unsafe, advances in (
            (True, False, False, True),
            (False, True, False, True),
            (False, False, False, False),
            (True, True, True, False),
        ):
            with self.subTest(capable=capable, has_draft=has_draft, unsafe=unsafe):
                game = {"map": AREA, "state": "hosting"}
                if capable:
                    game[wipe.CAPABILITY] = True
                worker = SimpleNamespace(draft=object() if has_draft else None, advance=AsyncMock())
                host = SimpleNamespace(
                    stopping=False, last_game=game, native_checkpoint_unsafe=unsafe, transitioning=False,
                    wire_board_enabled=False, native_loot_input=False, observe=AsyncMock(), stock_doors=SimpleNamespace(settle=Mock()),
                    pending_shop_trade=None, pending_board_contract=None, resident_barter=SimpleNamespace(pending=None),
                    mindcore_carry=Mock(spec_set=native_mindcore_carry.Authority),
                    sync_native_health_limits=Mock(), project_guest_sprints=AsyncMock(), remember_resident_guest_states=Mock(),
                    guest_inventory_snapshots=SimpleNamespace(transfers={}), resident_party=SimpleNamespace(visit=None),
                    resident_quest_rewards=SimpleNamespace(settle=AsyncMock(), active={}), resident_wipe=worker,
                    resident_sealed_packages=SimpleNamespace(pending=None, poll_host=AsyncMock()),
                    resident_package_handoff=SimpleNamespace(pending=None, poll=AsyncMock()),
                    resident_placed_pickups=SimpleNamespace(checkpoint_pending=False), service_resident_placed_pickups=AsyncMock(),
                    party={"players": {}}, native_recipients=dict, native_health_readback=None,
                    store=SimpleNamespace(character_names=Mock(return_value={})),
                    resident_drops=SimpleNamespace(pending={}), service_resident_transport=AsyncMock(),
                    _resident_transport_owns_checkpoint=Mock(return_value=False),
                    service_native_rest_requests=AsyncMock(), service_authored_zone_requests=AsyncMock(),
                    native_requests=Mock(empty=Mock(return_value=not unsafe)),
                    service_guest_native_batch=AsyncMock(), service_requests=AsyncMock(),
                    control=SimpleNamespace(generation=SESSION), zone_epoch=EPOCH,
                    pickup_audio=Mock(), voice_audio=Mock(), resident_audio=Mock(),
                    avatar_looks=Mock(), resident_avatar_view=SimpleNamespace(sync=AsyncMock()),
                    publish_host_status=Mock(), native_request_ready=object(),
                )

                async def finish_tick(*_args, **_kwargs):
                    host.stopping = True

                bridge = SimpleNamespace(
                    process=SimpleNamespace(poll=Mock(return_value=None)), stock_door_confirmations=Mock(return_value=[]),
                    wait_for_interaction=AsyncMock(side_effect=finish_tick),
                )
                transport = object()
                order = Mock()
                order.attach_mock(host.service_requests, "requests")
                order.attach_mock(worker.advance, "advance")
                order.attach_mock(host.publish_host_status, "publish")

                await Host.run_resident_host(host, bridge, transport)

                if unsafe:
                    host.service_resident_transport.assert_not_awaited()
                    host.service_authored_zone_requests.assert_not_awaited()
                    bridge.wait_for_interaction.assert_awaited_once_with(.25)
                else:
                    host.service_resident_transport.assert_awaited_once_with(bridge, transport)
                    host.service_authored_zone_requests.assert_awaited_once_with(bridge, transport)
                    bridge.wait_for_interaction.assert_awaited_once_with(
                        .25, wake_event=host.native_request_ready, wake_if=None)
                expected = [call.requests(bridge, transport)]
                if advances:
                    expected.append(call.advance(host, bridge, transport))
                    worker.advance.assert_awaited_once_with(host, bridge, transport)
                else:
                    worker.advance.assert_not_awaited()
                expected.append(call.publish(transport, bridge))
                self.assertEqual(order.mock_calls, expected)

    async def test_guest_retries_the_same_continue_after_a_temporary_host_refusal(self):
        client = SimpleNamespace(bridge=SimpleNamespace(input_namespace=BRIDGE))
        client.bridge.command = AsyncMock(side_effect=[("7", (GUEST_ITEM,)), ("7", (GUEST_ITEM,)), True])
        client.gameplay_action = AsyncMock(side_effect=[ValueError("native_wipe_scope_unavailable"),
                                                        {"wipe_id": IDENTIFIER, "action": wipe.CHOOSE}])
        worker = wipe.GuestWipe()
        key = ("a" * 32, EPOCH, AREA, NEAR_PAWN, SAVE, IDENTIFIER)
        with self.assertRaisesRegex(ValueError, "native_wipe_scope_unavailable"):
            await worker._poll(client, key)
        self.assertTrue(worker.ack_pending)
        self.assertEqual(client.bridge.command.await_count, 1)
        await worker._poll(client, key)
        self.assertFalse(worker.ack_pending)
        first, second = client.gameplay_action.await_args_list
        self.assertEqual(first, second)
        self.assertEqual(client.bridge.command.await_args.args[-2:], ("ack", "7|1"))

    async def test_guest_continue_keeps_party_downed_until_both_prepare(self):
        host = PartyHost()
        host.recipients = {NEAR: host.recipients[NEAR]}
        host.resident_party = recovery.HostRecovery()
        visit = (AREA, SAVE, HOST_VISIT)
        host.resident_party.visit = visit
        host.resident_party.casualties = {"host": recovery.Casualty(HOST_PAWN, "1", "downed"),
                                          NEAR: recovery.Casualty(NEAR_PAWN, "2", "downed")}
        for owner in host.roles().values():
            host.party["players"][owner].update(downed=True, health=0)
        host.party["wipe"] = {"id": IDENTIFIER, "roster": list(host.roles().values())}
        worker = wipe.HostWipe()
        selected = None

        async def command(action, area, scope, serial, owner, pawn, identifier, verb, argument, **kwargs):
            self.assertEqual((action, area, scope, serial, identifier), (wipe.HOST, *visit, IDENTIFIER))
            if verb == "inspect":
                return wipe.Rules(1, False, False)
            if verb == "capture":
                return {(HOST_ITEM if owner == "host" else GUEST_ITEM): "selectable"}
            if verb == "poll":
                return selected
            if verb == "prepare":
                return wipe.PreparedPartition((HOST_ITEM if owner == "host" else GUEST_ITEM,), (), ())
            if verb == "recover":
                return ANCHOR, POSITIONS
            return True

        bridge = SimpleNamespace(input_namespace=BRIDGE, command=AsyncMock(side_effect=command))

        async def step(count=1):
            for _ in range(count):
                worker.retry_at = 0
                await worker.advance(host, bridge)

        def verbs():
            return [entry.args[-2] for entry in bridge.command.await_args_list]

        await step(3)
        choose = f"{EPOCH}@{IDENTIFIER}@{GUEST_ITEM}"
        worker.action(host, NEAR, wipe.CHOOSE, OPERATION, choose)
        await step(4)
        self.assertNotIn("recover", verbs())
        self.assertEqual(worker.view(host, NEAR)["awaiting"], 1)
        self.assertTrue(host.party["players"]["host"]["downed"])
        selected = ("7", (HOST_ITEM,))
        await step(3)
        self.assertNotIn("recover", verbs())
        self.assertTrue(host.party["players"][NEAR]["downed"])
        worker.action(host, NEAR, wipe.PREPARED, OPERATION, choose)
        await step()
        self.assertEqual(verbs().count("recover"), 1)
        self.assertFalse(host.party["players"]["host"]["downed"])
        self.assertEqual(worker.view(host, NEAR)["recovery"], [ANCHOR, POSITIONS[NEAR][1]])
        self.assertIsNotNone(host.party["wipe"])

        worker.action(host, NEAR, wipe.ARRIVED, OPERATION, f"{EPOCH}@{IDENTIFIER}@-")
        for wound in host.resident_party.casualties.values():
            wound.applied = "standing"
        await step()
        self.assertIsNone(host.party["wipe"])
        self.assertEqual(verbs().count("close"), 1)

    async def test_replacement_pawn_can_continue_the_same_unprepared_wipe(self):
        visit = (AREA, SAVE, HOST_VISIT)
        for same_inventory in (True, False):
            with self.subTest(same_inventory=same_inventory):
                host = PartyHost()
                host.roles = Mock(return_value={"host": "host", "guest": NEAR})
                host.recipients[NEAR]["connected"] = False
                host.resident_party = recovery.HostRecovery()
                host.resident_party.visit = visit
                host.resident_party.casualties = {"host": recovery.Casualty(HOST_PAWN, "1", "downed"),
                                                  NEAR: recovery.Casualty(NEAR_PAWN, "2", "downed")}
                for owner in ("host", NEAR):
                    host.party["players"][owner].update(downed=True, health=0)
                host.party["wipe"] = {"id": IDENTIFIER, "roster": ["host", NEAR]}
                worker = wipe.HostWipe()
                draft = worker.draft = wipe.Draft(
                    IDENTIFIER, visit, EPOCH, {"host": wipe.Binding(HOST_PAWN, "1"), NEAR: wipe.Binding(NEAR_PAWN, "2")},
                    wipe.Rules(1, False, False))
                draft.capture("host", {HOST_ITEM: "selectable"})
                draft.capture(NEAR, {GUEST_ITEM: "selectable"})
                worker.shown = True
                draft.confirm(NEAR, OPERATION, (GUEST_ITEM,))
                current_item = GUEST_ITEM if same_inventory else LOCKED
                bridge = SimpleNamespace(input_namespace=BRIDGE, command=AsyncMock(
                    side_effect=[("7", (HOST_ITEM,)), True, "12", {current_item: "selectable"}]))

                await worker.advance(host, bridge)
                self.assertEqual(draft.choices["host"][1], (HOST_ITEM,))
                self.assertFalse(draft.planning)
                self.assertTrue(host.party["players"][NEAR]["downed"])
                self.assertTrue(worker.accepts_replacement(NEAR))

                host.recipients[NEAR].update(connected=True, pawn=LOCAL_GUEST_PAWN)
                choose = f"{EPOCH}@{IDENTIFIER}@{current_item}"
                with self.assertRaisesRegex(party.RuleError, "native_wipe_scope_unavailable"):
                    worker.action(host, NEAR, wipe.CHOOSE, OPERATION, choose)
                worker.retry_at = 0
                await worker.advance(host, bridge)
                self.assertIs(worker.draft, draft)
                self.assertEqual(draft.members[NEAR], wipe.Binding(LOCAL_GUEST_PAWN, "12"))
                self.assertEqual(draft.manifests[NEAR], {current_item: "selectable"})
                self.assertEqual(bridge.command.await_args_list[-2:], [
                    call(wipe.HOST, *visit, NEAR, LOCAL_GUEST_PAWN, IDENTIFIER, verb, "-", timeout=1.5,
                         update_status=False) for verb in ("rebind", "capture")
                ])
                self.assertEqual(draft.confirmed, same_inventory)
                self.assertEqual(worker.view(host, NEAR)["confirmed"], [GUEST_ITEM] if same_inventory else None)
                worker.action(host, NEAR, wipe.CHOOSE, OPERATION, choose)
                self.assertTrue(draft.confirmed)
                self.assertFalse(draft.can_commit)
                self.assertEqual(draft.choices["host"][1], (HOST_ITEM,))
                draft.planning = True
                self.assertTrue(worker.accepts_replacement(NEAR))
                draft.committing = True
                self.assertFalse(worker.accepts_replacement(NEAR))

    def test_replacement_rebuilds_only_the_returning_guests_uncommitted_partition(self):
        visit = (AREA, SAVE, HOST_VISIT)
        worker = wipe.HostWipe()
        draft = worker.draft = wipe.Draft(
            IDENTIFIER, visit, EPOCH, {"host": wipe.Binding(HOST_PAWN, "1"), NEAR: wipe.Binding(NEAR_PAWN, "2")},
            wipe.Rules(1, True, False))
        guest_inventory = {GUEST_ITEM: "selectable", LOCKED: "selectable"}
        draft.capture("host", {HOST_ITEM: "selectable"})
        draft.capture(NEAR, guest_inventory)
        draft.confirm("host", OPERATION, (HOST_ITEM,))
        draft.confirm(NEAR, OPERATION, (GUEST_ITEM,))
        host_plan = wipe.PreparedPartition((HOST_ITEM,), (), ())
        identifier = draft.bag_id(NEAR)
        guest_plan = wipe.PreparedPartition((GUEST_ITEM,), (LOCKED,), (), (identifier, (1., 2., 3.)))
        draft.planning = True
        draft.record_partition("host", host_plan)
        draft.record_partition(NEAR, guest_plan)
        draft.prepare("host", (HOST_ITEM,))
        draft.prepare(NEAR, (GUEST_ITEM,))
        self.assertTrue(draft.can_commit)
        self.assertTrue(worker.accepts_replacement(NEAR))

        draft.discard_partition(NEAR)
        draft.rebind(NEAR, wipe.Binding(LOCAL_GUEST_PAWN, "12"), guest_inventory)
        self.assertEqual(draft.plans, {"host": host_plan})
        self.assertEqual(draft.prepared, {"host"})
        self.assertEqual(draft.bags, {})
        self.assertEqual(draft.choices[NEAR], (OPERATION, (GUEST_ITEM,)))
        self.assertFalse(draft.can_commit)
        draft.record_partition(NEAR, guest_plan)
        draft.prepare(NEAR, (GUEST_ITEM,))
        self.assertTrue(draft.can_commit)
        self.assertEqual(tuple(draft.bags), (identifier,))
        draft.committing = True
        self.assertFalse(worker.accepts_replacement(NEAR))
        with self.assertRaisesRegex(party.RuleError, "native_wipe_roster_locked"):
            draft.rebind(NEAR, wipe.Binding(NEAR_PAWN, "13"), guest_inventory)

    async def test_settled_same_map_wipe_waits_only_for_guests_with_an_active_lease(self):
        for acknowledged in (False, True):
            with self.subTest(acknowledged=acknowledged):
                host = PartyHost()
                host.roles = Mock(return_value={"host": "host", "guest1": NEAR, "guest2": FAR})
                host.recipients.pop(NEAR)
                visit = (AREA, SAVE, HOST_VISIT)
                host.resident_party = recovery.HostRecovery()
                host.resident_party.visit = visit
                host.resident_party.casualties = {
                    "host": recovery.Casualty(HOST_PAWN, "1", "standing"),
                    FAR: recovery.Casualty(FAR_PAWN, "3", "standing"),
                }
                host.party["wipe"] = {"id": IDENTIFIER, "roster": ["host", NEAR, FAR]}
                worker = wipe.HostWipe()
                worker.draft = wipe.Draft(IDENTIFIER, visit, EPOCH, {
                    "host": wipe.Binding(HOST_PAWN, "1"),
                    NEAR: wipe.Binding(NEAR_PAWN, "2"),
                    FAR: wipe.Binding(FAR_PAWN, "3"),
                }, wipe.Rules(1, False, False))
                worker.recovery = ANCHOR, {**POSITIONS, FAR: (FAR_PAWN, ["228", "2", "3", "100"])}
                worker.arrived.add(FAR)
                if acknowledged:
                    worker.arrived.add(NEAR)
                bridge = SimpleNamespace(command=AsyncMock())
                players = {owner: player.copy() for owner, player in host.party["players"].items()}

                await worker.advance(host, bridge)
                bridge.command.assert_not_awaited()
                self.assertIsNotNone(host.party["wipe"])

                host.roles.return_value = {"host": "host", "guest2": FAR}
                worker.arrived.remove(FAR)
                worker.retry_at = 0
                await worker.advance(host, bridge)
                bridge.command.assert_not_awaited()

                worker.arrived.add(FAR)
                worker.retry_at = 0
                await worker.advance(host, bridge)
                bridge.command.assert_awaited_once_with(
                    wipe.HOST, *visit, "host", HOST_PAWN, IDENTIFIER, "close", "-", timeout=1.5, update_status=False)
                self.assertIsNone(host.party["wipe"])
                self.assertIsNone(worker.draft)
                self.assertEqual(host.party["players"], players)

    async def test_settled_wipe_replaces_a_guest_only_with_the_rebound_save(self):
        host = PartyHost()
        host.recipients = {NEAR: {"connected": True, "pawn": LOCAL_GUEST_PAWN}}
        host.resident_party = recovery.HostRecovery()
        host.resident_party.casualties = {"host": recovery.Casualty(HOST_PAWN, "1", "standing"),
                                          NEAR: recovery.Casualty(NEAR_PAWN, "2", "standing")}
        host.party["wipe"] = {"id": IDENTIFIER, "roster": ["host", NEAR]}
        visit = (AREA, SAVE, HOST_VISIT)
        worker = wipe.HostWipe()
        worker.draft = wipe.Draft(IDENTIFIER, visit, EPOCH, {
            "host": wipe.Binding(HOST_PAWN, "1"), NEAR: wipe.Binding(NEAR_PAWN, "2"),
        }, wipe.Rules(1, True, False))
        worker.draft.committing = True
        worker.recovery = ANCHOR, POSITIONS
        bridge = SimpleNamespace(command=AsyncMock(return_value=True))
        self.assertTrue(worker.accepts_replacement(NEAR))
        with self.assertRaisesRegex(party.RuleError, "settled_save_unavailable"):
            await worker.place_returning_guest(host, bridge, NEAR, LOCAL_GUEST_PAWN, None)
        bridge.command.assert_not_awaited()
        host.last_game["native_guest_save_rebound"] = {NEAR: LOCAL_GUEST_PAWN}
        await worker.place_returning_guest(host, bridge, NEAR, LOCAL_GUEST_PAWN, None)
        await worker.place_returning_guest(host, bridge, NEAR, LOCAL_GUEST_PAWN, None)
        bridge.command.assert_awaited_once_with(wipe.HOST, *visit, NEAR, LOCAL_GUEST_PAWN, IDENTIFIER, "settled-place", "-",
                                               timeout=1.5, update_status=False)
        self.assertNotIn(NEAR, host.resident_party.casualties)
        self.assertEqual(worker.view(host, NEAR)["settled"], [LOCAL_GUEST_PAWN, ANCHOR, POSITIONS[NEAR][1]])
        await worker.advance(host, bridge)
        self.assertIsNotNone(host.party["wipe"])
        target = f"{EPOCH}@{IDENTIFIER}@-"
        with self.assertRaisesRegex(party.RuleError, "scope_unavailable"):
            worker.action(host, NEAR, wipe.ARRIVED, OPERATION, target)
        host.recipients[NEAR]["connected"] = False
        with self.assertRaisesRegex(party.RuleError, "scope_unavailable"):
            worker.action(host, NEAR, wipe.RESUMED, OPERATION, target)
        host.recipients[NEAR]["connected"] = True
        worker.action(host, NEAR, wipe.RESUMED, OPERATION, target)
        worker.retry_at = 0
        await worker.advance(host, bridge)
        self.assertIsNone(host.party["wipe"])
        self.assertEqual(bridge.command.await_args.args[-2:], ("close", "-"))

    async def test_selection_retires_an_expired_guest_and_preserves_the_other_choices(self):
        host = PartyHost()
        host.roles = Mock(return_value={"host": "host", "guest1": NEAR, "guest2": FAR})
        visit = (AREA, SAVE, HOST_VISIT)
        bindings = {
            "host": wipe.Binding(HOST_PAWN, "1"),
            NEAR: wipe.Binding(NEAR_PAWN, "2"),
            FAR: wipe.Binding(FAR_PAWN, "3"),
        }
        host.resident_party = recovery.HostRecovery()
        host.resident_party.visit = visit
        host.resident_party.casualties = {
            owner: recovery.Casualty(binding.pawn, binding.fatal, "downed") for owner, binding in bindings.items()
        }
        host.party["wipe"] = {"id": IDENTIFIER, "roster": list(bindings)}
        worker = wipe.HostWipe()
        worker.draft = draft = wipe.Draft(IDENTIFIER, visit, EPOCH, bindings, wipe.Rules(1, False, False))
        worker.shown = True
        for owner in bindings:
            draft.capture(owner, {HOST_ITEM: "selectable"} if owner == "host" else {})
        draft.confirm("host", OPERATION, (HOST_ITEM,))
        draft.confirm(FAR, SESSION, ())
        signature = worker.signature()
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[
            TimeoutError("lost retire reply"), True, wipe.PreparedPartition((HOST_ITEM,), (), ()),
        ]))
        host.recipients.pop(NEAR)

        await worker.advance(host, bridge)
        bridge.command.assert_not_awaited()
        self.assertEqual(worker.view(host, FAR)["awaiting"], 1)

        host.roles.return_value = {"host": "host", "guest2": FAR}
        worker.retry_at = 0
        await worker.advance(host, bridge)
        self.assertEqual(host.party["wipe"]["roster"], ["host", FAR])
        self.assertEqual(worker.signature(), signature)
        self.assertIsNone(worker.view(host, NEAR))
        with self.assertRaisesRegex(party.RuleError, "scope_unavailable"):
            worker.action(host, NEAR, wipe.CHOOSE, OPERATION, f"{EPOCH}@{IDENTIFIER}@-")

        worker.retry_at = 0
        await worker.advance(host, bridge)
        retire = call(wipe.HOST, *visit, "host", HOST_PAWN, IDENTIFIER, "retire", NEAR,
                      timeout=1.5, update_status=False)
        self.assertEqual(bridge.command.await_args_list[:2], [retire, retire])
        self.assertEqual(bridge.command.await_args_list[2].args[-2], "prepare")
        self.assertEqual(draft.choices, {"host": (OPERATION, (HOST_ITEM,)), FAR: (SESSION, ())})
        self.assertEqual(draft.manifests.keys(), {"host", FAR})
        self.assertEqual(worker.view(host, FAR)["awaiting"], 0)
        self.assertIsNone(worker.view(host, NEAR))
        self.assertNotEqual(worker.signature(), signature)

        # An issued source commit keeps its roster while its receipt is uncertain.
        worker.travel = wipe.WipeTravel(wipe.TravelRoute(DESTINATION, ANCHOR[3], False, True, 1, draft.rules),
                                      source_started=True)
        host.recipients.pop(FAR)
        host.roles.return_value = {"host": "host"}
        bridge.command.side_effect = TimeoutError("lost commit status reply")
        worker.retry_at = 0
        await worker.advance(host, bridge)
        self.assertEqual(host.party["wipe"]["roster"], ["host", FAR])
        self.assertEqual(bridge.command.await_count, 4)
        self.assertEqual(bridge.command.await_args.args[-2:], ("commit-status", "-"))

    async def test_expiry_discards_an_uncommitted_plan_or_recovers_the_original_receipt(self):
        for committed in (False, True):
            with self.subTest(committed=committed):
                host = PartyHost()
                host.roles = Mock(return_value={"host": "host"})
                host.recipients.clear()
                visit = (AREA, SAVE, HOST_VISIT)
                host.resident_party = recovery.HostRecovery()
                host.resident_party.visit = visit
                host.resident_party.casualties["host"] = recovery.Casualty(HOST_PAWN, "1", "downed")
                host.party["players"][NEAR].update(downed=True, health=0)
                host.party["wipe"] = {"id": IDENTIFIER, "roster": ["host", NEAR]}
                worker = wipe.HostWipe()
                worker.draft = draft = wipe.Draft(IDENTIFIER, visit, EPOCH, {
                    "host": wipe.Binding(HOST_PAWN, "1"), NEAR: wipe.Binding(NEAR_PAWN, "2"),
                }, wipe.Rules(1, True, False))
                worker.shown = True
                draft.planning = True
                draft.capture("host", {HOST_ITEM: "selectable"})
                draft.capture(NEAR, {GUEST_ITEM: "selectable"})
                draft.confirm("host", OPERATION, (HOST_ITEM,))
                draft.confirm(NEAR, SESSION, ())
                draft.record_partition("host", wipe.PreparedPartition((HOST_ITEM,), (), ()))
                bag = draft.bag_id(NEAR)
                draft.record_partition(NEAR, wipe.PreparedPartition((), (GUEST_ITEM,), (), (bag, (1, 2, 3))))
                draft.prepare("host", (HOST_ITEM,))
                draft.prepare(NEAR, ())
                placements = POSITIONS if committed else {"host": POSITIONS["host"]}
                replies = [(ANCHOR, placements)] if committed else [True, (ANCHOR, placements)]
                bridge = SimpleNamespace(command=AsyncMock(side_effect=replies))

                await worker.advance(host, bridge)

                verbs = [entry.args[-2] for entry in bridge.command.await_args_list]
                self.assertEqual(verbs, ["retire"] if committed else ["retire", "recover"])
                self.assertEqual(worker.recovery, (ANCHOR, placements))
                self.assertEqual(host.party["wipe"]["roster"], list(placements))
                self.assertEqual(draft.plans.keys(), placements.keys())
                self.assertEqual(draft.prepared, placements.keys())
                self.assertEqual(bag in host.party.get("native_backpacks", {}), committed)
                self.assertEqual(host.party["players"][NEAR]["downed"], not committed)

    async def test_expired_guest_without_a_captured_draft_does_not_block_host_selection(self):
        host = PartyHost()
        host.roles = Mock(return_value={"host": "host"})
        host.recipients.clear()
        host.resident_party = recovery.HostRecovery()
        host.resident_party.casualties["host"] = recovery.Casualty(HOST_PAWN, "1", "downed")
        host.party["wipe"] = {"id": IDENTIFIER, "roster": ["host", NEAR]}
        worker = wipe.HostWipe()
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[wipe.Rules(1, False, False), {}]))

        await worker.advance(host, bridge)
        self.assertEqual(worker.draft.members.keys(), {"host"})
        self.assertEqual(host.party["wipe"]["roster"], ["host"])
        self.assertEqual([entry.args[-2] for entry in bridge.command.await_args_list], ["inspect", "capture"])


    async def test_cross_map_waits_for_guest_source_settlement_before_travel(self):
        host = PartyHost()
        host.recipients = {NEAR: host.recipients[NEAR]}
        host.resident_party = recovery.HostRecovery()
        visit = (AREA, SAVE, HOST_VISIT)
        host.resident_party.visit = visit
        host.resident_party.casualties = {"host": recovery.Casualty(HOST_PAWN, "1", "downed"),
                                          NEAR: recovery.Casualty(NEAR_PAWN, "2", "downed")}
        for owner in host.roles().values():
            host.party["players"][owner].update(downed=True, health=0)
        host.party["wipe"] = {"id": IDENTIFIER, "roster": list(host.roles().values())}
        host.allowed_maps = {AREA, DESTINATION}
        host.travel_refusal = Mock(return_value=None)
        host.switch_zone = AsyncMock(return_value={"ok": True})
        worker = wipe.HostWipe()
        rules = wipe.Rules(1, False, False)
        route = wipe.TravelRoute(DESTINATION, "SavePoint_BP_C_1-CrossRoads_P-", False, True, 1, rules)
        worker.travel = wipe.WipeTravel(route, DESTINATION_VISIT)
        members = {"host": wipe.Binding(HOST_PAWN, "1"), NEAR: wipe.Binding(NEAR_PAWN, "2")}
        worker.draft = draft = wipe.Draft(IDENTIFIER, visit, EPOCH, members, rules)
        for owner, item in (("host", HOST_ITEM), (NEAR, GUEST_ITEM)):
            draft.capture(owner, {item: "selectable"})
        draft.confirm("host", SESSION, [HOST_ITEM])
        draft.confirm(NEAR, OPERATION, [GUEST_ITEM])
        draft.prepare("host", (HOST_ITEM,))
        draft.prepare(NEAR, (GUEST_ITEM,))
        worker.shown = True
        draft.record_partition("host", wipe.PreparedPartition((HOST_ITEM,), (), ()))
        draft.record_partition(NEAR, wipe.PreparedPartition((GUEST_ITEM,), (), ()))
        bridge = SimpleNamespace(command=AsyncMock(return_value={"host": 100, NEAR: 100}))
        transport = object()
        host.roles = Mock(return_value={"host": "host", "guest": NEAR})
        host.recipients[NEAR]["connected"] = False
        await worker.advance(host, bridge, transport)
        bridge.command.assert_not_awaited()
        self.assertNotIn("departure", worker.view(host, NEAR))
        self.assertTrue(worker.accepts_replacement(NEAR))
        host.recipients[NEAR]["connected"] = True
        worker.retry_at = 0
        await worker.advance(host, bridge, transport)
        bridge.command.assert_not_awaited()
        host.switch_zone.assert_not_awaited()
        self.assertEqual(worker.view(host, NEAR)["departure"], [DESTINATION_VISIT, route.wire()])
        self.assertTrue(worker.accepts_replacement(NEAR))

        # A new pawn can finish the original wipe even after departure was offered.
        # The previous pawn may already have applied the client-side plan.
        old_choice = draft.choices[NEAR]
        old_host_plan = draft.plans["host"]
        pawn = NEAR_PAWN + "_returning"
        host.recipients[NEAR]["pawn"] = pawn
        plan = draft.plans[NEAR]
        bridge.command.side_effect = ["3", {GUEST_ITEM: "selectable"}, plan, {"host": 100, NEAR: 100}]
        worker.retry_at = 0
        await worker.advance(host, bridge, transport)
        self.assertEqual(draft.members[NEAR], wipe.Binding(pawn, "3"))
        self.assertEqual(draft.choices[NEAR], old_choice)
        self.assertIs(draft.plans["host"], old_host_plan)
        self.assertEqual(draft.prepared, {"host"})
        self.assertNotIn("departure", worker.view(host, NEAR))
        self.assertFalse(worker.travel.source_started)
        host.switch_zone.assert_not_awaited()

        worker.retry_at = 0
        await worker.advance(host, bridge, transport)
        self.assertEqual(draft.plans[NEAR], plan)
        worker.action(host, NEAR, wipe.PREPARED, OPERATION, f"{EPOCH}@{IDENTIFIER}@{GUEST_ITEM}")
        with self.assertRaisesRegex(party.RuleError, "scope_unavailable"):
            worker.action(host, NEAR, wipe.DEPARTED, OPERATION, f"{DESTINATION_VISIT}@{IDENTIFIER}@-")
        worker.action(host, NEAR, wipe.DEPARTED, OPERATION, f"{EPOCH}@{IDENTIFIER}@-")
        worker.retry_at = 0
        await worker.advance(host, bridge, transport)
        self.assertTrue(worker.accepts_replacement(NEAR))
        self.assertTrue(worker.travel.source_started)
        self.assertIsNone(worker.view(host, NEAR))
        self.assertEqual([entry.args[-2] for entry in bridge.command.await_args_list],
                         ["rebind", "capture", "prepare", "depart"])
        bridge.command.assert_awaited_with(wipe.HOST, *visit, "host", HOST_PAWN, IDENTIFIER, "depart", "-",
                                          timeout=1.5, update_status=False)
        host.switch_zone.assert_awaited_once_with(bridge, transport, DESTINATION, None, host.roles(),
                                                  recheck_party=True, wipe_travel=worker.travel)
        self.assertTrue(host.party["players"][NEAR]["downed"])
        candidate = worker.checkpoint_party(host, worker.travel)
        self.assertFalse(candidate["players"][NEAR]["downed"])
        self.assertIsNone(candidate["wipe"])

        # A second loss after the source checkpoint changes only the pawn.
        settled = worker.travel
        settled.source_revision = 42
        settled.generations = generations = {NEAR: {"slot": "already-captured"}}
        replacement = pawn + "_again"
        host.recipients[NEAR]["pawn"] = replacement
        bridge.command.side_effect = ["4"]
        worker.retry_at = 0
        await worker.advance(host, bridge, transport)
        self.assertEqual(draft.members[NEAR], wipe.Binding(replacement, "4"))
        self.assertIs(draft.plans[NEAR], plan)
        self.assertEqual(draft.choices[NEAR], old_choice)
        self.assertEqual(settled.confirmed, {NEAR})
        self.assertEqual(settled.source_revision, 42)
        self.assertIs(settled.generations, generations)
        self.assertIsNone(worker.view(host, NEAR))
        bridge.command.assert_awaited_with(wipe.HOST, *visit, NEAR, replacement, IDENTIFIER, "rebind-settled", "-",
                                          timeout=1.5, update_status=False)
        worker.retry_at = 0
        await worker.advance(host, bridge, transport)
        self.assertEqual(bridge.command.await_count, 5)
        self.assertEqual(host.switch_zone.await_count, 2)

        host.roles.return_value = {"host": "host"}
        host.recipients.clear()
        worker.retry_at = 0
        await worker.advance(host, bridge, transport)
        host.switch_zone.assert_awaited_with(bridge, transport, DESTINATION, None, {"host": "host"},
                                            recheck_party=True, wipe_travel=settled)
        self.assertEqual(bridge.command.await_count, 5)
        self.assertEqual(host.party["wipe"]["roster"], ["host"])
        self.assertEqual(draft.members[NEAR], wipe.Binding(replacement, "4"))
        self.assertIs(settled.generations, generations)
        self.assertIn(NEAR, worker.checkpoint_party(host, settled)["players"])

    async def test_cross_map_expiry_before_source_settlement_retires_only_the_missing_guest(self):
        host = PartyHost()
        host.recipients.clear()
        host.resident_party = recovery.HostRecovery()
        host.resident_party.casualties["host"] = recovery.Casualty(HOST_PAWN, "1", "downed")
        host.party["wipe"] = {"id": IDENTIFIER, "roster": ["host", NEAR]}
        host.travel_refusal = Mock(return_value=None)
        host.switch_zone = AsyncMock(return_value={"ok": True})
        visit = (AREA, SAVE, HOST_VISIT)
        worker = wipe.HostWipe()
        rules = wipe.Rules(1, True, False)
        worker.travel = travel = wipe.WipeTravel(wipe.TravelRoute(DESTINATION, ANCHOR[3], False, True, 1, rules))
        worker.draft = draft = wipe.Draft(IDENTIFIER, visit, EPOCH, {
            "host": wipe.Binding(HOST_PAWN, "1"), NEAR: wipe.Binding(NEAR_PAWN, "2"),
        }, rules)
        draft.capture("host", {HOST_ITEM: "selectable"})
        draft.capture(NEAR, {GUEST_ITEM: "selectable"})
        draft.confirm("host", OPERATION, (HOST_ITEM,))
        draft.confirm(NEAR, SESSION, ())
        draft.record_partition("host", wipe.PreparedPartition((HOST_ITEM,), (), ()))
        bag = draft.bag_id(NEAR)
        draft.record_partition(NEAR, wipe.PreparedPartition((), (GUEST_ITEM,), (), (bag, (1, 2, 3))))
        draft.prepare("host", (HOST_ITEM,))
        draft.prepare(NEAR, ())
        draft.planning = draft.committing = worker.shown = True
        travel.confirmed.add(NEAR)
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[True, {"host": 100}]))

        await worker.advance(host, bridge)

        self.assertEqual(draft.choices, {"host": (OPERATION, (HOST_ITEM,))})
        self.assertEqual(draft.prepared, {"host"})
        self.assertEqual(draft.bags, {})
        self.assertEqual(travel.confirmed, set())
        self.assertEqual(travel.vitals, {"host": 100})
        self.assertEqual(host.party["wipe"]["roster"], ["host"])
        self.assertEqual([entry.args[-2] for entry in bridge.command.await_args_list], ["retire", "depart"])
        host.switch_zone.assert_awaited_once_with(bridge, None, DESTINATION, None, {"host": "host"},
                                                  recheck_party=True, wipe_travel=travel)

    async def test_lost_commit_reply_recovers_before_requiring_the_missing_guest_pawn(self):
        for travels in (False, True):
            for committed in (False, True):
                with self.subTest(travels=travels, committed=committed):
                    host = PartyHost()
                    host.recipients = {NEAR: host.recipients[NEAR]}
                    host.roles = Mock(return_value={"host": "host", "guest": NEAR})
                    host.resident_party = recovery.HostRecovery()
                    host.travel_refusal = Mock(return_value=None)
                    host.switch_zone = AsyncMock(return_value={"ok": True})
                    members = {"host": wipe.Binding(HOST_PAWN, "1"), NEAR: wipe.Binding(NEAR_PAWN, "2")}
                    host.party["wipe"] = {"id": IDENTIFIER, "roster": list(members)}
                    worker = wipe.HostWipe()
                    worker.shown = True
                    visit = (AREA, SAVE, HOST_VISIT)
                    rules = wipe.Rules(1, False, False)
                    worker.draft = draft = wipe.Draft(IDENTIFIER, visit, EPOCH, members, rules)
                    for owner, item in (("host", HOST_ITEM), (NEAR, GUEST_ITEM)):
                        host.resident_party.casualties[owner] = recovery.Casualty(
                            members[owner].pawn, members[owner].fatal, "downed")
                        host.party["players"][owner].update(downed=True, health=0)
                        draft.capture(owner, {item: "selectable"})
                    for owner, item in (("host", HOST_ITEM), (NEAR, GUEST_ITEM)):
                        draft.confirm(owner, OPERATION, (item,))
                    for owner, item in (("host", HOST_ITEM), (NEAR, GUEST_ITEM)):
                        draft.record_partition(owner, wipe.PreparedPartition((item,), (), ()))
                        draft.prepare(owner, (item,))
                    vitals = {"host": 100, NEAR: 100}
                    if travels:
                        route = wipe.TravelRoute(DESTINATION, ANCHOR[3], False, True, 1, rules)
                        worker.travel = wipe.WipeTravel(route, DESTINATION_VISIT, confirmed={NEAR})
                    settled = vitals if travels else (ANCHOR, POSITIONS)
                    bridge = SimpleNamespace(command=AsyncMock(side_effect=[
                        TimeoutError("lost commit reply"), TimeoutError("lost status reply"),
                        settled if committed else None,
                    ]))
                    await worker.advance(host, bridge)
                    self.assertFalse(worker.accepts_replacement(NEAR))
                    host.recipients.clear()
                    worker.retry_at = 0
                    await worker.advance(host, bridge)
                    self.assertFalse(worker.accepts_replacement(NEAR))
                    self.assertEqual(host.party["wipe"]["roster"], list(members))
                    worker.retry_at = 0
                    await worker.advance(host, bridge)
                    self.assertEqual([entry.args[-2] for entry in bridge.command.await_args_list],
                                     ["depart" if travels else "recover", "commit-status", "commit-status"])
                    self.assertTrue(worker.accepts_replacement(NEAR))
                    self.assertEqual(draft.choices[NEAR], (OPERATION, (GUEST_ITEM,)))
                    self.assertEqual(draft.plans.keys(), members.keys())
                    if travels:
                        self.assertEqual(worker.travel.vitals, vitals if committed else {})
                        self.assertEqual(worker.travel.source_started, committed)
                    else:
                        self.assertEqual(worker.recovery, settled if committed else None)
                        self.assertEqual(host.party["players"][NEAR]["downed"], not committed)
                    host.switch_zone.assert_not_awaited()

    async def test_previously_admitted_custom_destination_still_checks_current_wipe_party(self):
        host = PartyHost()
        host.recipients = {NEAR: host.recipients[NEAR]}
        host.resident_party = recovery.HostRecovery()
        host.resident_party.casualties = {"host": recovery.Casualty(HOST_PAWN, "1", "downed"),
                                          NEAR: recovery.Casualty(NEAR_PAWN, "2", "downed")}
        host.party["wipe"] = {"id": IDENTIFIER, "roster": ["host", NEAR]}
        destination = "/CustomMap/Worlds/RestStop"
        host.allowed_maps = {AREA, destination}
        host.qualify_discovered_destination = AsyncMock(side_effect=[
            {"ok": False, "error": "guest_destination_package_unavailable", "characters": [NEAR]},
            None,
        ])
        rules = wipe.Rules(1, False, False)
        bed = f"/CustomMap/Worlds/{'Interior' * 8}/East-Wing.East-Wing:PersistentLevel.{'RestBed' * 9}"
        route = wipe.TravelRoute.parse([destination, bed, "0", "1", "0", "0", "1"], rules)
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[route, route, {HOST_ITEM: "selectable"}]))
        worker = wipe.HostWipe()

        await worker.advance(host, bridge)
        host.qualify_discovered_destination.assert_awaited_once_with(bridge, destination, host.roles())
        self.assertIsNone(worker.draft)
        self.assertIsNone(worker.travel)
        self.assertIsNone(worker.view(host, NEAR))
        self.assertEqual([entry.args[-2] for entry in bridge.command.await_args_list], ["inspect"])

        worker.retry_at = 0
        await worker.advance(host, bridge)
        self.assertEqual(host.qualify_discovered_destination.await_count, 2)
        self.assertEqual(worker.travel.route, route)
        self.assertEqual([entry.args[-2] for entry in bridge.command.await_args_list], ["inspect", "inspect", "capture"])

    async def test_destination_notice_requires_placement_from_exact_committed_guest_save(self):
        host = PartyHost()
        host.last_game["map"] = DESTINATION
        host.zone_epoch = DESTINATION_VISIT
        worker = wipe.HostWipe()
        rules = wipe.Rules(1, False, False)
        worker.draft = wipe.Draft(IDENTIFIER, (AREA, SAVE, HOST_VISIT), EPOCH, {
            "host": wipe.Binding(HOST_PAWN, "1"), NEAR: wipe.Binding(NEAR_PAWN, "2"),
        }, rules)
        anchor = ANCHOR.copy()
        route = wipe.TravelRoute(DESTINATION, anchor[3], False, True, 1, rules)
        committed = {"slot": "SFCoop_" + SAVE, "map": AREA, "sha256": "1" * 64}
        worker.travel = wipe.WipeTravel(route, DESTINATION_VISIT, vitals={NEAR: 100},
                                          anchor=anchor, generations={NEAR: committed})
        pawn = NEAR_PAWN.replace(AREA, DESTINATION)
        position = POSITIONS[NEAR][1]
        bridge = SimpleNamespace(command=AsyncMock(return_value=position))

        self.assertIsNone(worker.view(host, NEAR))
        with self.assertRaisesRegex(party.RuleError, "arrival_visit_changed"):
            await worker.place_returning_guest(host, bridge, NEAR, pawn, {**committed, "sha256": "2" * 64})
        bridge.command.assert_not_awaited()
        self.assertIsNone(worker.view(host, NEAR))

        await worker.place_returning_guest(host, bridge, NEAR, pawn, committed.copy())
        bridge.command.assert_awaited_once()
        self.assertEqual(worker.view(host, NEAR)["arrival"], [EPOCH, AREA, anchor, position])

    async def test_committed_recovery_waits_through_grace_and_keeps_any_new_wipe(self):
        host = PartyHost()
        host.last_game["map"] = DESTINATION
        host.zone_epoch = DESTINATION_VISIT
        worker = wipe.HostWipe()
        rules = wipe.Rules(1, False, False)
        worker.draft = wipe.Draft(IDENTIFIER, (AREA, SAVE, HOST_VISIT), EPOCH, {
            "host": wipe.Binding(HOST_PAWN, "1"), NEAR: wipe.Binding(NEAR_PAWN, "2"),
        }, rules)
        route = wipe.TravelRoute(DESTINATION, ANCHOR[3], False, True, 1, rules)
        worker.travel = wipe.WipeTravel(route, DESTINATION_VISIT, anchor=ANCHOR)
        # roles() retains an entered character during reconnect grace even without a pawn.
        host.roles = Mock(return_value={"host": "host", "guest": NEAR})
        host.recipients.clear()
        await worker.advance(host, None)
        self.assertIsNotNone(worker.draft)

        host.roles.return_value = {"host": "host"}
        new_wipe = {"id": OPERATION, "roster": ["host"]}
        host.party["wipe"] = new_wipe
        await worker.advance(host, None)
        self.assertIsNone(worker.draft)
        self.assertIs(host.party["wipe"], new_wipe)


class GuestWipeTests(unittest.IsolatedAsyncioTestCase):
    async def test_settled_wipe_guest_refreshes_inventory_before_placement_and_retries_only_ack(self):
        import time

        worker = wipe.GuestWipe()
        bootstrap = SimpleNamespace(
            visit=Mock(return_value=SimpleNamespace(session=SESSION, epoch=EPOCH, area=AREA, pawn=LOCAL_GUEST_PAWN)),
            ready=Mock(return_value=False), refresh=AsyncMock(),
        )
        frame = {"id": IDENTIFIER, "session": SESSION, "epoch": EPOCH, "map": AREA,
                 "settled": [NEAR_PAWN, ANCHOR, POSITIONS[NEAR][1]]}
        client = SimpleNamespace(gameplay_seen=time.monotonic(), gameplay={wipe.FRAME: frame},
                                 last_game={"save_scope": SAVE}, invite={"character_id": NEAR},
                                 guest_inventory_bootstrap=bootstrap,
                                 bridge=SimpleNamespace(input_namespace=BRIDGE, command=AsyncMock(return_value=True)),
                                 gameplay_action=AsyncMock(side_effect=[TimeoutError(), {"wipe_id": IDENTIFIER, "action": wipe.RESUMED}]),
                                 control=Mock())
        self.assertTrue(worker.blocks_projection(client))
        await worker.sync(client)
        bootstrap.refresh.assert_awaited_once()
        client.bridge.command.assert_not_awaited()
        bootstrap.ready.return_value = True
        worker.retry_at = 0
        await worker.sync(client)
        self.assertFalse(worker.blocks_projection(client))
        self.assertEqual([entry.args[-2] for entry in client.bridge.command.await_args_list], ["settled-place", "close"])
        worker.retry_at = 0
        await worker.sync(client)
        first, second = client.gameplay_action.await_args_list
        self.assertEqual(first, second)
        self.assertEqual(first.args[0], wipe.RESUMED)
        self.assertEqual(client.bridge.command.await_count, 2)
        bootstrap.refresh.assert_awaited_once()

    async def test_only_preserve_accepts_a_different_keep_all_inventory(self):
        host_plan = wipe.PreparedPartition((GUEST_ITEM,), (), ())
        guest_plan = wipe.PreparedPartition((GUEST_ITEM, LOCKED), (), ())
        discarded_plan = wipe.PreparedPartition((GUEST_ITEM,), (), (LOCKED,))
        cases = (
            (None, (), guest_plan, host_plan.digest, True),
            (1, (GUEST_ITEM,), guest_plan, host_plan.digest, False),
            (None, (), discarded_plan, discarded_plan.digest, False),
        )
        for keep_slots, choices, plan, digest, accepted in cases:
            with self.subTest(keep_slots=keep_slots, plan=plan):
                frame = {"session": SESSION, "epoch": EPOCH, "map": AREA, "id": IDENTIFIER,
                         "limit": keep_slots, "confirmed": list(choices), "awaiting": 0, "drop": False, "lose": False,
                         "partition": digest}
                bridge = SimpleNamespace(input_namespace=BRIDGE, command=AsyncMock(side_effect=[
                    {GUEST_ITEM: "selectable", LOCKED: "locked"}, True, plan,
                ]))
                client = SimpleNamespace(stock_interaction_scope=lambda: (SESSION, EPOCH, AREA, LOCAL_GUEST_PAWN),
                                         last_game={"save_scope": SAVE}, gameplay={wipe.FRAME: frame},
                                         gameplay_seen=wipe.time.monotonic(), invite={"character_id": NEAR},
                                         bridge=bridge, gameplay_action=AsyncMock(return_value={
                                             "wipe_id": IDENTIFIER, "action": wipe.PREPARED,
                                         }), control=Mock())
                worker = wipe.GuestWipe()
                await worker.sync(client)
                bridge.command.assert_awaited_with(
                    wipe.GUEST, SESSION, EPOCH, AREA, SAVE, LOCAL_GUEST_PAWN, IDENTIFIER, "prepare",
                    wipe.Rules(keep_slots, False, False).argument(choices), timeout=1.5, update_status=False,
                )
                self.assertEqual(worker.prepared, accepted)
                if accepted:
                    client.gameplay_action.assert_awaited_once_with(wipe.PREPARED, unittest.mock.ANY,
                                                                  f"{EPOCH}@{IDENTIFIER}@-")
                else:
                    client.gameplay_action.assert_not_awaited()
                    self.assertEqual(worker.last_error, "native_wipe_guest_partition_mismatch")

    async def test_rejects_a_guest_partition_that_disagrees_with_the_retained_bag(self):
        plan = wipe.PreparedPartition((HOST_ITEM,), (GUEST_ITEM,), ())
        frame = {"session": SESSION, "epoch": EPOCH, "map": AREA, "id": IDENTIFIER,
                 "limit": 1, "confirmed": [HOST_ITEM], "awaiting": 0, "drop": True, "lose": False,
                 "partition": plan.digest}
        bridge = SimpleNamespace(input_namespace=BRIDGE, command=AsyncMock(side_effect=[
            {}, True, wipe.PreparedPartition((HOST_ITEM,), (), (GUEST_ITEM,)),
        ]))
        client = SimpleNamespace(stock_interaction_scope=lambda: (SESSION, EPOCH, AREA, LOCAL_GUEST_PAWN),
                                 last_game={"save_scope": SAVE}, gameplay={wipe.FRAME: frame},
                                 gameplay_seen=wipe.time.monotonic(), invite={"character_id": NEAR},
                                 bridge=bridge, gameplay_action=AsyncMock(), control=Mock())
        worker = wipe.GuestWipe()
        await worker.sync(client)
        self.assertFalse(worker.prepared)
        client.gameplay_action.assert_not_awaited()
        self.assertEqual(worker.last_error, "native_wipe_guest_partition_mismatch")

    async def test_applies_recovery_after_local_plan_and_retries_failed_report(self):
        frame = {"session": SESSION, "epoch": EPOCH, "map": AREA, "id": IDENTIFIER,
                 "limit": 1, "confirmed": [GUEST_ITEM], "awaiting": 0, "drop": False, "lose": False}
        plan = wipe.PreparedPartition((GUEST_ITEM,), (), ())
        frame["partition"] = plan.digest
        commands = []

        async def command(action, session, epoch, area, save, pawn, identifier, verb, argument, **kwargs):
            self.assertEqual((action, session, epoch, area, save, pawn, identifier),
                             (wipe.GUEST, SESSION, EPOCH, AREA, SAVE, LOCAL_GUEST_PAWN, IDENTIFIER))
            commands.append(verb)
            return plan if verb == "prepare" else True

        async def relay(action, operation, target):
            if action == wipe.ARRIVED and commands.count("failed") == 0:
                commands.append("failed")
                raise TimeoutError("receipt lost")
            return {"wipe_id": IDENTIFIER, "action": action}

        client = SimpleNamespace(stock_interaction_scope=lambda: (SESSION, EPOCH, AREA, LOCAL_GUEST_PAWN),
                                 last_game={"save_scope": SAVE}, gameplay={wipe.FRAME: frame},
                                 gameplay_seen=wipe.time.monotonic(), invite={"character_id": NEAR},
                                 bridge=SimpleNamespace(input_namespace=BRIDGE, command=AsyncMock(side_effect=command)),
                                 gameplay_action=AsyncMock(side_effect=relay), control=SimpleNamespace(event=lambda *a, **k: None))
        worker = wipe.GuestWipe()
        await worker.sync(client)
        self.assertEqual(commands, ["capture", "show", "prepare"])

        frame["recovery"] = [ANCHOR, POSITIONS[NEAR][1]]
        self.assertTrue(worker.blocks_projection(client))
        worker.retry_at = 0
        await worker.sync(client)
        worker.retry_at = 0
        await worker.sync(client)
        self.assertEqual(commands, ["capture", "show", "prepare", "recover", "close", "failed"])
        self.assertFalse(worker.blocks_projection(client))
        self.assertTrue(worker.arrived)



    async def test_cross_map_keeps_source_authorization_until_exact_destination(self):
        route = wipe.TravelRoute(DESTINATION, "SavePoint_BP_C_1-CrossRoads_P-", False, True, 1, wipe.Rules(1, False, False))
        source = (SESSION, EPOCH, AREA, LOCAL_GUEST_PAWN)
        scope = [source]
        frame = {"session": SESSION, "epoch": EPOCH, "map": AREA, "id": IDENTIFIER,
                 "limit": 1, "confirmed": [GUEST_ITEM], "awaiting": 0, "drop": False, "lose": False,
                 "departure": [DESTINATION_VISIT, route.wire()]}
        plan = wipe.PreparedPartition((GUEST_ITEM,), (), ())
        frame["partition"] = plan.digest
        verbs = []

        async def command(action, session, epoch, area, save, pawn, identifier, verb, argument, **kwargs):
            self.assertEqual((session, epoch, area, pawn), scope[0])
            self.assertEqual((action, save, identifier), (wipe.GUEST, SAVE, IDENTIFIER))
            verbs.append(verb)
            if verb == "depart":
                return {NEAR: 100}
            return plan if verb == "prepare" else True

        async def relay(action, operation, target):
            return {"wipe_id": IDENTIFIER, "action": action}

        client = SimpleNamespace(stock_interaction_scope=lambda: scope[0], last_game={"save_scope": SAVE},
                                 gameplay={wipe.FRAME: frame}, gameplay_seen=wipe.time.monotonic(),
                                 invite={"character_id": NEAR},
                                 bridge=SimpleNamespace(input_namespace=BRIDGE, command=AsyncMock(side_effect=command)),
                                 gameplay_action=AsyncMock(side_effect=relay), control=Mock())
        worker = wipe.GuestWipe()
        await worker.sync(client)
        self.assertEqual(verbs, ["capture", "show", "prepare", "depart"])

        anchor = ANCHOR.copy()
        anchor[3] = route.bed
        new_pawn = LOCAL_GUEST_PAWN.replace(AREA, DESTINATION)
        scope[0] = SESSION, DESTINATION_VISIT, DESTINATION, new_pawn
        frame = {"session": SESSION, "epoch": DESTINATION_VISIT, "map": DESTINATION, "id": IDENTIFIER,
                 "arrival": [SAVE, AREA, anchor, POSITIONS[NEAR][1]]}
        client.gameplay[wipe.FRAME] = frame
        worker.retry_at = 0
        await worker.sync(client)
        self.assertEqual(verbs[-1], "depart")

        frame["arrival"][0] = EPOCH
        worker.retry_at = 0
        await worker.sync(client)
        self.assertEqual(verbs[-1], "arrive")
        self.assertTrue(worker.arrived)
        self.assertEqual([entry.args[0] for entry in client.gameplay_action.await_args_list],
                         [wipe.PREPARED, wipe.DEPARTED, wipe.ARRIVED])

    async def test_restarted_guest_resumes_a_verified_destination_without_source_state(self):
        pawn = LOCAL_GUEST_PAWN.replace(AREA, DESTINATION)
        position = POSITIONS[NEAR][1]
        anchor = ANCHOR.copy()
        anchor[1] = anchor[1].replace(AREA + ".Observitory_P:", DESTINATION + ".CrossRoads_P:")
        frame = {"session": SESSION, "epoch": DESTINATION_VISIT, "map": DESTINATION, "id": IDENTIFIER,
                 "arrival": [EPOCH, AREA, anchor, position]}
        client = SimpleNamespace(
            stock_interaction_scope=lambda: (SESSION, DESTINATION_VISIT, DESTINATION, pawn),
            last_game={"save_scope": SAVE}, gameplay={wipe.FRAME: frame}, gameplay_seen=wipe.time.monotonic(),
            invite={"character_id": NEAR}, bridge=SimpleNamespace(input_namespace=BRIDGE, command=AsyncMock()),
            gameplay_action=AsyncMock(return_value={"wipe_id": IDENTIFIER, "action": wipe.ARRIVED}), control=Mock(),
        )
        worker = wipe.GuestWipe()
        self.assertIsNone(worker.travel_origin)

        frame["arrival"][0] = DESTINATION_VISIT
        await worker.sync(client)
        client.bridge.command.assert_not_awaited()
        client.gameplay_action.assert_not_awaited()

        frame["arrival"][0] = EPOCH
        for _ in range(2):
            worker.retry_at = 0
            await worker.sync(client)
        client.bridge.command.assert_awaited_once_with(
            wipe.GUEST, SESSION, DESTINATION_VISIT, DESTINATION, SAVE, pawn, IDENTIFIER, "resume-arrival",
            "|".join((EPOCH, AREA, *anchor[1:], NEAR, *position)), timeout=1.5, update_status=False,
        )
        client.gameplay_action.assert_awaited_once_with(
            wipe.ARRIVED, unittest.mock.ANY, f"{DESTINATION_VISIT}@{IDENTIFIER}@-",
        )
        self.assertTrue(worker.arrived)


class WipeReceiptTests(unittest.TestCase):
    def test_host_bag_requires_the_prepared_generation(self):
        slot = f"SFCoop_{IDENTIFIER}"
        request = (OPERATION, wipe.HOST, AREA, SAVE, HOST_VISIT, "host", HOST_PAWN, IDENTIFIER, "prepare",
                   f"1|1|0|{HOST_ITEM}|{slot}")
        header = "\t".join((wipe.REPLY, "1", OPERATION, wipe.HOST, IDENTIFIER, "prepare", "planned", "-"))
        rows = (f"kept\t{HOST_ITEM}", f"dropped\t{GUEST_ITEM}", f"bag\t{IDENTIFIER}\t1\t2\t3")
        proof = wipe.parse_reply("\n".join((header, *rows, "")), request)
        self.assertEqual(proof, wipe.PreparedPartition((HOST_ITEM,), (GUEST_ITEM,), (), (IDENTIFIER, (1, 2, 3))))
        for broken in (rows[:2], (*rows[:2], f"bag\t{SAVE}\t1\t2\t3"), (*rows, rows[0])):
            with self.assertRaises(RuntimeError):
                wipe.parse_reply("\n".join((header, *broken, "")), request)

    def test_host_receipt_only_accepts_exact_id_and_unique_owners(self):
        for verb, argument in (("recover", "-"), ("retire", NEAR), ("commit-status", "-")):
            with self.subTest(verb=verb):
                req = (OPERATION, wipe.HOST, AREA, SAVE, HOST_VISIT, "host", HOST_PAWN, IDENTIFIER, verb, argument)
                header = "\t".join((wipe.REPLY, "1", OPERATION, wipe.HOST, IDENTIFIER, verb, "recovered", "-"))
                member = "\t".join(("member", "host", HOST_PAWN, *POSITIONS["host"][1]))
                rows = "\n".join((header, "\t".join(ANCHOR), member)) + "\n"
                self.assertEqual(wipe.parse_reply(rows, req), (ANCHOR, {"host": POSITIONS["host"]}))
                self.assertRaisesRegex(RuntimeError, "invalid owner", wipe.parse_reply, rows + member + "\n", req)
                self.assertRaisesRegex(RuntimeError, "did not identify", wipe.parse_reply, rows.replace(IDENTIFIER, SAVE), req)

    def test_commit_check_distinguishes_uncommitted_departed_and_unverified(self):
        req = (OPERATION, wipe.HOST, AREA, SAVE, HOST_VISIT, "host", HOST_PAWN, IDENTIFIER, "commit-status", "-")
        header = "\t".join((wipe.REPLY, "1", OPERATION, wipe.HOST, IDENTIFIER, "commit-status"))
        self.assertIsNone(wipe.parse_reply(header + "\tuncommitted\t-\n", req))
        self.assertEqual(wipe.parse_reply(header + f"\tprepared\t-\nhost\t100\n{NEAR}\t100\n", req),
                         {"host": 100, NEAR: 100})
        with self.assertRaisesRegex(RuntimeError, "mutation_unverified"):
            wipe.parse_reply(header + "\terror\tmutation_unverified_native_wipe_recovery\n", req)
        with self.assertRaisesRegex(RuntimeError, "incomplete"):
            guest = (req[0], wipe.GUEST, *req[2:])
            wipe.parse_reply(header.replace(wipe.HOST, wipe.GUEST) + "\tuncommitted\t-\n", guest)

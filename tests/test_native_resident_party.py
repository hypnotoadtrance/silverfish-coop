import asyncio
from functools import partial
import unittest
import uuid
from types import SimpleNamespace
from unittest.mock import AsyncMock, Mock, call, patch

from tools.silverfish import native_resident_party as recovery
from tools.silverfish import link, party, service


AREA = "/Game/Classes/Maps/Maps_OverWorld/Observitory_P"
SESSION, EPOCH, SAVE, OPERATION = "a" * 32, "b" * 32, "c" * 32, "d" * 32
HOST_VISIT = "41"
NEAR, FAR, DEPARTED = (str(uuid.UUID(int=index)) for index in (1, 2, 3))
BRIDGE = uuid.UUID(int=4)


def pawn(index):
    return f"Player_FP_C {AREA}.Observitory_P:PersistentLevel.Player_FP_C_{index}"


HOST_PAWN, NEAR_PAWN, FAR_PAWN, DEPARTED_PAWN, LOCAL_GUEST_PAWN = (pawn(index) for index in range(5))


def fatal(owner, name, sequence, *, area=AREA, save=SAVE, visit=HOST_VISIT):
    return recovery.FATAL + "\t".join((area, save, visit, sequence, owner, name)).encode()


def press(name, sequence, *, area=AREA, save=SAVE, visit=HOST_VISIT, player="7", injury="11"):
    return recovery.PRESS + "\t".join((area, save, visit, sequence, name, player, injury)).encode()


class PartyHost:
    def __init__(self):
        self.resident_native_host = True
        self.stopping = self.transitioning = False
        self.last_game = {"map": AREA, "save_scope": SAVE, recovery.VISIT_ROW: HOST_VISIT, "state": "hosting",
                          "pawns": {"local": {"name": HOST_PAWN}}}
        self.zone_epoch = EPOCH
        self.control = SimpleNamespace(generation=SESSION, event=Mock())
        self.recipients = {NEAR: {"connected": True, "pawn": NEAR_PAWN},
                           FAR: {"connected": True, "pawn": FAR_PAWN},
                           DEPARTED: {"connected": False, "pawn": DEPARTED_PAWN}}
        self.positions = {owner: {"map": AREA, "location": [distance, 0, 0]}
                          for owner, distance in (("host", 0), (NEAR, 80), (FAR, 600), (DEPARTED, 40))}
        self.party = party.new_party()
        for owner in self.positions:
            party.add_player(self.party, owner)
        self.act = Mock(side_effect=self.transition)

    def native_recipients(self):
        return self.recipients

    def roles(self):
        guests = {f"guest{index}": owner for index, (owner, row) in enumerate(self.recipients.items(), 1)
                  if row["connected"]}
        return {"host": "host", **guests}

    def authoritative_pawns(self, roles):
        return {owner: self.positions[owner] for owner in roles.values()}

    def transition(self, actor, operation, action, target, amount=None):
        roles = self.roles()
        self.party, result = party.transition(self.party, actor, operation, action, target,
                                              self.authoritative_pawns(roles), loot_available=False,
                                              test_damage=amount, eligible=tuple(roles.values()))
        return result


class HostRecoveryTests(unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        self.host = PartyHost()
        self.bridge = SimpleNamespace(input_namespace=BRIDGE, command=AsyncMock(return_value=True))
        self.recovery = recovery.HostRecovery()
        self.clock = Mock(return_value=100.0)
        clock_patch = patch.object(recovery, "time", SimpleNamespace(monotonic=self.clock))
        clock_patch.start()
        self.addCleanup(clock_patch.stop)

    async def test_mounted_map_down_and_host_revive_follow_the_current_party_visit(self):
        area = "/CommunityMaps/Shelter"
        host_pawn = f"Player_FP_C {area}.Shelter:PersistentLevel.Player_FP_C_0"
        guest_pawn = host_pawn[:-1] + "1"
        self.host.last_game.update(map=area, pawns={"local": {"name": host_pawn}})
        self.host.recipients[NEAR]["pawn"] = guest_pawn
        for position in self.host.positions.values():
            position["map"] = area
        self.recovery.capture(self.host, self.bridge, [
            fatal(NEAR, NEAR_PAWN, "10", area=area),
            fatal(NEAR, guest_pawn, "11", area=area),
        ])
        await self.recovery.project(self.host, self.bridge)
        self.bridge.command.assert_awaited_once_with(
            recovery.HOST_PROJECT, area, SAVE, HOST_VISIT, NEAR, guest_pawn, "11", "downed", "0",
            timeout=1, update_status=False,
        )
        casualty = recovery.parse_casualty([recovery.CASUALTY_ROW, guest_pawn, "7"], area)
        self.assertEqual(casualty, (guest_pawn, 7))
        self.host.last_game[recovery.CASUALTIES] = {guest_pawn: 7}
        self.recovery.host_presses(self.host, self.bridge, [press(host_pawn, "21", area=area)])
        self.assertFalse(self.host.party["players"][NEAR]["downed"])

    async def test_capture_admitted_host_and_guests_ignores_stale_mismatched_and_replayed_rows(self):
        rows = [fatal("host", HOST_PAWN, "7"), fatal(NEAR, NEAR_PAWN, "8"),
                fatal(FAR, FAR_PAWN, "9", visit="40"), fatal(FAR, FAR_PAWN, "10", save="e" * 32),
                fatal(FAR, NEAR_PAWN, "11"), fatal(DEPARTED, DEPARTED_PAWN, "12")]
        self.recovery.capture(self.host, self.bridge, rows)
        self.recovery.capture(self.host, self.bridge, [*rows, fatal(NEAR, NEAR_PAWN, "6")])

        self.assertEqual(self.host.act.call_count, 2)
        self.assertEqual(set(self.recovery.casualties), {"host", NEAR})
        self.assertTrue(self.host.party["players"]["host"]["downed"])
        self.assertTrue(self.host.party["players"][NEAR]["downed"])
        self.assertFalse(self.host.party["players"][FAR]["downed"])
        self.assertFalse(self.host.party["players"][DEPARTED]["downed"])
        self.assertEqual(self.recovery.frame(self.host)["rows"], [])

        self.host.last_game[recovery.VISIT_ROW] = "42"
        await self.recovery.project(self.host, self.bridge)
        self.bridge.command.assert_not_awaited()
        self.assertIsNone(self.recovery.frame(self.host))
        self.recovery.capture(self.host, self.bridge, rows)
        self.assertEqual(self.recovery.frame(self.host)["rows"], [])
        self.assertEqual(self.host.act.call_count, 2)

    async def test_revive_is_exact_nearby_and_epoch_scoped_and_projection_is_idempotent(self):
        self.recovery.capture(self.host, self.bridge, [fatal(NEAR, NEAR_PAWN, "11"), fatal(FAR, FAR_PAWN, "12")])
        await self.recovery.project(self.host, self.bridge)
        self.assertEqual(self.bridge.command.await_args_list, [
            call(recovery.HOST_PROJECT, AREA, SAVE, HOST_VISIT, NEAR, NEAR_PAWN, "11", "downed", "0",
                 timeout=1, update_status=False),
            call(recovery.HOST_PROJECT, AREA, SAVE, HOST_VISIT, FAR, FAR_PAWN, "12", "downed", "0",
                 timeout=1, update_status=False),
        ])
        self.assertEqual(self.recovery.frame(self.host)["rows"], [
            [NEAR, NEAR_PAWN, 11, True, 0], [FAR, FAR_PAWN, 12, True, 0],
        ])
        self.clock.return_value = 101.0
        await self.recovery.project(self.host, self.bridge)
        self.assertEqual(self.bridge.command.await_count, 2)

        with self.assertRaisesRegex(party.RuleError, "native_resident_party_visit_unavailable"):
            self.recovery.revive(self.host, "host", OPERATION, "f" * 32, NEAR, "11")
        with self.assertRaisesRegex(party.RuleError, "no_downed_teammate_in_range"):
            self.recovery.revive(self.host, "host", OPERATION, EPOCH, FAR, "12")
        with self.assertRaisesRegex(party.RuleError, "no_downed_teammate_in_range"):
            self.recovery.revive(self.host, "host", OPERATION, EPOCH, NEAR, "10")

        result = self.recovery.revive(self.host, "host", OPERATION, EPOCH, NEAR, "11")
        self.assertEqual(result, {"effect": "revive", "target": NEAR, "health": 10})
        self.assertEqual(self.recovery.revive(self.host, "host", OPERATION, EPOCH, NEAR, "11"), result)
        with self.assertRaisesRegex(party.RuleError, "operation_id_conflict"):
            self.recovery.revive(self.host, "host", OPERATION, EPOCH, FAR, "12")
        self.assertTrue(self.host.party["players"][FAR]["downed"])
        self.assertEqual(self.recovery.frame(self.host)["rows"], [[FAR, FAR_PAWN, 12, True, 0]])

        await self.recovery.project(self.host, self.bridge)
        self.bridge.command.assert_awaited_with(recovery.HOST_PROJECT, AREA, SAVE, HOST_VISIT, NEAR, NEAR_PAWN,
                                                "11", "standing", "10.0", timeout=1, update_status=False)
        self.assertEqual(self.recovery.frame(self.host)["rows"], [
            [NEAR, NEAR_PAWN, 11, False, 10], [FAR, FAR_PAWN, 12, True, 0],
        ])

    async def test_host_stock_press_matches_current_pawn_and_visit(self):
        self.recovery.capture(self.host, self.bridge, [fatal(NEAR, NEAR_PAWN, "11")])
        await self.recovery.project(self.host, self.bridge)
        self.host.last_game[recovery.CASUALTIES] = {NEAR_PAWN: 7}
        self.recovery.host_presses(self.host, self.bridge, [press(NEAR_PAWN, "20"), press(HOST_PAWN, "21", visit="40"),
                                                           press(HOST_PAWN, "23", injury="10")])
        self.assertTrue(self.host.party["players"][NEAR]["downed"])

        stock_press = press(HOST_PAWN, "22")
        self.recovery.host_presses(self.host, self.bridge, [stock_press, stock_press])
        self.assertFalse(self.host.party["players"][NEAR]["downed"])
        self.assertEqual(len([entry for entry in self.host.party["receipts"]["host"]
                              if entry["result"]["effect"] == "revive"]), 1)

    async def test_casualty_ids_are_published_only_for_projected_current_pawns(self):
        self.host.last_game[recovery.CASUALTIES] = {NEAR_PAWN: 7, FAR_PAWN: 8}
        self.recovery.capture(self.host, self.bridge, [fatal(NEAR, NEAR_PAWN, "11")])
        self.assertEqual(self.recovery.frame(self.host)["observers"], {})
        await self.recovery.project(self.host, self.bridge)
        self.assertEqual(self.recovery.frame(self.host)["observers"], {NEAR: 7})

        self.host.recipients[NEAR]["pawn"] = LOCAL_GUEST_PAWN
        self.assertEqual(self.recovery.frame(self.host)["observers"], {})

    async def test_down_survives_replacement_pawn_and_uses_stock_revive(self):
        self.recovery.capture(self.host, self.bridge, [fatal(NEAR, NEAR_PAWN, "11")])
        area = "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P"
        host_pawn = f"Player_FP_C {area}.CrossRoads_P:PersistentLevel.Player_FP_C_20"
        guest_pawn = f"Player_FP_C {area}.CrossRoads_P:PersistentLevel.Player_FP_C_21"
        self.host.last_game.update(map=area, pawns={"local": {"name": host_pawn}})
        self.host.last_game[recovery.VISIT_ROW] = "42"
        self.host.zone_epoch = "f" * 32
        self.host.recipients[NEAR]["pawn"] = guest_pawn
        for position in self.host.positions.values():
            position["map"] = area
        self.recovery.capture(self.host, self.bridge, [fatal(NEAR, NEAR_PAWN, "11")])
        self.bridge.command.return_value = "21"

        await self.recovery.carry(self.host, self.bridge)
        await self.recovery.carry(self.host, self.bridge)

        self.bridge.command.assert_awaited_once_with(recovery.HOST_PROJECT, area, SAVE, "42", NEAR, guest_pawn,
                                                    "0", "carry", "0", timeout=1, update_status=False)
        self.assertEqual(self.host.act.call_count, 1)
        self.assertEqual(self.recovery.frame(self.host)["rows"], [[NEAR, guest_pawn, 21, True, 0]])
        self.host.last_game[recovery.CASUALTIES] = {guest_pawn: 7}
        self.recovery.host_presses(self.host, self.bridge, [press(host_pawn, "22", area=area, visit="42", injury="21")])
        self.bridge.command.return_value = True
        await self.recovery.project(self.host, self.bridge)

        self.bridge.command.assert_awaited_with(recovery.HOST_PROJECT, area, SAVE, "42", NEAR, guest_pawn,
                                               "21", "standing", "10.0", timeout=1, update_status=False)
        self.assertEqual(self.recovery.frame(self.host)["rows"], [[NEAR, guest_pawn, 21, False, 10]])
        self.assertEqual([entry["result"]["effect"] for entry in self.host.party["receipts"]["host"]],
                         ["downed", "revive"])

    async def test_carry_uses_a_current_fatal_without_recording_another_down(self):
        self.recovery.capture(self.host, self.bridge, [fatal(NEAR, NEAR_PAWN, "11")])
        self.host.last_game[recovery.VISIT_ROW] = "42"
        self.host.recipients[NEAR]["pawn"] = LOCAL_GUEST_PAWN
        current = fatal(NEAR, LOCAL_GUEST_PAWN, "21", visit="42")
        self.recovery.capture(self.host, self.bridge, [current, current])
        await self.recovery.carry(self.host, self.bridge)
        self.bridge.command.assert_not_awaited()
        await self.recovery.project(self.host, self.bridge)
        self.bridge.command.assert_awaited_once_with(
            recovery.HOST_PROJECT, AREA, SAVE, "42", NEAR, LOCAL_GUEST_PAWN, "21", "downed", "0",
            timeout=1, update_status=False,
        )
        self.assertEqual(self.host.act.call_count, 1)

    async def test_carry_waits_for_recovery_and_ignores_a_retired_reply(self):
        self.recovery.capture(self.host, self.bridge, [fatal(NEAR, NEAR_PAWN, "11")])
        self.host.last_game[recovery.VISIT_ROW] = "42"
        self.recovery.capture(self.host, self.bridge, [])
        self.host.party["pending_spawns"][NEAR] = {}
        await self.recovery.carry(self.host, self.bridge)
        self.bridge.command.assert_not_awaited()
        self.host.party["pending_spawns"].clear()

        async def move_guest(*args, **kwargs):
            self.host.recipients[NEAR]["pawn"] = LOCAL_GUEST_PAWN
            return "21"

        self.bridge.command.side_effect = move_guest
        await self.recovery.carry(self.host, self.bridge)
        self.assertEqual(self.recovery.frame(self.host)["rows"], [])
        self.bridge.command.side_effect = None
        self.bridge.command.return_value = "22"
        await self.recovery.carry(self.host, self.bridge)
        self.assertEqual(self.recovery.frame(self.host)["rows"], [[NEAR, LOCAL_GUEST_PAWN, 22, True, 0]])


class GuestRecoveryTests(unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        self.client = SimpleNamespace(
            stock_interaction_scope=lambda: (SESSION, EPOCH, AREA, LOCAL_GUEST_PAWN),
            last_game={"save_scope": SAVE, recovery.GUEST_ROW: True}, gameplay={}, gameplay_seen=100.0,
            invite={"character_id": NEAR}, bridge=SimpleNamespace(input_namespace=BRIDGE, command=AsyncMock()),
            control=Mock(), gameplay_action=AsyncMock(),
            request_resident_stock_outcome=AsyncMock(),
        )
        self.recovery = recovery.GuestRecovery()
        self.clock = Mock(return_value=100.0)
        clock_patch = patch.object(recovery, "time", SimpleNamespace(monotonic=self.clock))
        clock_patch.start()
        self.addCleanup(clock_patch.stop)

    def frame(self, rows, *, epoch=EPOCH):
        self.client.gameplay[recovery.FRAME] = {"session": SESSION, "epoch": epoch, "map": AREA, "rows": rows}

    async def test_mounted_map_guest_projects_local_injury_and_can_revive_the_host(self):
        area = "/CommunityMaps/Shelter"
        host = f"Player_FP_C {area}.Shelter:PersistentLevel.Player_FP_C_0"
        local = host[:-1] + "1"
        self.client.stock_interaction_scope = lambda: (SESSION, EPOCH, area, local)
        self.frame([[NEAR, local, 11, True, 0]])
        state = self.client.gameplay[recovery.FRAME]
        state["map"] = area
        await self.recovery.project(self.client)
        self.client.bridge.command.assert_awaited_once_with(
            recovery.GUEST_PROJECT, SESSION, EPOCH, area, SAVE, local, "11", "downed", "0",
            timeout=1, update_status=False,
        )
        state.update(rows=[["host", host, 12, True, 0]], observers={"host": 7})
        await self.recovery.presses(self.client, lambda: [
            press(LOCAL_GUEST_PAWN, "20", area=area, visit=EPOCH, injury="12"),
            press(local, "21", area=area, visit=EPOCH, injury="12"),
        ], retryable=service._STOCK_REVIVE_RETRY_REASONS)
        operation = uuid.uuid5(BRIDGE, f"{SESSION}:{EPOCH}:{SAVE}:revive:21").hex
        await asyncio.gather(*self.recovery.pending_revives.values())
        request = self.client.request_resident_stock_outcome
        self.assertEqual(request.await_count, 1)
        self.assertEqual(request.await_args.args, (
            (SESSION, EPOCH, area, local), SAVE, recovery.REVIVE, operation, f"{EPOCH}@host@12"))

    async def test_project_local_guest_state_once_and_ignore_stale_or_duplicate_player_frames(self):
        row = [NEAR, NEAR_PAWN, 11, True, 0]
        self.frame([row], epoch="f" * 32)
        await self.recovery.project(self.client)
        self.frame([row, row.copy()])
        await self.recovery.project(self.client)
        self.frame([row])
        self.client.gameplay_seen = 97.0
        await self.recovery.project(self.client)
        self.client.bridge.command.assert_not_awaited()

        self.client.gameplay_seen = 100.0
        await self.recovery.project(self.client)
        self.clock.return_value = 101.0
        await self.recovery.project(self.client)
        self.client.bridge.command.assert_awaited_once_with(
            recovery.GUEST_PROJECT, SESSION, EPOCH, AREA, SAVE, LOCAL_GUEST_PAWN, "11", "downed", "0",
            timeout=1, update_status=False,
        )
        self.frame([[NEAR, NEAR_PAWN, 11, False, 10]])
        await self.recovery.project(self.client)
        self.client.bridge.command.assert_awaited_with(
            recovery.GUEST_PROJECT, SESSION, EPOCH, AREA, SAVE, LOCAL_GUEST_PAWN, "11", "standing", "10",
            timeout=1, update_status=False,
        )

    async def test_same_visit_rejoin_reapplies_downing_and_teammate_markers(self):
        self.frame([[NEAR, NEAR_PAWN, 11, True, 0], ["host", HOST_PAWN, 12, True, 0]])
        self.client.gameplay[recovery.FRAME]["observers"] = {"host": 7}
        await self.recovery.project(self.client)
        await self.recovery.observe_casualties(self.client)
        first = self.client.bridge.command.await_args_list[:]
        self.assertEqual([call.args[0] for call in first], [recovery.GUEST_PROJECT, recovery.MARKERS])
        self.client.stock_join_generation = 1
        await self.recovery.project(self.client)
        await self.recovery.observe_casualties(self.client)
        self.assertEqual(self.client.bridge.command.await_args_list[2:], first)
        await self.recovery.project(self.client)
        await self.recovery.observe_casualties(self.client)
        self.assertEqual(self.client.bridge.command.await_count, 4)

        async def continue_rejoining(*args, **kwargs):
            self.client.stock_join_generation = 3

        self.client.stock_join_generation = 2
        self.client.bridge.command.side_effect = continue_rejoining
        await self.recovery.project(self.client)
        self.client.bridge.command.side_effect = None
        await self.recovery.project(self.client)
        self.assertEqual(self.client.bridge.command.await_args_list[4:], [first[0], first[0]])

    async def test_guest_stock_press_requires_current_scope_and_a_downed_teammate(self):
        stock_press = press(LOCAL_GUEST_PAWN, "21", visit=EPOCH, injury="12")
        self.frame([[NEAR, NEAR_PAWN, 11, True, 0]])
        read = Mock(return_value=[stock_press])
        await self.recovery.presses(self.client, read, retryable=service._STOCK_REVIVE_RETRY_REASONS)
        read.assert_not_called()

        self.frame([["host", HOST_PAWN, 12, True, 0]])
        self.client.gameplay[recovery.FRAME]["observers"] = {"host": 7}
        read.return_value = [press(LOCAL_GUEST_PAWN, "20", visit="f" * 32),
                             press(HOST_PAWN, "21", visit=EPOCH, injury="12"),
                             press(LOCAL_GUEST_PAWN, "22", visit=EPOCH, injury="11"),
                             press(LOCAL_GUEST_PAWN, "23", visit=EPOCH, player="8", injury="12"),
                             stock_press]
        await self.recovery.presses(self.client, read, retryable=service._STOCK_REVIVE_RETRY_REASONS)
        operation = uuid.uuid5(BRIDGE, f"{SESSION}:{EPOCH}:{SAVE}:revive:21").hex
        await asyncio.gather(*self.recovery.pending_revives.values())
        request = self.client.request_resident_stock_outcome
        self.assertEqual(request.await_count, 1)
        self.assertEqual(request.await_args.args, (
            (SESSION, EPOCH, AREA, LOCAL_GUEST_PAWN), SAVE, recovery.REVIVE, operation, f"{EPOCH}@host@12"))

    async def test_completed_revive_survives_lost_reply_without_blocking_guest_projection(self):
        host = PartyHost()
        host_recovery = recovery.HostRecovery()
        receipt_bridge = SimpleNamespace(input_namespace=BRIDGE, command=AsyncMock(return_value=True))
        host_recovery.capture(host, receipt_bridge, [fatal("host", HOST_PAWN, "12")])
        await host_recovery.project(host, receipt_bridge)
        self.assertTrue(host.party["players"]["host"]["downed"])

        client = self.client
        scope = SESSION, EPOCH, AREA, LOCAL_GUEST_PAWN
        client.stopping = client.needs_travel = client.suspended = False
        client.host_session, client.zone_epoch, client.expected_zone = scope[:3]
        client.last_game.update(map=AREA, state="connected", mode="client", server_connection=True,
                                native_resident_guest_status=True, pawns={"local": {"name": LOCAL_GUEST_PAWN}})
        client.stock_interaction_scope = lambda: None if client.last_game.get("native_guest_binding_pending") else scope
        client.request_resident_stock_outcome = partial(service.Client.request_resident_stock_outcome, client)
        client._same_stock_input_visit = partial(service.Client._same_stock_input_visit, client)
        self.frame([["host", HOST_PAWN, 12, True, 0]])
        client.gameplay[recovery.FRAME]["observers"] = {"host": 7}
        attempted = asyncio.Event()
        release = asyncio.Event()
        lost = asyncio.Event()

        async def send(action, operation, target):
            self.assertEqual(action, recovery.REVIVE)
            result = host_recovery.revive(host, NEAR, operation, *target.split("@"))
            if client.gameplay_action.await_count == 1:
                attempted.set()
                await release.wait()
                client.last_game["pawns"].clear()
                client.last_game["native_guest_binding_pending"] = LOCAL_GUEST_PAWN
                lost.set()
                raise link.ActionTimeout("lost after the revive settled")
            return result

        client.gameplay_action.side_effect = send
        read = Mock(return_value=[press(LOCAL_GUEST_PAWN, "21", visit=EPOCH, injury="12")])
        self.addAsyncCleanup(self.recovery.close)
        await self.recovery.presses(client, read, retryable=service._STOCK_REVIVE_RETRY_REASONS)
        await asyncio.wait_for(attempted.wait(), .5)
        self.assertEqual(len(self.recovery.pending_revives), 1)
        # Gameplay can process another world snapshot before the revive reply.
        self.frame([[NEAR, NEAR_PAWN, 13, False, 10]])
        await self.recovery.project(client)
        client.bridge.command.assert_awaited_once()
        release.set()
        await asyncio.wait_for(lost.wait(), .5)
        read.reset_mock()
        await self.recovery.presses(client, read, retryable=service._STOCK_REVIVE_RETRY_REASONS)
        read.assert_not_called()
        self.assertFalse(next(iter(self.recovery.pending_revives.values())).done())
        client.gameplay_action.assert_awaited_once()
        client.last_game.pop("native_guest_binding_pending")
        client.last_game["pawns"]["local"] = {"name": LOCAL_GUEST_PAWN}
        await asyncio.wait_for(asyncio.gather(*self.recovery.pending_revives.values()), .9)
        self.assertEqual(client.gameplay_action.await_args_list, [client.gameplay_action.await_args] * 2)
        self.assertEqual(host.party["players"]["host"]["health"], 10)
        self.assertEqual(sum(receipt["result"]["effect"] == "revive" for receipt in host.party["receipts"][NEAR]), 1)
        client.control.event.assert_not_called()

    async def test_stale_revive_does_not_drain_native_input_until_casualties_are_known(self):
        read = Mock(return_value=[press(LOCAL_GUEST_PAWN, "21", visit=EPOCH, injury="12")])
        self.frame([["host", HOST_PAWN, 12, True, 0]])
        self.client.gameplay[recovery.FRAME]["observers"] = {"host": 7}
        self.client.gameplay_seen = 95.0
        await self.recovery.presses(self.client, read, retryable=service._STOCK_REVIVE_RETRY_REASONS)
        read.assert_not_called()
        self.client.gameplay_seen = 100.0
        await self.recovery.presses(self.client, read, retryable=service._STOCK_REVIVE_RETRY_REASONS)
        await asyncio.gather(*self.recovery.pending_revives.values())
        read.assert_called_once()
        self.client.request_resident_stock_outcome.assert_awaited_once()

    async def test_guest_refreshes_only_teammate_markers_and_clears_after_revive(self):
        self.frame([[NEAR, NEAR_PAWN, 11, True, 0], ["host", HOST_PAWN, 12, True, 0]])
        self.client.gameplay[recovery.FRAME]["observers"] = {NEAR: 17, "host": 23}
        await self.recovery.observe_casualties(self.client)
        await self.recovery.observe_casualties(self.client)
        options = {"timeout": .18, "update_status": False, "skip_if_busy": True}
        lease = (recovery.MARKERS, SESSION, EPOCH, AREA, SAVE, LOCAL_GUEST_PAWN, "23:12")
        self.client.bridge.command.assert_awaited_once_with(*lease, **options)

        self.clock.return_value = 101.0
        await self.recovery.observe_casualties(self.client)
        self.assertEqual(self.client.bridge.command.await_args_list, [call(*lease, **options)] * 2)
        self.frame([["host", HOST_PAWN, 12, False, 10]])
        await self.recovery.observe_casualties(self.client)
        await self.recovery.observe_casualties(self.client)
        self.assertEqual(self.client.bridge.command.await_count, 3)
        self.client.bridge.command.assert_awaited_with(*lease[:-1], "-", **options)

    async def test_guest_does_not_lease_stale_or_ambiguous_casualties(self):
        injured = [["host", HOST_PAWN, 11, True, 0], [FAR, FAR_PAWN, 12, True, 0]]
        self.frame(injured, epoch="f" * 32)
        self.client.gameplay[recovery.FRAME]["observers"] = {"host": 23}
        await self.recovery.observe_casualties(self.client)
        self.frame(injured)
        self.client.gameplay[recovery.FRAME]["observers"] = {"host": 23, FAR: 23}
        await self.recovery.observe_casualties(self.client)
        self.client.bridge.command.assert_not_awaited()


class ProjectionReceiptTests(unittest.TestCase):
    def test_receipt_requires_exact_operation_and_applied_result(self):
        request = (OPERATION, recovery.GUEST_PROJECT)
        prefix = f"{recovery.PROJECT_REPLY}\t1\t{OPERATION}\t{recovery.GUEST_PROJECT}\t"
        self.assertTrue(recovery.parse_reply(prefix + "applied\t-\n", request))
        with self.assertRaisesRegex(RuntimeError, "did not identify"):
            recovery.parse_reply(prefix.replace(OPERATION, SESSION) + "applied\t-\n", request)
        with self.assertRaisesRegex(RuntimeError, "native_party_projection_superseded"):
            recovery.parse_reply(prefix + "error\tnative_party_projection_superseded\n", request)

    def test_carry_requires_an_exact_decimal_host_receipt(self):
        request = (OPERATION, recovery.HOST_PROJECT, AREA, SAVE, HOST_VISIT, NEAR, NEAR_PAWN, "0", "carry", "0")
        prefix = f"{recovery.PROJECT_REPLY}\t1\t{OPERATION}\t{recovery.HOST_PROJECT}\tapplied\t"
        self.assertEqual(recovery.parse_reply(prefix + "21\n", request), "21")
        with self.assertRaisesRegex(RuntimeError, "did not identify the casualty"):
            recovery.parse_reply(prefix + "021\n", request)
        with self.assertRaisesRegex(RuntimeError, "unexpected result"):
            recovery.parse_reply(prefix + "21\n", (*request[:7], "21", "downed", "0"))

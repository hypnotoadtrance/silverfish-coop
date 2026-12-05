import json
import time
from types import SimpleNamespace
import unittest
from unittest.mock import AsyncMock, Mock

from tools.silverfish import matrix_service, native_matrix, party
from tools.silverfish.runtime import NATIVE_RESIDENT_HOST_STATUS
from tools.silverfish.service import Host
from tools.silverfish.travel import CROSSROADS, DEAD_BRIDGE, EXCHANGE, OBSERVATORY


CUBE = "AB" * 16
SECOND_CUBE = "BC" * 16
TRIP = "CD" * 16
SECOND_TRIP = "DE" * 16
FULL = "EF" * 16
EMPTY = "FA" * 16


def eather(remainder, full_ammo, full_value, empty_ammo=0, empty_value=10):
    return {"remainder": remainder, "canisters": {
        FULL: {"ammo": full_ammo, "value": full_value},
        EMPTY: {"ammo": empty_ammo, "value": empty_value},
    }}


def proof():
    return {
        "nominal_cost": native_matrix.NOMINAL_COST, "charged": 75,
        "before": eather(0.625, 80, 1000, 10, 50),
        "after": eather(0.625, 15, 200),
    }


class RegressionMatrixTests(unittest.TestCase):
    def setup_anchor(self, destination=DEAD_BRIDGE):
        return native_matrix.record(party.new_party(), CUBE, destination, [12, 34, 56], [0, 90, 0])

    def begin(self, state, debit=None):
        return native_matrix.begin(state, TRIP, CUBE, CROSSROADS, 1, proof() if debit is None else debit)

    def test_exact_anchor_is_bounded_and_revisioned_per_cube(self):
        old = self.setup_anchor()
        self.assertEqual(native_matrix.anchor(old, CUBE), {
            "map": DEAD_BRIDGE, "position": [12.0, 34.0, 56.0], "rotation": [0.0, 90.0, 0.0], "revision": 1,
        })
        self.assertIs(native_matrix.record(old, CUBE, DEAD_BRIDGE, [12, 34, 56], [0, 90, -0.0]), old)
        new = native_matrix.record(old, CUBE, OBSERVATORY, [23, 45, 67], [0, -40, 0])
        self.assertEqual(native_matrix.anchor(new, CUBE)["revision"], 2)
        self.assertEqual(native_matrix.anchor(old, CUBE)["revision"], 1)
        self.assertIsNone(native_matrix.anchor(new, SECOND_CUBE))

        for world, position, rotation in (
            (EXCHANGE, [0, 0, 0], [0, 0, 0]),
            (DEAD_BRIDGE, [0, float("inf"), 0], [0, 0, 0]),
            (DEAD_BRIDGE, [0, 0, 0], [0, float("nan"), 0]),
            (DEAD_BRIDGE, [0, 0, 0], [0, True, 0]),
            (DEAD_BRIDGE, [0, 0, 0], [0, 361, 0]),
            (DEAD_BRIDGE, [0, 0, 100_000_001], [0, 0, 0]),
        ):
            with self.subTest(world=world, position=position, rotation=rotation):
                with self.assertRaises(ValueError):
                    native_matrix.record(old, CUBE, world, position, rotation)

    def test_pending_intent_is_unique_and_pins_exact_anchor_revision(self):
        state = self.setup_anchor()
        active = self.begin(state)
        self.assertIsNone(native_matrix.pending(state))
        self.assertIs(self.begin(active), active)
        self.assertEqual(native_matrix.pending(active)["destination"], DEAD_BRIDGE)
        self.assertEqual(native_matrix.pending(active)["anchor_revision"], 1)
        self.assertEqual(native_matrix.pending(active)["phase"], "planned")
        with self.assertRaisesRegex(ValueError, "revision changed"):
            native_matrix.begin(state, TRIP, CUBE, CROSSROADS, 2, proof())
        with self.assertRaisesRegex(ValueError, "in use"):
            native_matrix.record(active, CUBE, CROSSROADS, [0, 0, 0], [0, 0, 0])
        separate = native_matrix.record(active, SECOND_CUBE, CROSSROADS, [0, 0, 0], [0, 0, 0])
        with self.assertRaisesRegex(ValueError, "different Regression Matrix trip"):
            native_matrix.begin(separate, SECOND_TRIP, SECOND_CUBE, CROSSROADS, 1, proof())

    def test_restart_classifies_exact_before_and_after_without_reapplying(self):
        cargo = proof()
        active = json.loads(json.dumps(self.begin(self.setup_anchor(), cargo)))
        self.assertEqual(native_matrix.debit_status(active, TRIP, cargo["before"]), "before")
        self.assertEqual(native_matrix.debit_status(active, TRIP, cargo["after"]), "after")
        with self.assertRaisesRegex(ValueError, "has not been applied"):
            native_matrix.commit_debit(active, TRIP, cargo["before"])
        for wrong in (eather(0.5, 15, 200), eather(0.625, 14, 200), eather(0.625, 15, 205)):
            with self.assertRaisesRegex(ValueError, "does not match"):
                native_matrix.debit_status(active, TRIP, wrong)
        paid = native_matrix.commit_debit(active, TRIP, cargo["after"])
        self.assertIs(native_matrix.commit_debit(paid, TRIP, cargo["after"]), paid)
        self.assertIs(self.begin(paid), paid)
        with self.assertRaisesRegex(ValueError, "does not match"):
            native_matrix.debit_status(paid, TRIP, cargo["before"])
        self.assertEqual(native_matrix.pending(active)["phase"], "planned")
        self.assertEqual(native_matrix.pending(paid)["phase"], "debited")

    def test_verified_trip_settles_same_map_and_cross_map_once(self):
        for destination in (CROSSROADS, DEAD_BRIDGE):
            with self.subTest(destination=destination):
                active = self.begin(self.setup_anchor(destination))
                with self.assertRaisesRegex(ValueError, "paid trip"):
                    native_matrix.arrive(active, TRIP, destination)
                paid = native_matrix.commit_debit(active, TRIP, proof()["after"])
                with self.assertRaisesRegex(ValueError, "paid trip"):
                    native_matrix.arrive(paid, TRIP, OBSERVATORY)
                completed = native_matrix.arrive(paid, TRIP, destination)
                self.assertIsNone(native_matrix.pending(completed))
                self.assertEqual(native_matrix.anchor(completed, CUBE), native_matrix.anchor(active, CUBE))
                receipt = native_matrix.ledger(completed)["completed"][TRIP]
                self.assertEqual(receipt["in_zone"], destination == CROSSROADS)
                self.assertEqual(receipt["destination"], destination)
                self.assertEqual(receipt["charged"], 75)
                self.assertIs(native_matrix.arrive(completed, TRIP, destination), completed)
                self.assertIs(native_matrix.commit_debit(completed, TRIP, proof()["after"]), completed)
                with self.assertRaisesRegex(ValueError, "cannot be reapplied"):
                    native_matrix.debit_status(completed, TRIP, proof()["before"])

                rerecorded = native_matrix.record(completed, CUBE, OBSERVATORY, [0, 0, 0], [0, 0, 0])
                self.assertIs(self.begin(rerecorded), rerecorded)
                with self.assertRaisesRegex(ValueError, "different receipt"):
                    native_matrix.begin(rerecorded, TRIP, CUBE, CROSSROADS, 2, proof())
                reused = native_matrix.begin(rerecorded, SECOND_TRIP, CUBE, CROSSROADS, 2, proof())
                self.assertEqual(native_matrix.pending(reused)["destination"], OBSERVATORY)

    def test_native_result_can_be_journaled_after_a_quote_without_predicting_canister_order(self):
        observed = proof()
        intent = dict(observed, after=None)
        planned = self.begin(self.setup_anchor(), intent)
        self.assertEqual(native_matrix.debit_status(planned, TRIP, observed["before"]), "before")
        with self.assertRaisesRegex(ValueError, "does not match"):
            native_matrix.debit_status(planned, TRIP, observed["after"])
        with self.assertRaisesRegex(ValueError, "does not match the committed intent"):
            native_matrix.commit_native_debit(planned, TRIP, dict(observed, before=eather(0.5, 80, 1000, 10, 50)))
        paid = native_matrix.commit_native_debit(planned, TRIP, observed)
        self.assertIs(native_matrix.commit_native_debit(paid, TRIP, observed), paid)
        self.assertIs(self.begin(paid, intent), paid)
        arrived = native_matrix.arrive(paid, TRIP, DEAD_BRIDGE)
        self.assertIs(self.begin(arrived, intent), arrived)

    def test_native_proof_does_not_invent_a_cost_or_drop_stock_canisters(self):
        origin = self.setup_anchor()
        invalid = [dict(proof(), nominal_cost=50), dict(proof(), charged=74),
                   dict(proof(), after={"remainder": 0.625, "canisters": {FULL: {"ammo": 15, "value": 200}}}),
                   dict(proof(), after=eather(0.625, 0, 200, 15, 10)),
                   dict(proof(), after=eather(1, 15, 200))]
        for debit in invalid:
            with self.subTest(debit=debit):
                with self.assertRaises(ValueError):
                    self.begin(origin, debit)
        exact_noop = dict(proof(), charged=0, before=eather(0, 80, 1000), after=eather(0.0, 80, 1000))
        active = self.begin(origin, exact_noop)
        self.assertEqual(native_matrix.debit_status(active, TRIP, exact_noop["after"]), "after")
        self.assertEqual(native_matrix.pending(native_matrix.commit_debit(active, TRIP, exact_noop["after"]))["phase"],
                         "debited")


class ResidentMatrixTests(unittest.IsolatedAsyncioTestCase):
    def setup_seat(self, destination=CROSSROADS):
        scope = "a" * 32
        level = CROSSROADS.rsplit("/", 1)[-1]
        pawn = f"Player_FP_C {CROSSROADS}.{level}:PersistentLevel.Player_FP_C_6"
        state = party.new_party()
        party.add_player(state, "host")
        state = native_matrix.record(state, CUBE, destination, [12, 34, 56], [0, 90, 0])
        game = {"state": "hosting", "map": CROSSROADS, "sequence": 1, "pawns": {"local": {"name": pawn}},
                "save_scope": scope}
        host = SimpleNamespace(last_game=game, native_profile=SimpleNamespace(id=scope), native_zones=True,
                               resident_native_host=True, matrix_supported=True, party=state, zone_epoch="visit",
                               transitioning=False, stopping=False, native_checkpoint_unsafe=False,
                               resident_matrix_mutating=None, item_travel_pending=lambda: False,
                               travel_refusal=Mock(return_value=None), roles=lambda: {"host": "host"},
                               checkpoint_native=AsyncMock(return_value=13), control=SimpleNamespace(event=Mock()))
        bridge = SimpleNamespace(snapshot=Mock(return_value=game), command=AsyncMock())
        return host, bridge, native_matrix.MatrixRequest(1, CROSSROADS, pawn, CUBE, "activate")

    async def test_record_reads_the_native_pose_and_changes_only_memory(self):
        host, bridge, request = self.setup_seat()
        bridge.command.return_value = {"anchor": {"position": [45, 25, 70], "rotation": [0, 40, 0]}}
        host.settle_checkpoint_reports = AsyncMock(return_value=False)
        relay = object()
        blocked = await matrix_service.activate(host, bridge, relay, request)
        self.assertEqual(blocked, {"ok": False, "error": "native_departure_reports_pending"})
        bridge.command.assert_not_awaited()
        host.checkpoint_native.assert_not_awaited()
        host.settle_checkpoint_reports.assert_awaited_once_with(bridge, relay, {"host": "host"}, kind="matrix")

        request = native_matrix.MatrixRequest(1, CROSSROADS, request.pawn, CUBE, "record")
        result = await matrix_service.activate(host, bridge, relay, request)
        host.settle_checkpoint_reports.assert_awaited_once()
        self.assertEqual(result["anchor"]["position"], [45, 25, 70])
        bridge.command.assert_awaited_once_with(native_matrix.STOCK_COMMAND, host.native_profile.id,
            CROSSROADS, request.pawn, "record", CUBE, "-", timeout=4, update_status=False, catalog_body=None)
        host.checkpoint_native.assert_not_awaited()

    async def test_cross_map_handoff_uses_the_exact_paid_trip_before_departure(self):
        host, bridge, request = self.setup_seat(DEAD_BRIDGE)
        anchor = native_matrix.anchor(host.party, CUBE)
        charge = proof()
        bridge.command.side_effect = [
            {"anchor": anchor},
            {"eather": {"before": charge["before"]},
             "quote": {"nominal_cost": 100, "charged": 75, "available": 121, "after_remainder": .625}},
            {"anchor": anchor},
            {"charge": {"nominal_cost": 100, "charged": 75},
             "eather": {"before": charge["before"], "after": charge["after"]}},
        ]
        async def depart(inbox, transport, destination, entrance, roles, *, matrix_plan):
            self.assertEqual((inbox, transport, destination, entrance, roles),
                             (bridge, None, DEAD_BRIDGE, "Matrix", {"host": "host"}))
            self.assertEqual(matrix_plan, native_matrix.pending(host.party))
            self.assertEqual(matrix_plan["phase"], "debited")
            self.assertEqual(matrix_plan["debit"], charge)
            self.assertEqual(host._resident_travel_source, (host.zone_epoch, CROSSROADS))
            return {"ok": True, "map": destination}

        host.switch_zone = AsyncMock(side_effect=depart)
        result = await matrix_service.activate(host, bridge, None, request)
        self.assertEqual(result, {"ok": True, "map": DEAD_BRIDGE})
        host.switch_zone.assert_awaited_once()
        host.checkpoint_native.assert_awaited_once()
        first = bridge.command.await_args_list[0]
        self.assertEqual(first.kwargs["catalog_body"].splitlines()[0].decode(), DEAD_BRIDGE)
        self.assertIsNone(host._resident_travel_source)

    def test_destination_matrix_receipt_requires_trip_and_exact_anchor(self):
        host, _, _ = self.setup_seat(DEAD_BRIDGE)
        anchor = native_matrix.anchor(host.party, CUBE)
        trip = {"id": TRIP, "destination": DEAD_BRIDGE}
        arrival = {"state": "hosting", "map": DEAD_BRIDGE, native_matrix.STOCK_ARRIVAL: TRIP,
                   "native_authored_arrival": {"destination": DEAD_BRIDGE, "actor": "Matrix", "placement": "matrix",
                                               "location": [14, 34, 81]}}
        native_matrix.verify_stock_arrival(arrival, trip, anchor)
        with self.assertRaisesRegex(RuntimeError, "exact Matrix trip"):
            native_matrix.verify_stock_arrival(arrival, dict(trip, id=SECOND_TRIP), anchor)
        arrival["native_authored_arrival"]["location"] = [15, 34, 81]
        with self.assertRaisesRegex(RuntimeError, "stock Matrix anchor position"):
            native_matrix.verify_stock_arrival(arrival, trip, anchor)

    async def test_stock_quote_and_charge_are_verified_before_warp(self):
        host, bridge, request = self.setup_seat()
        anchor = native_matrix.anchor(host.party, CUBE)
        charge = proof()
        bridge.command.side_effect = [
            {"anchor": anchor},
            {"eather": {"before": charge["before"]},
             "quote": {"nominal_cost": 100, "charged": 75, "available": 121, "after_remainder": .625}},
            {"anchor": anchor},
            {"charge": {"nominal_cost": 100, "charged": 75},
             "eather": {"before": charge["before"], "after": charge["after"]}},
            {"anchor": anchor},
        ]
        result = await matrix_service.activate(host, bridge, None, request)
        self.assertTrue(result["ok"], result)
        calls = bridge.command.await_args_list
        self.assertEqual([call.args[4] for call in calls], ["place-check", "qualify", "place-check", "charge", "place"])
        ids = [call.args[6] for call in calls if call.args[4] != "qualify"]
        self.assertEqual(len(set(ids)), 1)
        self.assertEqual(calls[3].kwargs["catalog_body"], native_matrix.stock_body(charge["before"], charge=75))
        candidates = [call.args[1] for call in host.checkpoint_native.await_args_list]
        self.assertEqual([native_matrix.pending(candidate)["phase"] for candidate in candidates[:2]], ["planned", "debited"])
        self.assertIs(host.party, candidates[2])
        self.assertIsNone(native_matrix.pending(host.party))
        self.assertFalse(host.native_checkpoint_unsafe)

    async def test_charge_timeout_reuses_the_exact_trip_and_stays_hosting(self):
        fixture, bridge, request = self.setup_seat()
        host = object.__new__(Host)
        vars(host).update(vars(fixture))
        host.last_game[NATIVE_RESIDENT_HOST_STATUS] = True
        host.wire_board_enabled = False
        host.control.requests = Mock(return_value=[("checkpoint", {"action": "checkpoint"})])
        host.control.respond = Mock()
        host.observe = AsyncMock()
        host.publish_host_status = Mock()
        bridge.process = SimpleNamespace(poll=Mock(return_value=None))
        bridge.resident_transport_requests = Mock(return_value=[])
        anchor = native_matrix.anchor(host.party, CUBE)
        charge = proof()
        bridge.command.side_effect = [
            {"anchor": anchor},
            {"eather": {"before": charge["before"]},
             "quote": {"nominal_cost": 100, "charged": 75, "available": 121, "after_remainder": .625}},
            {"anchor": anchor}, TimeoutError("lost acknowledgement"),
            {"anchor": anchor},
            {"charge": {"nominal_cost": 100, "charged": 75},
             "eather": {"before": charge["before"], "after": charge["after"]}},
            {"anchor": anchor},
        ]
        pending = await matrix_service.activate(host, bridge, None, request)
        self.assertTrue(pending["pending"], pending)
        self.assertTrue(host.native_checkpoint_unsafe)
        self.assertFalse(host.stopping)
        host._resident_transport_retry_at = time.monotonic() + 2
        checkpoint_count = host.checkpoint_native.await_count

        async def advance_retry(_seconds):
            self.assertEqual(bridge.wait_for_interaction.await_count, 1)
            self.assertTrue(host.native_checkpoint_unsafe)
            self.assertFalse(host.stopping)
            self.assertEqual(host.checkpoint_native.await_count, checkpoint_count)
            host._resident_transport_retry_at = 0

        async def recover(inbox, transport):
            await Host.service_resident_transport(host, inbox, transport)
            if native_matrix.pending(host.party) is None:
                self.assertFalse(host.stopping)
                host.stopping = True

        bridge.wait_for_interaction = AsyncMock(side_effect=advance_retry)
        host.service_resident_transport = recover
        await Host.run_resident_host(host, bridge, None)
        self.assertIsNone(native_matrix.pending(host.party))
        bridge.wait_for_interaction.assert_awaited_once_with(.25)
        self.assertIn((("checkpoint", False), {"error": "native_transaction_busy"}),
                      host.control.respond.call_args_list)
        attempts = [call for call in bridge.command.await_args_list if call.args[4] == "charge"]
        self.assertEqual(len(attempts), 2)
        self.assertEqual(attempts[0], attempts[1])
        self.assertFalse(host.native_checkpoint_unsafe)

    def test_native_report_identifies_exact_pose_trip_and_stock_rows(self):
        _, _, request = self.setup_seat()
        fields = ("a" * 32, native_matrix.STOCK_COMMAND, "b" * 32, CROSSROADS, request.pawn, "place-check", CUBE, TRIP)
        header = (native_matrix.STOCK_COMMAND + "-reply", "1", fields[0], *fields[2:], "accepted", "place_ready")
        raw = "\t".join(header) + "\nnative-matrix-anchor\t12\t34\t56\t0\t90\t0\n"
        result = native_matrix.parse_stock_reply(raw, fields)
        self.assertEqual(result["anchor"]["position"], [12, 34, 56])
        with self.assertRaisesRegex(RuntimeError, "exact host request"):
            native_matrix.parse_stock_reply(raw.replace(TRIP, SECOND_TRIP), fields)
        with self.assertRaisesRegex(RuntimeError, "omitted its stock proof"):
            native_matrix.parse_stock_reply("\t".join(header) + "\n", fields)

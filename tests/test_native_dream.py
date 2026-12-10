import json
import unittest
from types import SimpleNamespace
from unittest.mock import AsyncMock, Mock, patch

from tools.silverfish import native_blue, native_dream, party
from tools.silverfish.local_bridge import LocalCommandReplyUnavailable
from tools.silverfish.runtime import NATIVE_RESIDENT_HOST_STATUS
from tools.silverfish.service import Host
from tools.silverfish.travel import (
    BLACK_OCEAN, CROSSROADS, DEAD_BRIDGE, EXCHANGE, NOTHING, OBSERVATORY, PYROCLAST, SLATE, THE_ROOK,
)


class ResidentStardustRetryTests(unittest.IsolatedAsyncioTestCase):
    async def test_verified_black_stone_retries_its_checkpoint_after_reply_loss(self):
        host = object.__new__(Host)
        host.party = native_dream.arrived(native_dream.effects_applied(native_dream.begin(
            party.new_party(), "AB" * 16, 1, "", OBSERVATORY, "", kind="fruiting-stardust", tarot="Tarot_BlackStag")), 100)
        trip = native_dream.visit(host.party)
        pawn, guid, scope = "black-ocean-host", "CD" * 16, "1" * 32
        host.last_game = {"state": "hosting", "map": BLACK_OCEAN, "save_scope": scope,
                          "pawns": {"local": {"name": pawn}}, NATIVE_RESIDENT_HOST_STATUS: True,
                          "native_black_stone": {"map": BLACK_OCEAN, "pawn": pawn, "guid": guid,
                                                 "entry": "stock_f", "status": "pickup_taken"},
                          "native_dream_isolation": {"map": BLACK_OCEAN, "state": "ready", "early_requested": False,
                                                     "actor": native_dream.PROFILES[BLACK_OCEAN].actor}}
        host.control = SimpleNamespace(event=Mock(), requests=Mock(return_value=[("checkpoint", {"action": "checkpoint"})]),
                                       respond=Mock())
        host.stopping = host.transitioning = host.native_checkpoint_unsafe = False
        host.zone_epoch = "e" * 32
        host.resident_matrix_mutating = host.resident_dream_uncommitted = host.resident_black_stone_checkpoint = None
        host.checkpoint_native = AsyncMock(side_effect=[LocalCommandReplyUnavailable("lost capture reply"), 12])
        bridge = SimpleNamespace(resident_transport_requests=Mock(return_value=[]))
        clock = SimpleNamespace(time=Mock(return_value=110.), monotonic=Mock(return_value=10.))

        with patch("tools.silverfish.service.time", clock):
            await host.service_resident_transport(bridge, None)
            await host.service_requests(bridge, None)
            self.assertTrue(host.native_checkpoint_unsafe)
            self.assertFalse(host.stopping)
            self.assertNotIn("native_black_stone_pickup", host.party)
            host.control.respond.assert_called_once_with("checkpoint", False, error="native_transaction_busy")

            # A missing observation during the retry leaves the original receipt available.
            host.last_game.pop("native_black_stone")
            host.last_game["save_scope"] = "2" * 32
            clock.monotonic.return_value = 12.
            clock.time.return_value = 111.
            await host.service_resident_transport(bridge, None)
            self.assertFalse(host._resident_transport_owns_checkpoint())
            self.assertEqual(host.checkpoint_native.await_count, 1)

            host.last_game["save_scope"] = scope
            await host.service_resident_transport(bridge, None)
            await host.service_resident_transport(bridge, None)

        expected = {"visit_id": trip["id"], "guid": guid, "entry": "stock_f"}
        self.assertEqual(host.party["native_black_stone_pickup"], expected)
        self.assertEqual(native_dream.visit(host.party)["deadline"], 110.)
        self.assertEqual(host.checkpoint_native.await_count, 2)
        self.assertEqual(host.checkpoint_native.await_args_list[0], host.checkpoint_native.await_args_list[1])
        self.assertIsNone(host.resident_black_stone_checkpoint)
        self.assertFalse(host.native_checkpoint_unsafe or host.stopping)

    async def test_only_the_settling_dream_can_retry_under_its_checkpoint_guard(self):
        host = object.__new__(Host)
        host.party = native_dream.begin(party.new_party(), "AB" * 16, 1, "", OBSERVATORY, "")
        party.add_player(host.party, "host")
        trip = native_dream.visit(host.party)
        host.last_game = {"state": "hosting", "map": CROSSROADS, NATIVE_RESIDENT_HOST_STATUS: True}
        host.control = SimpleNamespace(event=Mock(), requests=Mock(return_value=[("checkpoint", {"action": "checkpoint"})]),
                                       respond=Mock())
        host.stopping = host.transitioning = False
        host.zone_epoch = "e" * 32
        host.roles = Mock(return_value={"host": "host"})
        host.travel_refusal = Mock(return_value=None)
        host.native_checkpoint_unsafe = True
        host.resident_matrix_mutating = None
        host.resident_dream_uncommitted = "unrelated"
        host.depart_dream = AsyncMock(return_value={"ok": False, "error": "effects_reply_pending", "pending": True})
        host.checkpoint_native = AsyncMock()
        bridge = SimpleNamespace(resident_transport_requests=Mock(return_value=[]))
        await Host.service_resident_transport(host, bridge, None)
        host.depart_dream.assert_not_called()

        host.resident_dream_uncommitted = trip["id"]
        await Host.service_resident_transport(host, bridge, None)
        host.depart_dream.assert_awaited_once_with(bridge, None, recovery=True)
        await Host.service_requests(host, bridge, None)
        self.assertFalse(host.stopping or host.transitioning)
        self.assertIsNone(host._resident_travel_source)
        self.assertTrue(host.native_checkpoint_unsafe)
        host.control.respond.assert_called_once_with("checkpoint", False, error="native_transaction_busy")
        host.checkpoint_native.assert_not_awaited()
        self.assertEqual(native_dream.visit(host.party), trip)

        # The pending visit cannot hold the guard once the native host is in a different world.
        host.last_game["map"] = OBSERVATORY
        await Host.service_requests(host, bridge, None)
        self.assertTrue(host.stopping)
        host.control.respond.assert_called_with("checkpoint", False, error="native_checkpoint_unsafe")
        host.checkpoint_native.assert_not_awaited()

    async def test_unverified_stock_effects_still_require_the_last_safe_checkpoint(self):
        host = object.__new__(Host)
        host.party = native_dream.begin(party.new_party(), "AB" * 16, 1, "", OBSERVATORY, "")
        host.last_game = {"state": "hosting", "map": CROSSROADS, NATIVE_RESIDENT_HOST_STATUS: True}
        host.smg_holds = None
        host.stopping = False
        host.stardust_operation = AsyncMock(return_value=(host.last_game, {"quantity": 0, "state": "removed"}))
        host.commit_dream_effects = AsyncMock(side_effect=RuntimeError("mutation_unverified_native_dream_effects"))
        host.switch_zone = AsyncMock()

        with self.assertRaisesRegex(RuntimeError, "mutation_unverified_native_dream_effects"):
            await Host.depart_dream(host, object(), None, recovery=False)
        self.assertTrue(host.native_checkpoint_unsafe and host.stopping)
        self.assertFalse(host.resident_dream_presenting)
        host.switch_zone.assert_not_awaited()


class StardustVisitTests(unittest.TestCase):
    def test_wipe_during_follow_on_only_receipts_a_committed_debit(self):
        source = native_dream.begin(party.new_party(), "AB" * 16, 3, native_dream.STOCK_PAYLOAD, OBSERVATORY, "")
        visiting = native_dream.arrived(native_dream.effects_applied(source), 100)
        pending = native_dream.begin(visiting, "AB" * 16, 2, native_dream.STOCK_PAYLOAD, OBSERVATORY, "", source=EXCHANGE)
        self.assertIs(native_dream.finish_after_wipe(pending, THE_ROOK, OBSERVATORY), pending)
        unpaid = native_dream.finish_after_wipe(pending, EXCHANGE, OBSERVATORY)
        self.assertIsNone(native_dream.visit(unpaid))
        self.assertNotIn("last_stardust_visit", unpaid)
        paid = native_dream.finish_after_wipe(native_dream.effects_applied(pending), EXCHANGE, OBSERVATORY)
        self.assertIsNone(native_dream.visit(paid))
        self.assertEqual(paid["last_stardust_visit"]["remaining"], 1)

    def test_committed_stack_visit_timing_and_early_return_are_durable(self):
        original = party.new_party()
        guid = "AB" * 16
        charged = native_dream.begin(original, guid, 2, native_dream.STOCK_PAYLOAD, OBSERVATORY, "")
        self.assertIsNone(native_dream.visit(original))
        trip = native_dream.visit(charged)
        self.assertEqual(trip["phase"], "departing")
        self.assertIsNone(trip["deadline"])
        with self.assertRaisesRegex(ValueError, "visit_in_progress"):
            native_dream.begin(charged, guid, 2, native_dream.STOCK_PAYLOAD, OBSERVATORY, "")

        with self.assertRaisesRegex(ValueError, "commit its effects"):
            native_dream.arrived(charged, 100)
        committed = native_dream.effects_applied(charged)
        with self.assertRaisesRegex(ValueError, "must be pending"):
            native_dream.effects_applied(committed)
        active = native_dream.arrived(committed, 100)
        self.assertFalse(native_dream.return_due(active, 195.99))
        self.assertTrue(native_dream.return_due(active, 196))
        accelerated = native_dream.accelerate(active, 150)
        self.assertEqual(native_dream.visit(active)["deadline"], 193)
        self.assertIs(native_dream.accelerate(accelerated, 151), accelerated)
        self.assertFalse(native_dream.return_due(accelerated, 152.99))
        self.assertTrue(native_dream.return_due(accelerated, 153))

        returning = native_dream.returning(accelerated)
        self.assertTrue(native_dream.return_due(returning, 100))
        returned = native_dream.finished(returning)
        self.assertIsNone(native_dream.visit(returned))
        self.assertEqual(returned["last_stardust_visit"], {
            "id": trip["id"], "guid": guid, "remaining": 1, "return_map": OBSERVATORY,
        })

    def test_stack_recovery_requires_qualified_metadata(self):
        with self.assertRaisesRegex(ValueError, "Invalid saved Stardust visit"):
            native_dream.begin(party.new_party(), "AB" * 16, 2, "", OBSERVATORY, "")

    def test_fruiting_duration_and_route_are_typed(self):
        for flag, destination, expected in (("Tarot_Rook", THE_ROOK, 463), ("Tarot_Obelisk", PYROCLAST, 643)):
            with self.subTest(flag=flag):
                charged = native_dream.begin(party.new_party(), "AB" * 16, 2, "stock-fruiting-default-v1",
                                             OBSERVATORY, "", source=DEAD_BRIDGE, kind="fruiting-stardust", tarot=flag)
                active = native_dream.arrived(native_dream.effects_applied(charged), 100)
                self.assertEqual(native_dream.visit(active)["destination"], destination)
                self.assertEqual(native_dream.visit(active)["deadline"], expected)
        with self.assertRaisesRegex(ValueError, "Invalid saved Stardust visit"):
            native_dream.begin(party.new_party(), "AB" * 16, 2, native_dream.STOCK_PAYLOAD, OBSERVATORY, "",
                               kind="fruiting-stardust", tarot="Tarot_Rook")
        with self.assertRaisesRegex(ValueError, "Invalid saved Stardust visit"):
            native_dream.begin(party.new_party(), "AB" * 16, 2, native_dream.STOCK_PAYLOAD, OBSERVATORY, "",
                               tarot="Tarot_Nothing")

    def test_stock_level_script_timers_and_fades(self):
        for flag, destination, deadline in (("Tarot_Night", SLATE, 280), ("Tarot_BlackStag", BLACK_OCEAN, 260)):
            with self.subTest(flag=flag):
                committed = native_dream.begin(party.new_party(), "AB" * 16, 1, "", OBSERVATORY, "",
                                               kind="fruiting-stardust", tarot=flag)
                active = native_dream.arrived(native_dream.effects_applied(committed), 100)
                self.assertEqual(native_dream.visit(active)["destination"], destination)
                self.assertEqual(native_dream.visit(active)["deadline"], deadline)
                self.assertFalse(native_dream.return_due(active, deadline + 1.99))
                self.assertTrue(native_dream.return_due(active, deadline + 2))

    def test_stock_next_dream_and_tarot_priority(self):
        for source, destination in ((CROSSROADS, EXCHANGE), (EXCHANGE, THE_ROOK), (THE_ROOK, PYROCLAST),
                                    (PYROCLAST, SLATE), (SLATE, BLACK_OCEAN), (BLACK_OCEAN, NOTHING)):
            with self.subTest(source=source):
                self.assertEqual(native_dream.destination_for(source, ""), destination)
        self.assertEqual(native_dream.destination_for(EXCHANGE, "Tarot_Obelisk"), PYROCLAST)
        self.assertEqual(native_dream.destination_for(BLACK_OCEAN, "Tarot_Rook"), THE_ROOK)
        self.assertIsNone(native_dream.destination_for(THE_ROOK, "Tarot_Rook"))
        self.assertIsNone(native_dream.destination_for(NOTHING, ""))
        self.assertIsNone(native_dream.destination_for(BLACK_OCEAN, "Tarot_Nothing"))
        self.assertIsNone(native_dream.destination_for("unsupported", "Tarot_Rook"))
        self.assertIsNone(native_dream.destination_for(EXCHANGE, None))

    def test_follow_on_chain_preserves_original_bed_and_latest_debit_on_reload(self):
        guid = "AB" * 16
        bed = native_blue.BED_IDS[DEAD_BRIDGE]
        current = native_dream.begin(party.new_party(), guid, 6, native_dream.STOCK_PAYLOAD, DEAD_BRIDGE, bed)
        previous_id = native_dream.visit(current)["id"]
        current = native_dream.arrived(native_dream.effects_applied(current), 20)
        steps = ((EXCHANGE, THE_ROOK, 5, 50, 233), (THE_ROOK, PYROCLAST, 4, 65, 338),
                 (PYROCLAST, SLATE, 3, 78, 168), (SLATE, BLACK_OCEAN, 2, 83, 243),
                 (BLACK_OCEAN, NOTHING, 1, 90, None))
        for source, destination, quantity, now, deadline in steps:
            with self.subTest(source=source):
                latest = native_dream.begin(current, guid, quantity, native_dream.STOCK_PAYLOAD,
                                            OBSERVATORY, "", source=source)
                self.assertEqual(native_dream.visit(current)["id"], previous_id)
                latest = json.loads(json.dumps(latest))
                departing = native_dream.visit(latest)
                self.assertNotEqual(departing["id"], previous_id)
                self.assertEqual(departing["source"], source)
                self.assertEqual(departing["destination"], destination)
                self.assertEqual(departing["before"], quantity)
                self.assertEqual(departing["effects"], "pending")
                self.assertIsNone(departing["deadline"])
                self.assertEqual((departing["return_map"], departing["return_bed"]), (DEAD_BRIDGE, bed))
                with self.assertRaisesRegex(ValueError, "commit its effects"):
                    native_dream.arrived(latest, now)
                current = native_dream.arrived(native_dream.effects_applied(latest), now)
                self.assertEqual(native_dream.visit(current)["deadline"], deadline)
                previous_id = departing["id"]
        with self.assertRaisesRegex(ValueError, "Invalid saved Stardust visit"):
            native_dream.begin(current, guid, 1, "", OBSERVATORY, "", source=NOTHING)
        self.assertFalse(native_dream.return_due(current, 100_000))
        self.assertTrue(native_dream.return_due(native_dream.returning(current), 100_000))
        returned = native_dream.finished(native_dream.returning(current))
        self.assertEqual(returned["last_stardust_visit"], {
            "id": previous_id, "guid": guid, "remaining": 0, "return_map": DEAD_BRIDGE,
        })

    def test_follow_on_requires_the_active_arrival_and_a_guarded_distinct_destination(self):
        guid = "AB" * 16
        with self.assertRaisesRegex(ValueError, "stardust_visit_missing"):
            native_dream.begin(party.new_party(), guid, 1, "", OBSERVATORY, "", source=EXCHANGE)
        first = native_dream.begin(party.new_party(), guid, 1, "", OBSERVATORY, "", tarot="Tarot_Rook")
        with self.assertRaisesRegex(ValueError, "stardust_visit_in_progress"):
            native_dream.begin(first, guid, 1, "", OBSERVATORY, "", source=THE_ROOK)
        visiting = native_dream.arrived(native_dream.effects_applied(first), 100)
        with self.assertRaisesRegex(ValueError, "stardust_visit_in_progress"):
            native_dream.begin(visiting, guid, 1, "", OBSERVATORY, "", source=EXCHANGE)
        with self.assertRaisesRegex(ValueError, "Invalid saved Stardust visit"):
            native_dream.begin(visiting, guid, 1, "", OBSERVATORY, "", source=THE_ROOK, tarot="Tarot_Rook")
        returning = native_dream.returning(visiting)
        with self.assertRaisesRegex(ValueError, "stardust_visit_in_progress"):
            native_dream.begin(returning, guid, 1, "", OBSERVATORY, "", source=THE_ROOK)
        next_trip = native_dream.begin(visiting, guid, 1, "", OBSERVATORY, "", source=THE_ROOK, tarot="Tarot_Night")
        self.assertEqual(native_dream.visit(next_trip)["destination"], SLATE)
        invalid_route = party.load_party(next_trip)
        invalid_route["stardust_visit"]["destination"] = PYROCLAST
        with self.assertRaisesRegex(ValueError, "Invalid saved Stardust visit"):
            native_dream.visit(invalid_route)

    def test_departure_and_visit_reject_invalid_times(self):
        departure = native_dream.begin(party.new_party(), "AB" * 16, 1, "", OBSERVATORY, "")
        committed = native_dream.effects_applied(departure)
        visiting = native_dream.arrived(committed, 100)
        for value in (float("nan"), float("inf"), True, -1, 10 ** 400):
            with self.subTest(time=value):
                with self.assertRaisesRegex(ValueError, "Invalid Stardust arrival time"):
                    native_dream.arrived(committed, value)
                with self.assertRaisesRegex(ValueError, "Invalid Stardust acceleration time"):
                    native_dream.accelerate(visiting, value)
                with self.assertRaisesRegex(ValueError, "Invalid Stardust return time"):
                    native_dream.return_due(visiting, value)
                invalid_deadline = party.load_party(visiting)
                invalid_deadline["stardust_visit"]["deadline"] = value
                with self.assertRaisesRegex(ValueError, "Invalid saved Stardust visit"):
                    native_dream.visit(invalid_deadline)

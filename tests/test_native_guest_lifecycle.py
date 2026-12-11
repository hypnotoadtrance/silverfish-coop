import time
import unittest
import uuid
from pathlib import Path
from tempfile import TemporaryDirectory
from types import SimpleNamespace
from unittest.mock import AsyncMock, Mock, call, patch

from tests.test_party_members import connection, snapshot
from tools.silverfish import native_host_save, native_resident_wipe, native_trade_screen, party, runtime
from tools.silverfish.campaign import CampaignStore
from tools.silverfish.local_bridge import LocalCommandNotSubmitted, LocalCommandReplyUnavailable
from tools.silverfish.multi_host import MultiHost
from tools.silverfish.native_roster import Assignment
from tools.silverfish.service import PROTOCOL, Client, Host
from tools.silverfish.travel import CROSSROADS, OBSERVATORY


class LegacyGuestWipeRosterTests(unittest.IsolatedAsyncioTestCase):
    async def test_entered_guest_stays_in_wipe_roster_without_a_stock_pawn(self):
        def frame(sequence, connection=None):
            pawns = {"local": {"name": "Host pawn", "health": 250, "location": [0, 0, 0]}}
            rows = []
            state = {"mode": "host", "state": "hosting", "map": CROSSROADS, "server_connection": False,
                     "sequence": sequence, "remote_clients": int(connection is not None), "pawns": pawns,
                     "native_roster": {"state": "qualified", "driver": "d1",
                                       "count": int(connection is not None), "connections": rows}}
            if connection:
                name, controller = f"Player_FP_C Guest_{connection}", f"PlayerControler_FP_C Guest_{connection}"
                rows.append({"state": "ready", "id": connection, "connection": f"IpConnection Guest_{connection}",
                             "pawn": name, "controller": controller})
                pawns["guest"] = {"name": name, "controller": controller, "health": 40, "location": [100, 0, 0]}
                state["native_guest_save"] = {"state": "bound", "pawn": name}
            return state

        directory = Path(self.enterContext(TemporaryDirectory()))
        store = self.enterContext(CampaignStore(directory))
        invite = dict(store.issue_invitation("Guest", "Scout"), protocol_version=PROTOCOL, game_build="build")
        guest, character = invite["guest_id"], invite["character_id"]
        host = Host(store, Mock(), "build", None, "127.0.0.1", 0, False, None,
                    native_backend="cpp", native_events=True, native_guest=True, authored_zones=True,
                    verify_native_roster=True)
        host.last_game = frame(1)
        host.checkpoint = Mock(return_value=1)
        host.checkpoint_native = AsyncMock(return_value=2)
        bridge = Mock()
        transport = Mock()
        self.assertTrue(host.admit(invite)["accepted"])
        self.assertEqual(host.roles(), {"host": "host"})

        bridge.snapshot.return_value = frame(2, "c1")
        await host.observe(bridge, transport)
        self.assertEqual(host.role_pawn("guest"), ("guest", None))
        self.assertEqual(host.act("host", uuid.uuid4().hex, "native-down", "host", 1000)["effect"], "downed")

        bridge.snapshot.return_value = frame(3)
        await host.observe(bridge, transport)
        self.assertIsNone(host.guest_pawn)
        roles = {"host": "host", "guest": character}
        self.assertEqual(host.roles(), roles)
        self.assertEqual(host.travel_refusal(OBSERVATORY, roles), {
            "ok": False, "error": "travel_blocked", "blockers": [{"id": character, "reason": "missing_pawn"}],
        })
        host.last_game = frame(3, "c2")
        self.assertNotIn(character, host.authoritative_pawns(roles))
        self.assertEqual(host.native_recipients(), {})
        host.last_game = frame(3)
        await host.settle_wipe(bridge, transport)
        self.assertTrue(host.party["players"]["host"]["downed"])
        self.assertIsNone(host.party["wipe"])
        host.checkpoint_native.assert_not_awaited()

        lease = host.guest["lease_id"]
        host.disconnected(guest)
        self.assertEqual(host.roles(), roles)
        self.assertTrue(host.admit(invite)["resumed"])
        self.assertEqual(host.guest["lease_id"], lease)
        self.assertEqual(host.roles(), roles)
        bridge.snapshot.return_value = frame(4, "c2")
        await host.observe(bridge, transport)
        self.assertEqual(host.authoritative_pawns(roles)[character]["health"], 40)
        self.assertIsNone(host.travel_refusal(OBSERVATORY, roles))

        host.confirmed_guest_leaves.add(guest)
        host.disconnected(guest)
        self.assertEqual(host.roles(), {"host": "host"})
        await host.settle_wipe(bridge, transport)
        host.checkpoint_native.assert_awaited_once()


class GuestReturnSnapshotTests(unittest.TestCase):
    def test_cleared_reservation_keeps_bound_guest_joining_during_attachment(self):
        host = object.__new__(MultiHost)
        first = SimpleNamespace(binding=None, disconnected_at=None, ready=False)
        second = SimpleNamespace(binding=None, disconnected_at=None, ready=False)
        host.members = {"first": first, "second": second}
        host.returning_guests = ["first", "second"]
        host.enrollment = SimpleNamespace(pending=SimpleNamespace(guest_id="first", id=7))
        host.return_waiting = 7
        host.handshake_census_floor = None
        host.transitioning = False
        host.party = party.new_party()
        with patch.object(Host, "snapshot_for_guest", side_effect=lambda *_: {"travel_in_progress": False}):
            self.assertEqual(host.snapshot_for_guest("first", "guest"), {
                "travel_in_progress": False, "native_return_reservation": 7, "native_return_retry_allowed": True,
            })
            self.assertEqual(host.snapshot_for_guest("second", "guest2"), {"travel_in_progress": True})

            first.binding = object()
            host.enrollment.pending = None
            self.assertEqual(host.snapshot_for_guest("first", "guest"), {"travel_in_progress": False})
            self.assertEqual(host.snapshot_for_guest("second", "guest2"), {"travel_in_progress": True})

            host.enrollment.pending = SimpleNamespace(guest_id="second", id=8)
            self.assertEqual(host.snapshot_for_guest("first", "guest"), {"travel_in_progress": False})
            self.assertEqual(host.snapshot_for_guest("second", "guest2"), {
                "travel_in_progress": False, "native_return_reservation": 8, "native_return_retry_allowed": False,
            })
            host.transitioning = True
            self.assertEqual(host.snapshot_for_guest("first", "guest"), {"travel_in_progress": True})


class GuestExpiryTests(unittest.IsolatedAsyncioTestCase):
    async def test_joining_pawn_restart_retries_only_when_the_game_never_claimed_it(self):
        joining = connection(1)
        pair = joining["connection"], joining["controller"]
        result = SimpleNamespace(reservation=SimpleNamespace(id=1, guest_id="scout"), joining=pair)
        game = {"state": "hosting", "map": OBSERVATORY, "native_roster_spawn_ready": True}
        proof = dict(game, native_roster_spawn=dict(joining, map=OBSERVATORY))
        transport = Mock(connected=Mock(return_value=True))
        for failure in (LocalCommandNotSubmitted("game did not claim restart"),
                        LocalCommandReplyUnavailable("restart may have happened")):
            with self.subTest(failure=failure):
                host = SimpleNamespace(native_zones=True, native_guest=True, transitioning=False, stopping=False,
                                       party=party.new_party(), control=Mock(), last_game=game, last_seen=0,
                                       native_restart_candidate=(1, pair, time.monotonic() - 3), native_restart_attempted=None)
                bridge = Mock(command=AsyncMock(side_effect=[failure, proof]))
                self.assertFalse(await Host.recover_joining_pawn(host, bridge, transport, result))
                self.assertFalse(await Host.recover_joining_pawn(host, bridge, transport, result))
                self.assertEqual(bridge.command.await_count, 1)
                host.native_restart_candidate = (1, pair, time.monotonic() - 3)
                recovered = await Host.recover_joining_pawn(host, bridge, transport, result)
                if isinstance(failure, LocalCommandNotSubmitted):
                    self.assertTrue(recovered)
                    self.assertEqual(bridge.command.await_args_list, [call("native-roster-restart-player", *pair, timeout=4)] * 2)
                    self.assertIs(host.last_game, proof)
                else:
                    self.assertFalse(recovered)
                    bridge.command.assert_awaited_once()
                    self.assertIs(host.last_game, game)

    async def test_unclaimed_native_guest_bind_recovers_on_the_same_admitted_lease(self):
        directory = Path(self.enterContext(TemporaryDirectory()))
        store = self.enterContext(CampaignStore(directory))
        invites = [dict(store.issue_invitation(name, name), protocol_version=PROTOCOL, game_build="build")
                   for name in ("Scout", "Cook")]
        host = MultiHost(store, Mock(), "build", None, "127.0.0.1", 0, False, None,
                         native_backend="cpp", native_events=True, native_guest=True, authored_zones=True,
                         verify_native_roster=True, persist_native_guest=True, native_profile=directory, max_guests=2)
        first, second = map(connection, (1, 2))

        def frame(sequence, *rows):
            result = snapshot(sequence, *rows, map_name=OBSERVATORY)
            result[runtime.NATIVE_RESIDENT_HOST_STATUS] = True
            result["native_guest_save_members"] = {row["pawn"]: {"state": "bound", "pawn": row["pawn"]} for row in rows[:1]}
            return result

        host.observe_host_frame(frame(1))
        self.assertTrue(host.admit(invites[0])["accepted"])
        host.observe_host_frame(frame(2, first))
        binding = host.members.observe(host.last_game).assignment
        host.members.mark_ready(invites[0]["guest_id"], binding)
        self.assertTrue(host.admit(invites[1])["accepted"])
        member = host.members.get(invites[1]["guest_id"])
        lease = member.lease_id
        checkpoint = store.status()["revision"]
        confirmed = frame(4, first, second)
        confirmed["native_guest_save_members"][second["pawn"]] = {"state": "bound", "pawn": second["pawn"]}
        bridge = Mock(snapshot=Mock(side_effect=[frame(3, first, second), frame(4, first, second)]),
                      command=AsyncMock(side_effect=[LocalCommandNotSubmitted("game did not claim bind"), confirmed]))

        def abort(identifier):
            host.disconnected(identifier)

        transport = Mock(abort_guest_route=AsyncMock(side_effect=abort))
        await host.observe(bridge, transport)
        self.assertFalse(member.ready)
        self.assertIsNone(member.disconnected_at)
        await host.observe(bridge, transport)

        self.assertTrue(member.ready)
        self.assertEqual(member.lease_id, lease)
        self.assertEqual(member.binding.pawn, second["pawn"])
        self.assertTrue(host.members.get(invites[0]["guest_id"]).ready)
        self.assertFalse(host.stopping)
        self.assertEqual(store.status()["revision"], checkpoint)
        transport.abort_guest_route.assert_not_awaited()
        command = call("native-guest-bind-exact", second["pawn"], second["controller"], second["connection"],
                       member.character_id, "-", "near-host", timeout=7)
        self.assertEqual(bridge.command.await_args_list, [command, command])

    async def test_lost_native_guest_bind_reply_preserves_the_admitted_connection(self):
        directory = Path(self.enterContext(TemporaryDirectory()))
        store = self.enterContext(CampaignStore(directory))
        invites = [dict(store.issue_invitation(name, name), protocol_version=PROTOCOL, game_build="build")
                   for name in ("Scout", "Cook")]
        host = MultiHost(store, Mock(), "build", None, "127.0.0.1", 0, False, None,
                         native_backend="cpp", native_events=True, native_guest=True, authored_zones=True,
                         verify_native_roster=True, persist_native_guest=True, native_profile=directory, max_guests=2)
        first, second = map(connection, (1, 2))
        scope = "7" * 32

        def frame(sequence, *rows):
            result = snapshot(sequence, *rows, map_name=OBSERVATORY)
            result[runtime.NATIVE_RESIDENT_HOST_STATUS] = True
            result["save_scope"] = scope
            result["native_guest_save_members"] = {
                row["pawn"]: {"state": "bound", "pawn": row["pawn"]} for row in rows[:1]}
            return result

        host.observe_host_frame(frame(1))
        self.assertTrue(host.admit(invites[0])["accepted"])
        host.observe_host_frame(frame(2, first))
        original = host.members.get(invites[0]["guest_id"])
        host.members.mark_ready(original.guest_id, host.members.observe(host.last_game).assignment)
        self.assertTrue(host.admit(invites[1])["accepted"])
        member = host.members.get(invites[1]["guest_id"])
        lease = member.lease_id
        checkpoint = store.status()["revision"]
        confirmed = frame(4, first, second)
        confirmed["native_guest_save_members"][second["pawn"]] = {"state": "bound", "pawn": second["pawn"]}
        bridge = Mock(snapshot=Mock(return_value=frame(3, first, second)),
                      command=AsyncMock(side_effect=LocalCommandReplyUnavailable("lost after bind")))

        async def wait_for(qualifies, *, timeout, interval):
            request = bridge.command.await_args.kwargs["command_id"]
            acknowledged = dict(confirmed, ack={"id": request, "result": "accepted", "message": "guest_join_near_host"})
            self.assertFalse(qualifies(dict(acknowledged, sequence=3)))
            self.assertFalse(qualifies(dict(acknowledged, save_scope="8" * 32)))
            self.assertFalse(qualifies(dict(acknowledged, map=CROSSROADS)))
            self.assertFalse(qualifies(dict(acknowledged, ack={"id": "9" * 32})))
            self.assertTrue(qualifies(acknowledged))
            return acknowledged

        bridge.wait_for = AsyncMock(side_effect=wait_for)
        transport = Mock(abort_guest_route=AsyncMock(side_effect=host.disconnected))
        await host.observe(bridge, transport)

        self.assertTrue(member.ready)
        self.assertTrue(original.ready)
        self.assertIsNone(member.disconnected_at)
        self.assertEqual(member.lease_id, lease)
        self.assertEqual(member.binding.pawn, second["pawn"])
        self.assertEqual(store.status()["revision"], checkpoint)
        self.assertFalse(host.stopping)
        bridge.command.assert_awaited_once()
        transport.abort_guest_route.assert_not_awaited()
        host.control.event.assert_any_call("native_guest_bind_receipt_recovered", character_id=member.character_id,
                                           pawn=second["pawn"], command_id=bridge.command.await_args.kwargs["command_id"])

    async def test_trade_seat_releases_while_the_disconnected_native_connection_remains(self):
        for intentional in (True, False):
            with self.subTest(intentional=intentional), TemporaryDirectory() as scratch:
                directory = Path(scratch)
                with CampaignStore(directory) as store:
                    host = MultiHost(store, Mock(), "build", None, "127.0.0.1", 0, False, None,
                                     native_backend="cpp", native_events=True, native_guest=True, authored_zones=True,
                                     verify_native_roster=True, persist_native_guest=True, native_profile=directory,
                                     max_guests=2)
                    first, second = map(connection, (1, 2))
                    save = "7" * 32

                    def frame(sequence, *rows):
                        result = snapshot(sequence, *rows, map_name=OBSERVATORY)
                        result[runtime.NATIVE_RESIDENT_HOST_STATUS] = True
                        result["save_scope"] = save
                        return result

                    host.observe_host_frame(frame(1))
                    guests = []
                    for index, name in enumerate(("Scout", "Cook"), start=1):
                        invite = dict(store.issue_invitation(name, name), protocol_version=PROTOCOL, game_build="build")
                        self.assertTrue(host.admit(invite)["accepted"])
                        host.observe_host_frame(frame(index + 1, *(first, second)[:index]))
                        host.members.mark_ready(invite["guest_id"], host.members.observe(host.last_game).assignment)
                        guests.append(host.members.get(invite["guest_id"]))

                    departing, remaining = guests
                    host.members.disconnect(departing.guest_id, intentional=intentional)
                    current = frame(4, first, second)
                    if not intentional:
                        del current["pawns"][departing.role]
                    bridge = Mock(snapshot=Mock(return_value=current), command=AsyncMock())
                    transport = Mock(release_guest=AsyncMock())
                    revision = store.revision

                    await host.observe(bridge, transport)
                    await host.observe(bridge, transport)

                    bridge.command.assert_awaited_once_with(
                        native_trade_screen.PRESENCE, OBSERVATORY, first["pawn"], save, first["connection"],
                        "release", timeout=.25, update_status=False, skip_if_busy=True)
                    self.assertEqual(host.released_trade_seats, {departing.guest_id: departing.binding})
                    self.assertEqual(departing.binding.connection, first["connection"])
                    self.assertEqual(remaining.binding.connection, second["connection"])
                    self.assertIsNone(remaining.disconnected_at)
                    self.assertEqual(store.revision, revision)
                    transport.release_guest.assert_not_awaited()

    async def test_attachment_failure_aborts_only_the_joining_guest(self):
        failed = SimpleNamespace(guest_id="peer1", character_id="scout", role="guest", ready=False, disconnected_at=None)
        ready = SimpleNamespace(guest_id="peer2", role="guest2", ready=True, disconnected_at=None)
        frame = {"sequence": 7}
        error = RuntimeError("The retained guest save is unavailable")
        host = SimpleNamespace(
            members=SimpleNamespace(members=(failed, ready),
                                    match_pawns=Mock(return_value={"guest": object(), "guest2": object()})),
            last_game=frame, party=party.new_party(), control=Mock(), stopping=False,
            observe_host_frame=Mock(), _observe_enrollment=Mock(return_value=SimpleNamespace(state="ready", reason=None)),
            recover_joining_pawn=AsyncMock(return_value=False), _refresh_pending_return=AsyncMock(),
            _expire_native_handshake=AsyncMock(), _retire_expired_guests=AsyncMock(), handshake_census_floor=None,
            _attach_member=AsyncMock(side_effect=error), _reserve_next_return=Mock(),
        )
        bridge = Mock()
        bridge.snapshot.return_value = frame

        async def abort(guest_id):
            self.assertEqual(guest_id, failed.guest_id)
            failed.disconnected_at = 1

        transport = SimpleNamespace(abort_guest_route=AsyncMock(side_effect=abort))
        await MultiHost.observe(host, bridge, transport)
        await MultiHost.observe(host, bridge, transport)

        transport.abort_guest_route.assert_awaited_once_with(failed.guest_id)
        host.control.event.assert_called_once_with("native_guest_attachment_failed", character_id=failed.character_id,
                                                 reason=str(error))
        self.assertTrue(ready.ready)
        self.assertFalse(host.stopping)

    async def test_retirement_releases_only_guests_whose_native_connections_cleared(self):
        first = SimpleNamespace(guest_id="peer1")
        second = SimpleNamespace(guest_id="peer2")
        present = {first.guest_id: first, second.guest_id: second}

        def expire(_game):
            present.pop(second.guest_id, None)
            return first, second

        members = SimpleNamespace(expire=Mock(side_effect=expire), get=present.get)
        host = SimpleNamespace(members=members, last_game={}, report_guest_runtime_retired=Mock(),
                               released_trade_seats={"peer1": "retained", "peer2": "retired"})
        transport = SimpleNamespace(release_guest=AsyncMock())
        await MultiHost._retire_expired_guests(host, transport)
        members.expire.assert_called_once_with(host.last_game)
        transport.release_guest.assert_awaited_once_with("peer2")
        host.report_guest_runtime_retired.assert_called_once_with("peer2")
        self.assertEqual(host.released_trade_seats, {"peer1": "retained"})


class ResidentHostGuestSaveTests(unittest.IsolatedAsyncioTestCase):
    async def test_authentic_assignment_and_verified_generation_use_stock_bind(self):
        host = object.__new__(Host)
        host.last_game = {"state": "hosting", "map": OBSERVATORY, runtime.NATIVE_RESIDENT_HOST_STATUS: True}
        host.persist_native_guest, host.native_profile = True, object()
        host.pending_guest_saves, host.control = {}, Mock()
        host.resident_wipe = native_resident_wipe.HostWipe()
        character = "69d4b565-ff2f-4528-a1fc-b18cc2dcef30"
        pawn, controller, connection = "Player_FP_C Guest", "PlayerControler_FP_C Guest", "IpConnection Guest"
        binding = Assignment("guest", character, "d1", "c1", connection, controller, pawn)
        generation = "SFCoop_" + "1" * 32
        proof = {"state": "restored", "slot": generation, "pawn": pawn}
        bridge = Mock(command=AsyncMock(return_value={
            **host.last_game, "native_guest_save_members": {pawn: {"state": "bound", "pawn": pawn}},
            "native_guest_save_member_frames": {pawn: proof}, "ack": {"message": "guest_arrival_applied"},
        }))
        with patch.object(native_host_save, "guest_record", return_value={"slot": generation}) as verified:
            await host.bind_guest_save(bridge, pawn, character, {"native_guest_save": {"slot": generation}},
                                       "123", binding=binding, role="guest")
        verified.assert_called_once_with(host.native_profile, {"slot": generation}, character)
        bridge.command.assert_awaited_once_with("native-guest-bind-exact", pawn, controller, connection,
                                               character, "123", generation, timeout=7)
        host.control.event.assert_has_calls([
            call("native_guest_save_restored", character_id=character, role="guest", **proof),
            call("native_guest_travel_arrival", character_id=character, pawn=pawn, map=OBSERVATORY,
                 result="guest_arrival_applied"),
        ])
        with self.assertRaisesRegex(RuntimeError, "custom guest profile"):
            await host.bind_guest_save(bridge, pawn, character, {"creator_profile": "custom"}, "-", binding=binding)
        self.assertEqual(bridge.command.await_count, 1)

        appearance = "-|-|-|-|-|-|-|-|-|-"
        profile = "kit0|-|1.0000|-|-|-||-"
        host.store = Mock()
        host.store.character_names.return_value = {character: "Custom guest"}
        bridge.command.reset_mock()
        await host.bind_guest_save(bridge, pawn, character, {
            "creator_appearance": appearance, "creator_profile": profile,
        }, "-", binding=binding, near_host=True)
        bridge.command.assert_awaited_once_with("native-guest-bind-exact", pawn, controller, connection, character,
                                              "-", "creator", "Custom guest", appearance, profile, "near-host", timeout=7)

    def test_compact_native_guest_bind_distinguishes_an_unavailable_receipt_from_a_refusal(self):
        nonce, scope = "a" * 32, "b" * 32
        action = "native-guest-bind-exact"
        prefix = f"native-resident-host-reply\t1\t{nonce}\t{action}\t7\terror\t{scope}\t"
        with self.assertRaises(LocalCommandReplyUnavailable):
            runtime.Bridge._local_resident_lifecycle_reply(
                prefix + "The native host save receipt was unavailable\n", (nonce, action, "pawn"))
        with self.assertRaises(RuntimeError) as error:
            runtime.Bridge._local_resident_lifecycle_reply(
                prefix + "The native guest save generation did not match\n", (nonce, action, "pawn"))
        self.assertNotIsInstance(error.exception, LocalCommandReplyUnavailable)

    def test_stock_pawn_departure_queues_only_the_last_exact_private_save(self):
        host = object.__new__(Host)
        host.last_game = {"state": "hosting", "map": OBSERVATORY, runtime.NATIVE_RESIDENT_HOST_STATUS: True}
        host.pending_guest_saves = {}
        prior = "Player_FP_C Guest", {"map": OBSERVATORY, "health": 123}
        host.resident_guest_states = {"character": prior}
        host.queue_resident_guest_departure("character", "Player_FP_C Other")
        self.assertEqual(host.pending_guest_saves, {})
        host.queue_resident_guest_departure("character", prior[0])
        self.assertEqual(host.pending_guest_saves, {"character": prior})
        newer = "Player_FP_C Returned", {"map": OBSERVATORY, "health": 124}
        host.pending_guest_saves["character"] = newer
        host.queue_resident_guest_departure("character", prior[0])
        self.assertEqual(host.pending_guest_saves, {"character": newer})


class GuestInputIdentityTests(unittest.IsolatedAsyncioTestCase):
    async def test_same_pawn_and_sequence_in_new_client_are_a_new_input(self):
        guid = "A" * 32
        shot = {"sequence": 1, "pawn": "exact pawn", "map": "zone", "guid": guid, "barrel": "primary"}
        game = {"map": "zone", "pawns": {"local": {"name": "exact pawn"}}, "native_guest_reload_intent": shot}

        def client():
            return SimpleNamespace(last_game=game, last_reload_intent=0, stopping=False,
                                   host_session="host", zone_epoch="zone", control=Mock(),
                                   gameplay={"native_equipped_weapon": {"guid": guid, "kind": "light-pistol"}},
                                   bridge=SimpleNamespace(input_namespace=uuid.uuid4()), gameplay_action=AsyncMock(return_value={}))

        first, second = client(), client()
        await Client.service_reload_input(first, True)
        await Client.service_reload_input(first, True)
        await Client.service_reload_input(second, True)
        self.assertEqual(first.gameplay_action.await_count, 1)
        self.assertNotEqual(first.gameplay_action.await_args.args[1], second.gameplay_action.await_args.args[1])


class NativeRespawnTests(unittest.IsolatedAsyncioTestCase):
    async def test_offline_wipe_participant_heals_after_joining_host_in_later_zone(self):
        saved = party.new_party()
        saved["pending_spawns"]["scout"] = {"map": "rest", "location": [9, 8, 7], "at_native_rest": True}
        current = {"map": "later", "pawns": {"guest": {"health": 0, "max_health": 250, "location": [1, 2, 3]}}}
        restored = {"map": "later", "pawns": {"guest": {**current["pawns"]["guest"], "health": 250}}}
        binding = object()
        host = SimpleNamespace(party=saved, last_game=current, native_guest=True,
                               roles=lambda: {"guest": "scout"}, role_pawn=lambda _role: ("guest", binding),
                               checkpoint=Mock(), checkpoint_native=AsyncMock())
        bridge = SimpleNamespace(restore=AsyncMock(side_effect=[None, restored]))

        await Host.apply_pending_spawns(host, bridge)
        self.assertIn("scout", host.party["pending_spawns"])
        host.checkpoint_native.assert_not_awaited()

        await Host.apply_pending_spawns(host, bridge)
        bridge.restore.assert_awaited_with("guest", {"location": [1, 2, 3], "health": 250}, binding=binding,
                                           respawning=True)
        self.assertIs(host.last_game, restored)
        self.assertEqual(host.party["pending_spawns"], {})
        host.checkpoint_native.assert_awaited_once_with(bridge, host.party, require_guest_frames=frozenset({"scout"}))
        host.checkpoint.assert_not_called()

import asyncio
from pathlib import Path
import time
from types import SimpleNamespace
import unittest
from unittest.mock import AsyncMock, Mock

from tools.silverfish import gameplay_snapshot, native_footsteps, party_hud, resident_avatar as avatar, runtime, service
from tools.silverfish.travel import OBSERVATORY


SESSION, VISIT, SAVE = "a" * 32, "b" * 32, "c" * 32
OTHER_VISIT = "d" * 32
OTHER_MAP = "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P"
PAWN_PREFIX = f"Player_FP_C {OBSERVATORY}.Observitory_P:PersistentLevel.Player_FP_C_"
HOST_PAWN, GUEST_PAWN = PAWN_PREFIX + "1", PAWN_PREFIX + "2"


def look_row(player, revision):
    return "|".join((
        str(player), str(revision), "3", "1", "2",
        "1.00000,0.00000,0.25000,1.00000", "-", "-",
        "/CritterPack/Looks/SK_Head.SK_Head", "-", "-", "/CritterPack/Looks/SM_Tail.SM_Tail", "-", "-",
        "/CritterPack/Gear/BP_Coat.BP_Coat_C", "-", "/CritterPack/Gear/BP_Utility.BP_Utility_C",
        "0", "0,0,0",
    ))


def resident_host():
    return service.Host(Mock(status=Mock(return_value={"world": {}})), Mock(generation=SESSION),
                        "build", None, "127.0.0.1", 0, False, None,
                        native_backend="cpp", native_events=False, native_guest=True, native_zones=True)


class PartyHudRosterTests(unittest.TestCase):
    def test_each_seat_sees_live_peers_with_exact_health_and_character_names(self):
        host = SimpleNamespace(
            last_game={"state": "hosting", "map": OBSERVATORY, "pawns": {"local": {"name": HOST_PAWN}},
                       party_hud.HOST_NAME: "Höst",
                       native_footsteps.PLAYER_ROWS: {HOST_PAWN: 4, GUEST_PAWN: 7, "teammate": 11, "reserved": 23}},
            zone_epoch=VISIT, transitioning=False, stopping=False,
            native_health_readback=(VISIT, OBSERVATORY, {"host": 54, "first": 63, "second": 20}),
            party={"players": {role: {"downed": role == "second", "health": 75, "max_health": 100}
                               for role in ("host", "first", "second", "reserved")}},
            native_recipients=lambda: {
                "first": {"pawn": GUEST_PAWN, "connected": True},
                "second": {"pawn": "teammate", "connected": True},
                "reserved": {"pawn": "reserved", "connected": False},
            },
            store=SimpleNamespace(character_names=lambda admitted: dict(zip(admitted, ("Renée", "Kai"), strict=True))),
        )
        self.assertEqual(party_hud.members(host, "host"), ((7, "Renée", 63, False), (11, "Kai", 0, True)))
        display = party_hud.frame(host, "first")
        self.assertEqual(party_hud.read_members(display, OBSERVATORY, VISIT),
                         ((4, "Höst", 54, False), (11, "Kai", 0, True)))
        self.assertIsNone(party_hud.read_members(display, OBSERVATORY, OTHER_VISIT))
        display["rows"].append([4, "Duplicate", 100, False])
        self.assertIsNone(party_hud.read_members(display, OBSERVATORY, VISIT))
        host.last_game[native_footsteps.PLAYER_ROWS]["teammate"] = 7
        self.assertEqual(party_hud.members(host, "host"), ())
        host.transitioning = True
        self.assertIsNone(party_hud.frame(host, "first"))


class ResidentAvatarRowsTests(unittest.TestCase):
    def test_only_the_stock_held_lighter_accepts_a_flame_mode(self):
        row = look_row(23, 9).split("|")
        row[17] = "3"
        self.assertIsNone(avatar.decode_row("|".join(row)))
        row[16] = "/Game/Classes/Equipment/Eqp_Lighter.Eqp_Lighter_C"
        row[4] = "1"
        for mode in ("0", "1", "2", "3"):
            row[17] = mode
            self.assertEqual(avatar.decode_row("|".join(row)), (23, 9))
        row[17] = "4"
        self.assertIsNone(avatar.decode_row("|".join(row)))

    def test_lights_follow_the_held_gear_and_the_typed_offhand_profile(self):
        row = look_row(23, 9).split("|")
        for modes in ("3,0,0", "10,5,0", "0,6,0", "10,6,0"):
            row[18] = modes
            self.assertEqual(avatar.decode_row("|".join(row)), (23, 9))
        for modes in ("11,0,0", "0,10,0", "0,1,0", "-1,0,0", "00,0,0", "0,0", "0,0,1"):
            row[18] = modes
            self.assertIsNone(avatar.decode_row("|".join(row)))
        row[4], row[16], row[18] = "0", "-", "0,6,0"
        self.assertIsNone(avatar.decode_row("|".join(row)))
        row[15], row[18] = "/CritterPack/Gear/BP_Visor.BP_Visor_C", "0,0,2"
        self.assertEqual(avatar.decode_row("|".join(row)), (23, 9))

    def test_stock_status_preserves_mounted_mod_assets_and_filters_malformed_looks(self):
        bridge = runtime.Bridge(Path("unused"), None)
        row = look_row(23, 9)
        self.assertEqual(avatar.decode_row(row), (23, 9))
        status = (f"schema\t1\nseq\t8\nsession\tclient\tconnected\t{OBSERVATORY}\t1\t0\n"
                  f"native-save-scope\t{SAVE}\nnative-resident-guest-status\t1\n"
                  f"pawn\tlocal\t{GUEST_PAWN}\t100\t0\t0\t0\tController\t250\n")
        scoped = f"{avatar.STATUS_TAG}\t{SESSION}\t{VISIT}\t{SAVE}\t{OBSERVATORY}\t{GUEST_PAWN}\t"
        parsed = bridge._parse_status(status + scoped + row + "\n")
        scope = (SESSION, VISIT, OBSERVATORY, GUEST_PAWN)
        self.assertEqual(avatar.local_row(parsed, guest_scope=scope), row)
        self.assertIsNone(avatar.local_row(parsed, guest_scope=(SESSION, OTHER_VISIT, OBSERVATORY, GUEST_PAWN)))
        self.assertIsNone(avatar.local_row({**parsed, "save_scope": OTHER_VISIT}, guest_scope=scope))
        self.assertNotIn(avatar.LOCAL, bridge._parse_status(status + scoped.replace(OBSERVATORY, OTHER_MAP) + row + "\n"))

        invalid = {0: "-1", 1: "0", 2: "21", 3: "2", 4: "0", 5: "8.10000,0.00000,0.00000,1.00000",
                   8: "/CritterPack/Looks/SK_Head.Other", 14: "/CritterPack/Gear/BP_Coat.BP_Coat"}
        for index, value in invalid.items():
            with self.subTest(column=index, value=value):
                fields = row.split("|")
                fields[index] = value
                malformed = "|".join(fields)
                self.assertIsNone(avatar.decode_row(malformed))
                self.assertNotIn(avatar.LOCAL, bridge._parse_status(status + scoped + malformed + "\n"))

    def test_guest_view_rejects_duplicate_engine_players_and_other_visits(self):
        row = look_row(12, 3)
        frame = {"map": OBSERVATORY, "epoch": VISIT, "rows": [row]}
        self.assertEqual(avatar.guest_rows(frame, OBSERVATORY, VISIT), (row,))
        self.assertIsNone(avatar.guest_rows(frame, OBSERVATORY, OTHER_VISIT))
        self.assertIsNone(avatar.guest_rows(frame, OTHER_MAP, VISIT))
        frame["rows"].append(look_row(12, 4))
        self.assertIsNone(avatar.guest_rows(frame, OBSERVATORY, VISIT))

    def test_host_admits_the_reported_playerstate_only_for_the_current_lease(self):
        member = {"pawn": GUEST_PAWN, "connected": True}
        leases = {"guest-character": "original-lease"}
        bridge = runtime.Bridge(Path("unused"), None)
        status = (f"schema\t1\nseq\t8\nsession\thost\thosting\t{OBSERVATORY}\t0\t1\n"
                  f"native-save-scope\t{SAVE}\nnative-resident-host-status\t1\n"
                  f"pawn\tlocal\t{HOST_PAWN}\t100\t0\t0\t0\tController\t250\n"
                  f"{native_footsteps.PLAYER_ROW}\t12\t{HOST_PAWN}\n"
                  f"{native_footsteps.PLAYER_ROW}\t23\t{GUEST_PAWN}\n"
                  f"{avatar.STATUS_TAG}\t{SESSION}\t{SAVE}\t{SAVE}\t{OBSERVATORY}\t{HOST_PAWN}\t{look_row(12, 1)}\n")
        host = resident_host()
        host.zone_epoch = VISIT
        host.last_seen = time.monotonic()
        host.authenticated_guest = lambda link: ("guest", "guest-character") if link == "guest-link" else None
        host.snapshot_for_guest = lambda *_: {"ok": True}
        host.native_recipients = lambda: {"guest-character": member}
        host.guest_lease_ids = lambda: leases
        host.last_game = bridge._parse_status(status)
        guest_look = look_row(23, 5)
        report = {"action": "snapshot", "zone_epoch": VISIT, avatar.REPORT: guest_look}
        self.assertEqual(service.Host.guest_request(host, "unadmitted", report)["error"], "guest_not_active")
        self.assertNotIn(avatar.ACK, service.Host.guest_request(host, "guest-link",
                                                               {**report, avatar.REPORT: look_row(12, 5)}))
        self.assertNotIn(avatar.ACK, service.Host.guest_request(host, "guest-link", {**report, "zone_epoch": OTHER_VISIT}))
        for _ in range(2):
            self.assertEqual(service.Host.guest_request(host, "guest-link", report)[avatar.ACK], 5)
        self.assertNotIn(avatar.ACK, service.Host.guest_request(host, "guest-link",
                                                               {**report, avatar.REPORT: look_row(23, 4)}))
        self.assertEqual(host.avatar_looks.rows(host, host_look=False), (guest_look,))
        self.assertEqual(host.avatar_looks.frame(host, "guest-character")["rows"], [look_row(12, 1)])
        leases["guest-character"] = "replacement-lease"
        self.assertEqual(host.avatar_looks.rows(host, host_look=False), ())
        self.assertEqual(service.Host.guest_request(host, "guest-link", report)[avatar.ACK], 5)
        host.last_game["map"], host.zone_epoch = OTHER_MAP, OTHER_VISIT
        self.assertIsNone(host.avatar_looks.frame(host, None))

    def test_acknowledged_appearance_recovers_after_a_partial_roster_sample(self):
        look = look_row(23, 5)
        all_members = {"guest": {"pawn": GUEST_PAWN, "connected": True}}
        for missing in ("member", "playerstate", "both", "connection"):
            with self.subTest(missing=missing):
                host = resident_host()
                host.zone_epoch = VISIT
                players = {GUEST_PAWN: 23}
                host.last_game = {"state": "hosting", "map": OBSERVATORY, native_footsteps.PLAYER_ROWS: players}
                host.native_recipients = lambda: all_members
                host.guest_lease_ids = lambda: {"guest": "active-lease"}
                self.assertEqual(host.avatar_looks.receive(host, "guest", look), 5)

                if missing in {"member", "both"}:
                    host.native_recipients = dict
                elif missing == "connection":
                    host.native_recipients = lambda: {"guest": {"pawn": GUEST_PAWN, "connected": False}}
                if missing in {"playerstate", "both"}:
                    del players[GUEST_PAWN]
                self.assertEqual(host.avatar_looks.rows(host, host_look=False), ())

                host.native_recipients = lambda: all_members
                players[GUEST_PAWN] = 23
                self.assertEqual(host.avatar_looks.rows(host, host_look=False), (look,))

    def test_partial_roster_cannot_transfer_an_outfit_to_a_replacement(self):
        original = {"pawn": GUEST_PAWN, "connected": True}
        look = look_row(23, 5)
        for replacement in ("lease", "pawn", "playerstate", "departure", "visit"):
            with self.subTest(replacement=replacement):
                host = resident_host()
                host.zone_epoch = VISIT
                players = {GUEST_PAWN: 23}
                host.last_game = {"state": "hosting", "map": OBSERVATORY, native_footsteps.PLAYER_ROWS: players}
                host.native_recipients = lambda: {"guest": original}
                host.guest_lease_ids = lambda: {"guest": "active-lease"}
                self.assertEqual(host.avatar_looks.receive(host, "guest", look), 5)

                host.native_recipients = dict
                self.assertEqual(host.avatar_looks.rows(host, host_look=False), ())
                host.native_recipients = lambda: {"guest": original}
                if replacement == "lease":
                    host.guest_lease_ids = lambda: {"guest": "new-lease"}
                elif replacement == "pawn":
                    host.native_recipients = lambda: {"guest": {"pawn": PAWN_PREFIX + "3", "connected": True}}
                    players[PAWN_PREFIX + "3"] = 23
                elif replacement == "playerstate":
                    players[GUEST_PAWN] = 24
                elif replacement == "departure":
                    host.guest_lease_ids = dict
                    host.native_recipients = dict
                else:
                    host.zone_epoch = OTHER_VISIT
                self.assertEqual(host.avatar_looks.rows(host, host_look=False), ())

                host.zone_epoch = VISIT
                host.guest_lease_ids = lambda: {"guest": "active-lease"}
                host.native_recipients = lambda: {"guest": original}
                players[GUEST_PAWN] = 23
                self.assertEqual(host.avatar_looks.rows(host, host_look=False), ())

    def test_host_appearance_survives_an_omitted_look_with_the_same_live_playerstate(self):
        look = look_row(12, 1)
        host = resident_host()
        host.zone_epoch = VISIT
        game = {"state": "hosting", "map": OBSERVATORY, "save_scope": SAVE,
                "pawns": {"local": {"name": HOST_PAWN}},
                native_footsteps.PLAYER_ROWS: {HOST_PAWN: 12},
                avatar.LOCAL: {"scope": (SESSION, VISIT, SAVE, OBSERVATORY, HOST_PAWN), "row": look}}
        host.last_game = game
        self.assertEqual(host.avatar_looks.rows(host, host_look=True), (look,))
        del game[avatar.LOCAL]
        self.assertEqual(host.avatar_looks.rows(host, host_look=True), (look,))
        self.assertEqual(host.avatar_looks.rows(host, host_look=False), ())

        game[native_footsteps.PLAYER_ROWS].clear()
        self.assertEqual(host.avatar_looks.rows(host, host_look=True), ())
        game[native_footsteps.PLAYER_ROWS][HOST_PAWN] = 12
        self.assertEqual(host.avatar_looks.rows(host, host_look=True), (look,))

        for key, replacement in (("save_scope", OTHER_VISIT), ("pawns", {"local": {"name": PAWN_PREFIX + "3"}}),
                                 (native_footsteps.PLAYER_ROWS, {HOST_PAWN: 24})):
            with self.subTest(changed=key):
                game[avatar.LOCAL] = {"scope": (SESSION, VISIT, SAVE, OBSERVATORY, HOST_PAWN), "row": look}
                self.assertEqual(host.avatar_looks.rows(host, host_look=True), (look,))
                del game[avatar.LOCAL]
                original, game[key] = game[key], replacement
                self.assertEqual(host.avatar_looks.rows(host, host_look=True), ())
                game[key] = original
                self.assertEqual(host.avatar_looks.rows(host, host_look=True), ())

    def test_host_look_cannot_override_a_conflicting_live_playerstate(self):
        host = resident_host()
        host.zone_epoch = VISIT
        look = look_row(12, 1)
        host.last_game = {"state": "hosting", "map": OBSERVATORY, "save_scope": SAVE,
                          "pawns": {"local": {"name": HOST_PAWN}},
                          native_footsteps.PLAYER_ROWS: {HOST_PAWN: 12},
                          avatar.LOCAL: {"scope": (SESSION, VISIT, SAVE, OBSERVATORY, HOST_PAWN), "row": look}}
        self.assertEqual(host.avatar_looks.rows(host, host_look=True), (look,))
        host.last_game[native_footsteps.PLAYER_ROWS][HOST_PAWN] = 13
        self.assertEqual(host.avatar_looks.rows(host, host_look=True), ())
        refreshed = look_row(13, 2)
        host.last_game[avatar.LOCAL]["row"] = refreshed
        self.assertEqual(host.avatar_looks.rows(host, host_look=True), (refreshed,))

    def test_appearance_changes_wake_only_guests_whose_snapshot_changes(self):
        guests = ("guest1", "guest2", "guest3")
        pawns = {character: PAWN_PREFIX + str(player) for player, character in enumerate(guests, 2)}
        players = {HOST_PAWN: 1, **{pawn: player for player, pawn in enumerate(pawns.values(), 2)}}
        members = {character: {"pawn": pawn, "connected": True} for character, pawn in pawns.items()}
        look = {"scope": (SESSION, VISIT, SAVE, OBSERVATORY, HOST_PAWN), "row": look_row(1, 1)}
        host = resident_host()
        host.zone_epoch = VISIT
        host.last_game = {"state": "hosting", "map": OBSERVATORY, runtime.NATIVE_RESIDENT_HOST_STATUS: True,
                          "save_scope": SAVE, "pawns": {"local": {"name": HOST_PAWN}},
                          native_footsteps.PLAYER_ROWS: players, avatar.LOCAL: look}
        host.native_recipients = lambda: members
        host.guest_lease_ids = lambda: {character: character for character in guests}
        host.authenticated_guest = lambda peer: ("guest", peer) if peer in guests else None
        host.game_link_connected = Mock(return_value=True)
        transport = Mock(spec=service.link.HostLink)

        def current_views():
            return {guest: host.avatar_looks.frame(host, guest) for guest in guests}

        def check_notices(previous, extra=()):
            expected = {guest for guest, frame in current_views().items() if frame != previous[guest]} | set(extra)
            service.Host.publish_gameplay_change(host, transport)
            if not expected:
                transport.send_gameplay_change.assert_not_called()
            else:
                transport.send_gameplay_change.assert_called_once()
                interested = transport.send_gameplay_change.call_args.kwargs["allowed"]
                self.assertEqual({guest for guest in guests if interested(guest)}, expected)
                self.assertFalse(interested("unknown"))
            transport.reset_mock()

        for guest in guests:
            host.avatar_looks.receive(host, guest, look_row(players[pawns[guest]], 1))
        check_notices(current_views())

        previous = current_views()
        row = look_row(2, 2).removesuffix("0,0,0") + "6,0,0"
        self.assertEqual(host.avatar_looks.receive(host, "guest1", row), 2)
        self.assertEqual(current_views()["guest1"], previous["guest1"])
        check_notices(previous)
        check_notices(current_views())

        previous = current_views()
        host.avatar_looks.receive(host, "guest1", look_row(2, 3))
        host.guest_pickup_revisions["guest1"] = 1
        check_notices(previous, extra=("guest1",))

        previous = current_views()
        look["row"] = look_row(1, 2)
        check_notices(previous)

        previous = current_views()
        members["guest2"]["connected"] = False
        check_notices(previous)
        host.zone_epoch = OTHER_VISIT
        service.Host.publish_gameplay_change(host, transport)
        transport.send_gameplay_change.assert_not_called()


class ResidentAvatarProjectionTests(unittest.IsolatedAsyncioTestCase):
    async def test_avatar_projection_stages_typed_roster_for_the_exact_listener_and_visit(self):
        row = look_row(12, 3)
        game = {"state": "connected", "map": OBSERVATORY, "save_scope": SAVE,
                "pawns": {"local": {"name": GUEST_PAWN}}}
        bridge = runtime.Bridge(Path("unused"), None)
        bridge._local_status = game
        view = avatar.View()
        expected = iter([
            (VISIT, "-", VISIT, GUEST_PAWN),
            (VISIT, row, OTHER_VISIT, GUEST_PAWN),
            (VISIT, row, VISIT, HOST_PAWN),
            (VISIT, row, VISIT, GUEST_PAWN),
            (VISIT, "-", VISIT, GUEST_PAWN),
            (OTHER_VISIT, row, OTHER_VISIT, GUEST_PAWN),
            (OTHER_VISIT, f"{row}\nparty\t12\t63\t0\t{('Renée').encode('utf-8').hex()}", OTHER_VISIT, GUEST_PAWN),
        ])

        async def reply(payload, timeout, *, skip_if_busy, timing):
            header, body = payload.split(b"\n", 1)
            request, *command = header.decode("ascii").split("\t")
            visit, roster, reply_visit, reply_pawn = next(expected)
            self.assertEqual(command, [avatar.PROJECT, OBSERVATORY, visit, f"{SESSION}@{SAVE}@{GUEST_PAWN}"])
            self.assertEqual(body, f"{roster}\n".encode("ascii"))
            self.assertEqual(timeout, .18)
            self.assertTrue(skip_if_busy)
            self.assertIsNone(timing)
            return (f"native-spatial-cue-reply\t1\t{request}\t{avatar.PROJECT}\tconnected\t{OBSERVATORY}"
                    f"\t{reply_pawn}\t{reply_visit}\taccepted\tstaged\n")

        bridge.local_bridge = Mock(command=AsyncMock(side_effect=reply))
        await view.sync(bridge, game, SESSION, VISIT, ())
        await view.sync(bridge, game, SESSION, VISIT, ())
        self.assertEqual(view.applied[1], ((), ()))
        bridge.local_bridge.command.assert_awaited_once()
        for _ in range(2):
            await view.sync(bridge, game, SESSION, VISIT, (row,))
            self.assertEqual(view.applied[1], ((), ()))
        await view.sync(bridge, game, SESSION, VISIT, (row,))
        self.assertEqual(view.applied[1], ((row,), ()))
        await view.sync(bridge, game, SESSION, VISIT, (row,))
        self.assertEqual(bridge.local_bridge.command.await_count, 4)

        await view.sync(bridge, game, SESSION, VISIT, ())
        self.assertEqual(view.applied[1], ((), ()))
        await view.sync(bridge, game, SESSION, OTHER_VISIT, (row,))
        self.assertEqual(view.applied, ((SESSION, OTHER_VISIT, OBSERVATORY, SAVE, GUEST_PAWN), ((row,), ())))
        self.assertIs(bridge._local_status, game)
        self.assertEqual(bridge.local_bridge.command.await_count, 6)
        party = ((12, "Renée", 63, False),)
        await view.sync(bridge, game, SESSION, OTHER_VISIT, (row,), party)
        await view.sync(bridge, game, SESSION, OTHER_VISIT, (row,), party)
        self.assertEqual(view.applied[1], ((row,), party))
        self.assertEqual(bridge.local_bridge.command.await_count, 7)

    async def test_rejoining_stock_connection_republishes_the_unchanged_outfit_and_party(self):
        peer = look_row(12, 3)
        outfit = look_row(23, 5)
        party = ((12, "Renée", 63, False),)
        game = {"state": "connected", "map": OBSERVATORY, "save_scope": SAVE, "sequence": 4,
                runtime.NATIVE_RESIDENT_GUEST_STATUS: True, "pawns": {"local": {"name": GUEST_PAWN}},
                avatar.LOCAL: {"scope": (SESSION, VISIT, SAVE, OBSERVATORY, GUEST_PAWN), "row": outfit}}
        staged = {"state": "connected", "map": OBSERVATORY, "pawn": GUEST_PAWN, "ack": {"message": "staged"}}
        bridge = Mock(command=AsyncMock(return_value=staged))
        request = AsyncMock(return_value={"ok": True, "zone_epoch": VISIT, avatar.ACK: 5})
        transport = SimpleNamespace(address=("127.0.0.1", 7777), connected=True, request=request, session_end=None)
        client = service.Client(Mock(), transport, {"character_id": "guest", "native_zones": True}, bridge)
        self.addAsyncCleanup(client.cancel_gameplay_snapshot)
        client.host_session, client.zone_epoch, client.expected_zone = SESSION, VISIT, OBSERVATORY
        client.guest_inventory_bootstrap.ready = Mock(return_value=True)
        client._complete_game_link(game)

        async def project():
            await client.resident_avatar_view.sync(bridge, client.last_game, SESSION, VISIT, (peer,), party)

        async def report():
            client._schedule_gameplay_snapshot(edges_only=True)
            self.assertIsNotNone(client.snapshot_request)
            await client.snapshot_request
            await client.cancel_gameplay_snapshot()

        await project()
        await report()
        self.assertEqual(client.last_avatar_sent, (VISIT, outfit))
        await project()
        bridge.command.assert_awaited_once()

        client._complete_game_link({**game, "sequence": 8})
        await project()
        self.assertEqual(bridge.command.await_count, 2)
        await report()
        self.assertEqual(client.last_avatar_sent, (VISIT, outfit))
        self.assertEqual(bridge.command.await_args_list[0].kwargs, bridge.command.await_args_list[1].kwargs)
        self.assertEqual(request.await_count, 2)
        self.assertEqual(request.await_args.args[0][avatar.REPORT], outfit)
        await project()
        self.assertEqual(bridge.command.await_count, 2)

        client._complete_game_link({**game, "sequence": 9})
        client._schedule_gameplay_snapshot(edges_only=True)
        self.assertIsNotNone(client.snapshot_request)
        client._complete_game_link({**game, "sequence": 10})
        await client.snapshot_request
        self.assertNotIn(avatar.REPORT, request.await_args.args[0])
        self.assertIsNone(client.last_avatar_sent)
        await client.cancel_gameplay_snapshot()
        await report()
        self.assertEqual(request.await_args.args[0][avatar.REPORT], outfit)

    async def test_stock_rejoin_ignores_staging_and_outfit_acknowledgement_from_old_connection(self):
        row = look_row(23, 5)
        game = {"state": "connected", "map": OBSERVATORY, "save_scope": SAVE, "sequence": 4,
                runtime.NATIVE_RESIDENT_GUEST_STATUS: True, "pawns": {"local": {"name": GUEST_PAWN}}}
        bridge = Mock()
        transport = Mock(address=("127.0.0.1", 7777))
        client = service.Client(Mock(), transport, {"character_id": "guest", "native_zones": True}, bridge)
        client.host_session, client.zone_epoch, client.expected_zone = SESSION, VISIT, OBSERVATORY
        client.guest_inventory_bootstrap.ready = Mock(return_value=True)
        client._complete_game_link(game)
        entered_bridge, entered_host, release = asyncio.Event(), asyncio.Event(), asyncio.Event()

        async def stage(*args, **kwargs):
            entered_bridge.set()
            await release.wait()
            return {"state": "connected", "map": OBSERVATORY, "pawn": GUEST_PAWN, "ack": {"message": "staged"}}

        async def acknowledge(payload, *, timeout):
            entered_host.set()
            await release.wait()
            return {"ok": True, "zone_epoch": VISIT, avatar.ACK: 5}

        bridge.command = AsyncMock(side_effect=stage)
        transport.request = AsyncMock(side_effect=acknowledge)
        staging = asyncio.create_task(client.resident_avatar_view.sync(bridge, game, SESSION, VISIT, (look_row(12, 3),)))
        sending = asyncio.create_task(client._request_gameplay_snapshot(
            {"action": "snapshot", "zone_epoch": VISIT, avatar.REPORT: row}))
        try:
            await asyncio.wait_for(asyncio.gather(entered_bridge.wait(), entered_host.wait()), timeout=1)
            client._complete_game_link({**game, "sequence": 9})
        finally:
            release.set()
            await asyncio.gather(staging, sending)
        self.assertIsNone(client.resident_avatar_view.applied)
        self.assertIsNone(client.last_avatar_sent)

    async def test_bridge_requires_native_memory_and_a_framed_roster_body(self):
        bridge = runtime.Bridge(Path("unused"), None)
        args = (avatar.PROJECT, OBSERVATORY, VISIT, f"{SESSION}@{SAVE}@{GUEST_PAWN}")
        with self.assertRaisesRegex(RuntimeError, "resident in-memory bridge"):
            await bridge.command(*args, catalog_body=b"-\n")
        bridge.local_bridge = Mock(command=AsyncMock())
        for invalid in (b"-", b"-\x00\n", b"x" * avatar.BODY_LIMIT + b"\n"):
            with self.subTest(size=len(invalid)):
                with self.assertRaises(ValueError):
                    await bridge.command(*args, catalog_body=invalid)
        bridge.local_bridge.command.assert_not_awaited()

    async def test_guest_snapshot_retries_until_an_ack_matches_its_visit_and_revision(self):
        row = look_row(23, 5)
        request = AsyncMock(side_effect=[
            {"ok": True, "zone_epoch": OTHER_VISIT, avatar.ACK: 5},
            {"ok": True, "zone_epoch": VISIT, avatar.ACK: 4},
            {"ok": True, "zone_epoch": VISIT, avatar.ACK: 5},
        ])
        connection = SimpleNamespace(address=("127.0.0.1", 7777), connected=True, request=request, session_end=None)
        client = service.Client(Mock(), connection, {"character_id": "guest"}, Mock())
        self.addAsyncCleanup(client.cancel_gameplay_snapshot)
        client.host_session, client.zone_epoch, client.expected_zone = SESSION, VISIT, OBSERVATORY
        client.guest_inventory_bootstrap.ready = Mock(return_value=True)
        client.last_game = {"state": "connected", "map": OBSERVATORY, "save_scope": SAVE,
                            runtime.NATIVE_RESIDENT_GUEST_STATUS: True, "pawns": {"local": {"name": GUEST_PAWN}},
                            avatar.LOCAL: {"scope": (SESSION, VISIT, SAVE, OBSERVATORY, GUEST_PAWN), "row": row}}
        for expected in (None, None, (VISIT, row)):
            client.next_avatar_attempt = 0.
            client._schedule_gameplay_snapshot(edges_only=True)
            self.assertIsNotNone(client.snapshot_request)
            await client.snapshot_request
            self.assertEqual(client.last_avatar_sent, expected)
            request.assert_awaited_with({
                "action": "snapshot", "zone_epoch": VISIT, avatar.REPORT: row, gameplay_snapshot.BASE: "",
                gameplay_snapshot.FIELD_UPDATES: gameplay_snapshot.DEVICE_STATE_LEVEL,
            }, timeout=2)
            await client.cancel_gameplay_snapshot()
        client.next_avatar_attempt = 0.
        client._schedule_gameplay_snapshot(edges_only=True)
        self.assertIsNone(client.snapshot_request)
        self.assertEqual(request.await_count, 3)

    async def test_guest_recovers_an_acknowledged_look_discarded_by_the_host(self):
        row = look_row(23, 5)
        host = resident_host()
        host.zone_epoch = VISIT
        host.last_seen = time.monotonic()
        players = {GUEST_PAWN: 23}
        host.last_game = {"state": "hosting", "map": OBSERVATORY, runtime.NATIVE_RESIDENT_HOST_STATUS: True,
                          native_footsteps.PLAYER_ROWS: players}
        host.roles = lambda: {"guest": "guest-character"}
        host.authenticated_guest = lambda peer: ("guest", "guest-character") if peer == "guest-link" else None
        host.native_recipients = lambda: {"guest-character": {"pawn": GUEST_PAWN, "connected": True}}
        host.guest_lease_ids = lambda: {"guest-character": "admitted-lease"}
        host.store.character_names.side_effect = lambda _: {}
        host.public_gameplay = Mock(side_effect=lambda **_: {"players": {}})

        async def snapshot(payload, *, timeout):
            return host.guest_request("guest-link", payload)

        transport = SimpleNamespace(address=("127.0.0.1", 7777), connected=True, session_end=None,
                                    request=AsyncMock(side_effect=snapshot))
        client = service.Client(Mock(), transport, {"character_id": "guest-character"}, Mock())
        self.addAsyncCleanup(client.cancel_gameplay_snapshot)
        client.host_session, client.zone_epoch, client.expected_zone = SESSION, VISIT, OBSERVATORY
        client.guest_inventory_bootstrap.ready = Mock(return_value=True)
        client.last_game = {"state": "connected", "map": OBSERVATORY, "save_scope": SAVE,
                            runtime.NATIVE_RESIDENT_GUEST_STATUS: True, "pawns": {"local": {"name": GUEST_PAWN}},
                            avatar.LOCAL: {"scope": (SESSION, VISIT, SAVE, OBSERVATORY, GUEST_PAWN), "row": row}}

        request = {"action": "snapshot", "zone_epoch": VISIT, avatar.REPORT: row}
        self.assertEqual((await client._request_gameplay_snapshot(request))[0][avatar.ACK], 5)
        self.assertEqual(client.last_avatar_sent, (VISIT, row))
        base, _ = await client._request_gameplay_snapshot({"action": "snapshot", service.gameplay_snapshot.BASE: ""})
        self.assertNotIn(avatar.ACK, base)
        poll = {"action": "snapshot", service.gameplay_snapshot.BASE: base[service.gameplay_snapshot.REVISION]}

        players.clear()
        self.assertNotIn(avatar.ACK, (await client._request_gameplay_snapshot(poll))[0])
        self.assertEqual(client.last_avatar_sent, (VISIT, row))
        players[GUEST_PAWN] = 24
        self.assertEqual(host.avatar_looks.rows(host, host_look=False), ())
        players[GUEST_PAWN] = 23
        reply, _ = await client._request_gameplay_snapshot(poll)
        self.assertIn(service.gameplay_snapshot.DELTA, reply)
        self.assertEqual(reply[avatar.ACK], avatar.REQUEST_LOOK)
        self.assertIsNone(client.last_avatar_sent)
        client._schedule_gameplay_snapshot(edges_only=True)
        self.assertIsNotNone(client.snapshot_request)
        await client.snapshot_request
        transport.request.assert_awaited_with({
            **request, gameplay_snapshot.BASE: "", gameplay_snapshot.FIELD_UPDATES: gameplay_snapshot.DEVICE_STATE_LEVEL,
        }, timeout=2)
        self.assertEqual(client.last_avatar_sent, (VISIT, row))
        self.assertEqual(host.avatar_looks.rows(host, host_look=False), (row,))
        self.assertNotIn(avatar.ACK, (await client._request_gameplay_snapshot(poll))[0])

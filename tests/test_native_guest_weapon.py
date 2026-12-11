import asyncio
from pathlib import Path
import uuid
import time
from types import SimpleNamespace
import unittest
from unittest.mock import AsyncMock, Mock, patch

from tools.silverfish import (
    generate_guest_weapon_registry, guest_weapon_profiles, link, native_guest_consumable, native_guest_weapon, party, runtime, service,
)
from tools.silverfish.local_bridge import LocalBridge


class NativeGuestWeaponProfilesTests(unittest.TestCase):
    def test_native_reload_rejects_duplicate_or_unbalanced_reserve_debits(self):
        ammo = guest_weapon_profiles.NINE_MM_BALL.item_path
        first, second = "A" * 32, "B" * 32
        weapon = {"before": 6, "after": 8, "reserve_before": 9, "reserve_after": 7,
                  "transfer": f"same@{ammo}@{first},1,0;{second},8,7"}
        self.assertEqual(native_guest_weapon.reload_transfer(weapon), (ammo, f"{first},1,0;{second},8,7"))
        for rows in (f"{first},1,0;{first},1,0", f"{first},1,0", f"{second},7,8"):
            with self.subTest(rows=rows), self.assertRaises(ValueError):
                native_guest_weapon.reload_transfer(dict(weapon, transfer=f"same@{ammo}@{rows}"))

    def test_native_alternate_ammo_receipt_requires_exact_previous_load_and_unique_row(self):
        ammo = guest_weapon_profiles.NINE_MM_AP.item_path
        previous = guest_weapon_profiles.NINE_MM_BALL.item_path
        debit, returned = "A" * 32, "B" * 32
        row = '(Ammo=3,Data="A@B")'
        transfer = f"switch@{ammo}@{debit},9,1@{previous}@3@{returned}@{row}"
        weapon = {"before": 0, "after": 8, "reserve_before": 9, "reserve_after": 1, "transfer": transfer}
        self.assertEqual(native_guest_weapon.reload_transfer(weapon), (ammo, f"{debit},9,1", previous, "3", returned, row))
        empty = f"switch@{ammo}@{debit},9,1@{previous}@0@-@-"
        self.assertEqual(native_guest_weapon.reload_transfer(dict(weapon, transfer=empty))[-3:], ("0", "-", "-"))
        for invalid in (transfer.replace(returned, debit), transfer.replace(previous, ammo),
                        transfer.replace("@3@", "@0@"), transfer.replace("A@B", "A\nB"),
                        empty.replace("@0@", "@3@")):
            with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                native_guest_weapon.reload_transfer(dict(weapon, transfer=invalid))

    def test_native_reload_reply_is_bound_to_the_exact_ticket_and_ammo_result(self):
        nonce, operation, guid = ("a" * 32, "b" * 32, "C" * 32)
        area, pawn = "zone", "Player_FP_C guest"
        session, visit, scope = "d" * 32, "e" * 32, "f" * 32
        ammo = guest_weapon_profiles.NINE_MM_BALL.item_path
        fields = (nonce, native_guest_weapon.RELOAD_PROJECT, area, session, visit, scope, pawn, operation, guid,
                  ammo, "primary", "1", "7", "8", "9", "8", f"{'A' * 32},9,8")
        row = [native_guest_weapon.RELOAD_PROJECTION_REPLY, "1", nonce, area, session, visit, scope, pawn, operation,
               guid, "1", "accepted", "stock guest ammunition projected", "8", "8", "-"]

        def parse(values):
            return native_guest_weapon.parse_reload_projection("\t".join(values) + "\n", fields)

        self.assertEqual(parse(row)[native_guest_weapon.RELOAD_PROJECTION]["rounds"], 8)
        replay = row.copy()
        replay[12] = "stock guest ammunition already projected"
        self.assertEqual(parse(replay)[native_guest_weapon.RELOAD_PROJECTION],
                         parse(row)[native_guest_weapon.RELOAD_PROJECTION])
        replay[15] = "StockReload"
        with self.assertRaises(RuntimeError):
            parse(replay)
        for index, value in ((2, "0" * 32), (5, "0" * 32), (8, "0" * 32), (14, "9")):
            changed = row.copy()
            changed[index] = value
            with self.subTest(index=index), self.assertRaises(RuntimeError):
                parse(changed)

    def test_shot_contact_accepts_only_canonical_npc_references(self):
        geometry = "1.000000,0.000000,0.000000;0.000,0.000,0.000;1.000,0.000,0.000;0.000,0.000,0.000"
        for reference in ("npc:1", "npc:65535"):
            self.assertTrue(native_guest_weapon.valid_shot_view(f"{geometry}|{reference}|1.000,0.000,0.000"))
        for reference in ("npc:0", "npc:01", "npc:65536", "npc:-1", "npc:2.5"):
            self.assertFalse(native_guest_weapon.valid_shot_view(f"{geometry}|{reference}|1.000,0.000,0.000"))

    def test_shot_contact_accepts_placed_actors_in_mounted_and_streamed_worlds(self):
        geometry = "1.000000,0.000000,0.000000;0.000,0.000,0.000;1.000,0.000,0.000;0.000,0.000,0.000"
        for path in (
            "/FrontierPack/Maps/Canyon.Canyon:PersistentLevel.Worker_1",
            "/Game/Classes/Maps/Maps_Dungeons/CoopNpcSublevel.Tut_Dock_P:PersistentLevel.NPC_Survivor_Worker_C_1",
        ):
            self.assertTrue(native_guest_weapon.valid_shot_view(f"{geometry}|{path}|1.000,0.000,0.000"), path)
        for path in (
            "/FrontierPack/Maps/Canyon.Canyon:OtherLevel.Worker_1",
            "FrontierPack/Maps/Canyon.Canyon:PersistentLevel.Worker_1",
            "/FrontierPack/Maps/Canyon.Canyon:PersistentLevel.",
        ):
            self.assertFalse(native_guest_weapon.valid_shot_view(f"{geometry}|{path}|1.000,0.000,0.000"), path)

    def test_game_adapters_match_launcher_profiles(self):
        repo = Path(__file__).resolve().parents[1]
        for filename, expected in generate_guest_weapon_registry.outputs().items():
            with self.subTest(filename=filename):
                self.assertEqual((repo / filename).read_text(encoding="utf-8"), expected)

    def test_ordinary_pistol_classes_are_exact(self):
        for kind, blueprint in {
            "army-pistol": "Wep_ArmyPistol", "pistol": "Wep_Pistol",
            "rusty-pistol": "Wep_RustyPistol",
            "revolver-carbine-cult": "Wep_Revolver_Carbine_Cult", "revolver-9mm-silenced": "Wep_Revolver_9mm_Silenced",
            "pistol-02": "Wep_Pistol02", "tac-pistol": "Wep_TacPistol", "model-1931": "Wep_Pistol_Long",
        }.items():
            path = f"/Game/Classes/Weapons/{blueprint}.{blueprint}_C"
            self.assertEqual(native_guest_weapon.FIRE_CLASSES[kind], path)
            self.assertIn(path, native_guest_weapon.CLASS_PATHS)
            self.assertIn(kind, native_guest_weapon.SEED_KINDS)

    def test_45_ball_ammo_keeps_the_audited_item_and_projectile(self):
        ammo = guest_weapon_profiles.FORTY_FIVE_BALL
        self.assertEqual((ammo.caliber, ammo.row, ammo.item, ammo.projectile, ammo.fixture_units),
                         (1, "45Cal_Ball", "Ammo_Magnum_BP", "Projectile_Pistol_Magnum", 10))
        firearms = {
            profile.kind: (profile.blueprint, profile.magazine.capacity, profile.magazine.burst_length)
            for profile in guest_weapon_profiles.FIREARMS
            if profile.magazine and profile.magazine.ammo == ammo
        }
        self.assertEqual(firearms["1911"], ("Wep_1911", 8, 1))
        self.assertEqual(firearms["1911-02"], ("Wep_1911_02", 16, 4))
        self.assertEqual(firearms["revolver-01"], ("Wep_Revolver_01", 6, 1))
        self.assertEqual(firearms["revolver-snub"], ("Wep_Revolver_SnubNose", 6, 1))

    def test_alternate_round_stays_with_compatible_receivers(self):
        alternate = guest_weapon_profiles.FORTY_FIVE_HOLLOW_POINT.item_path
        ball = guest_weapon_profiles.FORTY_FIVE_BALL.item_path
        self.assertTrue(native_guest_weapon.valid_mounted_ammo("1911", alternate))
        self.assertTrue(native_guest_weapon.valid_mounted_ammo("heavy-pistol-silenced", ball))
        self.assertFalse(native_guest_weapon.valid_mounted_ammo("rusty-pistol", alternate))
        for kind, load in (
            ("rusty-pistol", guest_weapon_profiles.NINE_MM_VAMP),
            ("burst-pistol", guest_weapon_profiles.NINE_MM_AP),
            ("scout-rifle-02", guest_weapon_profiles.FIVE_SIX_AP),
            ("drakv-cult", guest_weapon_profiles.FIVE_SIX_STUN),
            ("battle-rifle-cult", guest_weapon_profiles.THIRTY_06_MINE),
            ("rifle-50-semi", guest_weapon_profiles.FIFTY_CAL_HEIAP),
            ("carbine-57", guest_weapon_profiles.FIVE_SEVEN_HP),
        ):
            with self.subTest(weapon=kind, ammo=load.row):
                self.assertTrue(native_guest_weapon.valid_mounted_ammo(kind, load.item_path))
        self.assertFalse(native_guest_weapon.valid_mounted_ammo("rifle-50-semi", guest_weapon_profiles.FIVE_SIX_AP.item_path))

    def test_shotgun_magazines_keep_each_stock_shell_and_its_projectile_count(self):
        shells = guest_weapon_profiles.SHOTGUN_AMMO
        self.assertEqual({ammo.row: ammo.projectile_count for ammo in shells}, {
            "12Gauge_Buck": 9, "12Gauge_Slugs": 1, "12Gauge_DSAPI": 1,
            "12Gauge_Frag12": 1, "12Gauge_DragonBreath": 12, "12Gauge_HyperBall": 3,
        })
        for ammo in shells:
            with self.subTest(ammo=ammo.row):
                self.assertTrue(native_guest_weapon.valid_mounted_ammo("sawn-off-shotgun", ammo.item_path))
                self.assertFalse(native_guest_weapon.valid_mounted_ammo("rusty-pistol", ammo.item_path))

    def test_9mm_revolver_uses_the_stock_seven_round_ball_magazine(self):
        path = "/Game/Classes/Weapons/Wep_Revolver_9mm.Wep_Revolver_9mm_C"
        self.assertEqual(native_guest_weapon.FIRE_CLASSES["revolver-9mm"], path)
        self.assertIn("revolver-9mm", native_guest_weapon.SEED_KINDS)
        self.assertEqual(guest_weapon_profiles.TAKE_AMMO_MAGAZINES[path],
                         guest_weapon_profiles.Magazine(7, 1, 0.2, True, reload_first_stack=True))

    def test_long_barrel_revolvers_keep_their_cooked_ammo_rows(self):
        hollow = guest_weapon_profiles.FORTY_FIVE_HOLLOW_POINT
        self.assertEqual((hollow.caliber, hollow.row, hollow.item, hollow.projectile, hollow.fixture_units),
                         (1, "45Cal_HollowPoint", "Ammo_Magnum_HollowPoint_BP", "Projectile_45_HollowPoint", 18))
        for index, ammo in enumerate((guest_weapon_profiles.FORTY_FIVE_BALL, hollow, hollow), start=1):
            kind = f"revolver-0{index}"
            path = f"/Game/Classes/Weapons/Wep_Revolver_0{index}.Wep_Revolver_0{index}_C"
            with self.subTest(kind=kind):
                self.assertEqual(native_guest_weapon.FIRE_CLASSES[kind], path)
                self.assertIn(kind, native_guest_weapon.SEED_KINDS)
                magazine = guest_weapon_profiles.TAKE_AMMO_MAGAZINES[path]
                self.assertEqual((magazine.capacity, magazine.burst_length, magazine.fire_rate, magazine.ammo),
                                 (6, 1, 0.5, ammo))
                self.assertTrue(magazine.require_default_payload and magazine.reload_first_stack)
        self.assertEqual({profile.kind for profile in guest_weapon_profiles.FIREARMS
                          if profile.magazine and profile.magazine.ammo == hollow},
                         {"revolver-02", "revolver-03", "heavy-pistol-silenced", "tac-hmp2"})

    def test_obrez_routes_primary_to_authority_without_an_ordinary_magazine_profile(self):
        path = "/Game/Classes/Weapons/Wep_Obrez_01.Wep_Obrez_01_C"
        self.assertEqual(native_guest_weapon.FIRE_CLASSES["obrez"], path)
        self.assertIn("obrez", native_guest_weapon.PRIMARY_KINDS)
        self.assertNotIn(path, guest_weapon_profiles.TAKE_AMMO_MAGAZINES)

    def test_qualified_shotguns_use_nine_pellets_per_shell(self):
        ammo = guest_weapon_profiles.TWELVE_GAUGE_BUCK
        self.assertEqual((ammo.caliber, ammo.row, ammo.item, ammo.projectile, ammo.fixture_units, ammo.projectile_count),
                         (4, "12Gauge_Buck", "Ammo_ShotgunShells_BP", "Projectile_ShotGun_Pellet", 5, 9))
        profiles = [profile for profile in guest_weapon_profiles.FIREARMS
                    if profile.magazine and profile.magazine.ammo == ammo]
        self.assertEqual([(p.kind, p.blueprint, p.magazine.capacity, p.magazine.burst_length,
                           p.magazine.fire_rate, p.magazine.action_on_release) for p in profiles],
                         [("sg-71-a", "Wep_ShotGun_SemiAuto", 10, 1, 0.2, False),
                          ("sg-71-b", "Wep_ShotGun_SemiAuto_02", 10, 1, 0.2, False),
                          ("sg-71-a-suppressed", "Wep_ShotGun_SemiAuto_Suppressed", 5, 1, 0.2, False),
                          ("bolt-action-shotgun", "Wep_BoltAction_Shotgun", 4, 1, 1.3, True),
                          ("bolt-action-shotgun-suppressed", "Wep_BoltAction_Shotgun_Suppressed", 4, 1, 1.3, True),
                          ("sawn-off-shotgun", "Wep_SawnOff_ShotGun", 2, 1, 0.1, False),
                          ("bolt-action-shotgun-loki", "Wep_BoltAction_Shotgun_Loki", 4, 1, 1.3, True),
                          *((kind, bp, capacity, 1, rate, True)
                            for kind, bp, capacity, rate, base in guest_weapon_profiles.PUMP_SHOTGUNS if base == ammo)])
        self.assertTrue(all(p.magazine.require_default_payload
                            and p.magazine.reload_first_stack != p.magazine.single_reload for p in profiles))
        self.assertEqual(set(guest_weapon_profiles.SINGLE_RELOAD_MAGAZINES),
                         {kind for kind, *_ in guest_weapon_profiles.PUMP_SHOTGUNS})
        self.assertEqual(native_guest_weapon.LOKI_KINDS, {"bolt-action-shotgun-loki", "hcr-loki", "ar-08"})
        self.assertFalse({p.kind for p in profiles} & guest_weapon_profiles.STOCK_HELD_FIRE_MAGAZINES.keys())

    def test_exact_fennec_ap_profiles_use_one_stock_projectile(self):
        ammo = guest_weapon_profiles.FIVE_SEVEN_AP
        self.assertEqual((ammo.caliber, ammo.row, ammo.item, ammo.projectile, ammo.fixture_units, ammo.projectile_count),
                         (11, "5-7_AP", "Ammo_5-7_AP_BP", "Projectile_5-7_AP", 7, 1))
        profiles = [p for p in guest_weapon_profiles.FIREARMS if p.magazine and p.magazine.ammo == ammo]
        self.assertEqual([(p.kind, p.blueprint, p.magazine.capacity, p.magazine.burst_length, p.magazine.fire_rate) for p in profiles],
                         [("fennec-57", "Wep_Pistol_Fennec_01", 17, 1, 0.06),
                          ("black-fox", "Wep_Pistol_Fennec_02", 17, 1, 0.06),
                          ("rifle-57-01", "Wep_5-7AR_01", 50, 4, 0.05),
                          ("rifle-57-02", "Wep_5-7AR_02", 50, 4, 0.05),
                          ("rifle-57-03", "Wep_5-7AR_03", 50, 4, 0.05),
                          ("vsk-01", "Wep_VSK_01", 20, 0, 0.0857)])
        self.assertTrue(all(p.magazine.require_default_payload and p.magazine.reload_first_stack for p in profiles))

    def test_only_audited_magazines_use_first_stack_reload(self):
        same_stack = {profile.kind for profile in guest_weapon_profiles.FIREARMS
                      if profile.magazine and profile.magazine.reload_first_stack}
        self.assertEqual(same_stack, {
            "army-pistol", "pistol", "pistol-02", "tac-pistol", "1911", "1911-fancy", "heavy-pistol",
            "rusty-pistol", "full-auto-shotgun", "full-auto-shotgun-02",
            "sg-71-a", "sg-71-b", "sg-71-a-suppressed", "model-1931", "fennec-57", "black-fox", "break-action-50",
            "bolt-action-shotgun", "bolt-action-shotgun-suppressed", "sawn-off-shotgun", "grenade-launcher",
            "revolver-9mm", "revolver-01", "revolver-02", "revolver-03",
            *(kind for kind, *_ in (*guest_weapon_profiles.ORDINARY_WEAPONS, *guest_weapon_profiles.RELEASE_RIFLES)),
            *native_guest_weapon.LOKI_KINDS,
        })
        self.assertEqual(guest_weapon_profiles.MAX_TAKE_AMMO_ROUNDS, 100)
        self.assertEqual(len(native_guest_weapon.FIRE_CLASSES), len(guest_weapon_profiles.FIREARMS))

    def test_loki_primary_intent_requires_the_mounted_muzzle_and_receiver(self):
        view = "1.000000,0.000000,0.000000;1.000,0.000,0.000;200.000,0.000,0.000;2.000,0.000,0.000"
        self.assertTrue(native_guest_weapon.valid_primary_shot("hcr-loki", "loki:" + view))
        self.assertFalse(native_guest_weapon.valid_primary_shot("light-pistol", "loki:" + view))
        self.assertFalse(native_guest_weapon.valid_primary_shot("hcr-loki", "loki:" + view.rsplit(";", 1)[0]))
        self.assertTrue(native_guest_weapon.valid_primary_shot("light-pistol", view))

    def test_stock_light_ar_family_uses_the_audited_intermediate_fmj_magazine(self):
        ammo = guest_weapon_profiles.FIVE_SIX_FMJ
        self.assertEqual((ammo.caliber, ammo.row, ammo.item, ammo.projectile, ammo.fixture_units, ammo.projectile_count),
                         (2, "5.6Intr_FMJ", "Ammo_IntrRifle_BP", "Projectile_Rifle_Inter", 7, 1))
        family = {profile.kind: profile for profile in guest_weapon_profiles.FIREARMS
                  if profile.blueprint.startswith("Wep_LightAR_")}
        self.assertEqual({kind: profile.blueprint for kind, profile in family.items()}, {
            "light-ar-01": "Wep_LightAR_01", "light-ar-02": "Wep_LightAR_02", "light-ar-03": "Wep_LightAR_03",
            "light-ar-cqc": "Wep_LightAR_CQC", "light-ar-silenced": "Wep_LightAR_Silenced",
        })
        for kind, profile in family.items():
            with self.subTest(kind=kind):
                self.assertIn(kind, native_guest_weapon.PRIMARY_KINDS)
                self.assertTrue(profile.headless_seed)
                self.assertEqual(profile.magazine, guest_weapon_profiles.Magazine(
                    24, 0, 0.1, require_default_payload=True, ammo=ammo, reload_first_stack=True))

    def test_stock_338_rifles_keep_their_action_edges_and_ammo(self):
        gp = guest_weapon_profiles
        profiles = {weapon.kind: weapon.magazine for weapon in gp.FIREARMS}
        ammo = frozenset(round_type.item_path for round_type in (gp.MAGNUM_338_FMJ, gp.MAGNUM_338_AP, gp.MAGNUM_338_FRAG, gp.MAGNUM_338_OP))
        for kind, capacity, action_on_release in (("csr-02", 12, False), ("sniper-04", 10, True)):
            self.assertEqual(gp.AMMO_BY_KIND[kind], ammo)
            self.assertEqual(profiles[kind].capacity, capacity)
            self.assertEqual(profiles[kind].action_on_release, action_on_release)
            self.assertIn(kind, native_guest_weapon.PRIMARY_KINDS)
            self.assertNotIn(kind, gp.STOCK_HELD_FIRE_MAGAZINES)

    def test_held_fire_registry_includes_large_automatic_and_burst_magazines(self):
        magazines = guest_weapon_profiles.STOCK_HELD_FIRE_MAGAZINES
        self.assertEqual(magazines["bizon-01"].capacity, 64)
        self.assertEqual(magazines["light-ar-01"].capacity, 24)
        self.assertEqual(magazines["smg-standard"].capacity, 30)
        self.assertEqual(magazines["smg-03"].burst_length, 3)
        self.assertNotIn("rusty-pistol", magazines)
        self.assertNotIn("sg-71-a", magazines)
        self.assertEqual(magazines["famas"].burst_length, 3)
        self.assertEqual(magazines["lmg-01"].capacity, 100)
        for kind, capacity in (("full-auto-shotgun", 8), ("full-auto-shotgun-02", 24)):
            self.assertEqual(magazines[kind], guest_weapon_profiles.Magazine(
                capacity, 0, 0.16, True, guest_weapon_profiles.TWELVE_GAUGE_DSAPI, reload_first_stack=True))
            self.assertEqual(guest_weapon_profiles.AMMO_BY_KIND[kind],
                             frozenset(ammo.item_path for ammo in guest_weapon_profiles.SHOTGUN_AMMO))
        self.assertIn(guest_weapon_profiles.THIRTY_06_TANDEM.item_path, guest_weapon_profiles.AMMO_BY_KIND["lmg-01"])
        self.assertEqual(guest_weapon_profiles.MAX_HELD_FIRE_ROUNDS, 100)


class NativeGuestInventoryLifecycleTests(unittest.IsolatedAsyncioTestCase):
    async def test_scope_renewal_projects_the_magazine_after_concurrent_unload(self):
        area = "/Game/Classes/Maps/Maps_OverWorld/Observitory_P"
        scope = area, "guest", "A" * 32, "type33-scoped"
        weapon = {"kind": scope[3], "guid": scope[2], "rounds": 1}
        client = SimpleNamespace(guest_primary_input=True, host_session="host", zone_epoch="epoch",
                                 primary_request=None, primary_scope=None, next_primary_renewal=0,
                                 gameplay_seen=1, primary_magazine=None, primary_magazine_attempt=None,
                                 last_game={}, control=Mock(), gameplay={"native_equipped_weapon": weapon})
        client.primary_input_context = lambda active, game: (scope, client.gameplay["native_equipped_weapon"])

        async def command(action, *args, timeout):
            if action == "native-guest-primary-scope":
                client.gameplay["native_equipped_weapon"] = {**weapon, "rounds": 0}
                return {"native_guest_primary_scope": dict(zip(("map", "pawn", "guid", "kind"), scope, strict=True))}
            return {}

        client.bridge = SimpleNamespace(command=AsyncMock(side_effect=command))
        await service.Client.sync_primary_scope(client, True)
        self.assertEqual(client.bridge.command.await_count, 2)
        self.assertEqual(client.bridge.command.await_args.args, ("native-guest-weapon-magazine", *scope, "0"))

    async def test_pump_reload_continues_on_the_same_scoped_item(self):
        guid = "A" * 32
        area = "/Game/Classes/Maps/Maps_OverWorld/Observitory_P"
        kind = "pump-shotgun"
        client = SimpleNamespace(
            last_reload_intent=0, tube_reload=None, stopping=False, host_session="host", zone_epoch="epoch",
            primary_scope=(area, "guest", guid, kind), viewer_role="guest", gameplay_seen=time.monotonic(),
            bridge=SimpleNamespace(input_namespace=uuid.uuid4()), control=Mock(),
            last_game={"map": area, "pawns": {"local": {"name": "guest"}},
                       "native_guest_reload_intent": {
                           "map": area, "pawn": "guest", "sequence": 1, "guid": guid, "barrel": "primary",
                       }},
            gameplay={"native_equipped_weapon": {"kind": kind, "guid": guid}},
            gameplay_action=AsyncMock(return_value={"native_guest_weapon": {"guid": guid, "after": 1, "reserve_after": 2}}),
        )
        intent = client.last_game["native_guest_reload_intent"]
        intent["guid"] = "B" * 32
        await service.Client.service_reload_input(client, True)
        client.gameplay_action.assert_not_awaited()
        self.assertEqual(client.last_reload_intent, 0)

        intent.update(guid=guid)
        client.primary_scope = None
        await service.Client.service_reload_input(client, True)
        client.gameplay_action.assert_not_awaited()
        self.assertEqual(client.last_reload_intent, 0)

        client.primary_scope = (area, "guest", guid, kind)
        await service.Client.service_reload_input(client, True)
        scope, sequence, step, due = client.tube_reload
        self.assertEqual((sequence, step), (1, 1))
        self.assertGreater(due, time.monotonic())
        self.assertEqual(client.gameplay_action.await_args.args[2], f"{guid}@epoch")
        await service.Client.service_reload_input(client, True)
        self.assertEqual(client.gameplay_action.await_count, 1)

        client.tube_reload = scope, sequence, step, time.monotonic() - 1
        await service.Client.service_reload_input(client, True)
        calls = client.gameplay_action.await_args_list
        self.assertEqual(len(calls), 2)
        self.assertNotEqual(calls[0].args[1], calls[1].args[1])
        client.zone_epoch = "next"
        await service.Client.service_reload_input(client, True)
        self.assertIsNone(client.tube_reload)
        self.assertEqual(client.gameplay_action.await_count, 2)

        client.zone_epoch = "epoch"
        client.tube_reload = scope, sequence, step, time.monotonic() - 1
        client.last_game["native_guest_primary_scope"] = {
            "map": area, "pawn": "guest", "guid": guid, "kind": kind, "pump_trigger_held": True,
        }
        await service.Client.service_reload_input(client, True)
        self.assertIsNone(client.tube_reload)
        self.assertEqual(client.gameplay_action.await_count, 2)

    async def test_stock_reload_retries_same_operation_after_disconnect_and_checks_scope(self):
        area, pawn, guid, save = "zone", "pawn", "A" * 32, "b" * 32
        for change in (None, "save", "weapon"):
            with self.subTest(change=change):
                selected = {"map": area, "pawn": pawn, "guid": guid}
                game = {"state": "connected", "map": area, "save_scope": save,
                        "pawns": {"local": {"name": pawn}}, service.NATIVE_RESIDENT_GUEST_STATUS: True,
                        "native_guest_equipment_selection": selected,
                        "native_guest_reload_intent": {**selected, "sequence": 5, "barrel": "primary"}}
                client = service.Client(Mock(), Mock(connected=True, address=("127.0.0.1", 7777)), {},
                                        Mock(input_namespace=uuid.uuid4()))
                client.host_session, client.zone_epoch = "session", "epoch"
                client.last_game = game
                client.expected_zone = area
                client.gameplay = {"native_equipped_weapon": {"kind": "rusty-pistol", "guid": guid}}
                visit = ("session", "epoch", area, pawn)
                client.stock_interaction_scope = lambda: visit if client.transport.connected else None
                host = self.host()
                host.zone_epoch, host.resident_native_host = "epoch", True
                host.native_recipients = lambda: {"character": {"connected": True, "pawn": pawn}}
                ammo, reserve = guest_weapon_profiles.NINE_MM_BALL.item_path, "E" * 32
                proof = {"map": area, "pawn": pawn, "action": "reload", "guid": guid, "ok": True,
                         "status": "equipped", "actor_ammo": 8, "stored_ammo": 8, "before": 6, "after": 8,
                         "reserve_before": 9, "reserve_after": 7, "transfer": f"same@{ammo}@{reserve},9,7"}
                host_bridge = Mock(command=AsyncMock(return_value={
                    "state": "hosting", "map": area, "native_guest_weapon": proof,
                }), local_bridge=None)
                requested = asyncio.Event()
                submitted = []

                async def request(action, operation, target):
                    submitted.append((action, operation, target))
                    result = await native_guest_weapon.perform(
                        host, host_bridge, "character", operation, action, target + "@same-ammo")
                    if len(submitted) == 1:
                        client.transport.connected = False
                        requested.set()
                        raise link.LinkError("link was interrupted after the magazine was refilled")
                    return result

                client.gameplay_action = request
                with patch.object(native_guest_weapon.native_inventory, "retain_guest_save",
                                  new=AsyncMock(return_value=True)):
                    async with asyncio.TaskGroup() as group:
                        group.create_task(client.service_reload_input(True))
                        await asyncio.wait_for(requested.wait(), 1)
                        if change == "save":
                            game["save_scope"] = "c" * 32
                        elif change == "weapon":
                            selected["guid"] = "D" * 32
                        client.transport.connected = True
                if change is None:
                    self.assertEqual(submitted, [submitted[0], submitted[0]])
                    self.assertEqual(client.control.event.call_args.args, ("native_guest_reload_input",))
                else:
                    self.assertEqual(len(submitted), 1)
                self.assertEqual(client.last_reload_intent, 5)
                host_bridge.command.assert_awaited_once()
                self.assertFalse(host.stopping)
                host.checkpoint_native.assert_not_awaited()

    def host(self):
        player_party = party.new_party()
        party.add_player(player_party, "character")
        return SimpleNamespace(
            native_guest=True, native_profile=True, fixtures=False, transitioning=False,
            stopping=False, native_checkpoint_unsafe=False, last_seen=time.monotonic(),
            last_game={"state": "hosting", "map": "zone"},
            native_recipients=lambda: {"character": {"connected": True, "pawn": "exact pawn"}},
            party=player_party, native_pickup=Mock(), control=Mock(),
            checkpoint_native=AsyncMock(),
        )

    async def test_quick_slot_selection_retries_the_same_report_after_a_temporary_refusal(self):
        guid = "A" * 32
        weapon = {"status": "equipped", "guid": guid}
        for refusal in (ValueError("game_snapshot_unavailable"), ValueError("native_actions_busy"),
                        link.LinkError("link is not admitted"), ValueError("native_guest_selection_refused_owner")):
            with self.subTest(refusal=refusal):
                report = {"map": "zone", "pawn": "pawn", "sequence": 1, "guid": guid}
                client = SimpleNamespace(
                    last_game={"map": "zone", "pawns": {"local": {"name": "pawn"}},
                               "native_guest_equipment_selection": report},
                    host_session="session", zone_epoch="visit", expected_zone="zone", stopping=False,
                    bridge=SimpleNamespace(input_namespace=uuid.uuid4()), control=Mock(),
                    gameplay_action=AsyncMock(side_effect=[refusal, {"native_guest_weapon": weapon}]),
                    last_equipment_selection=None, equipment_selection_retry=(None, 0.0),
                )
                with patch.object(native_guest_weapon.time, "monotonic", return_value=10) as clock:
                    await native_guest_weapon.service_equipment_selection(client, True)
                    self.assertIsNone(client.last_equipment_selection)
                    client.control.event.assert_not_called()
                    await native_guest_weapon.service_equipment_selection(client, True)
                    self.assertEqual(client.gameplay_action.await_count, 1)
                    clock.return_value = 11
                    await native_guest_weapon.service_equipment_selection(client, True)
                    await native_guest_weapon.service_equipment_selection(client, True)
                sent, retried = client.gameplay_action.await_args_list
                self.assertEqual(sent, retried)
                self.assertEqual(client.last_equipment_selection, (("session", "visit", "pawn"), 1))
                self.assertEqual(client.equipment_selection_retry, (None, 0.0))
                client.control.event.assert_called_once_with("native_guest_equipment_selected", sequence=1,
                                                             native_guest_weapon=weapon)

    async def test_quick_slot_selection_retries_follow_the_current_pawn(self):
        guid, next_guid = "A" * 32, "B" * 32
        report = {"map": "zone", "pawn": "pawn", "sequence": 1, "guid": guid}
        client = SimpleNamespace(
            last_game={"map": "zone", "pawns": {"local": {"name": "pawn"}},
                       "native_guest_equipment_selection": report},
            host_session="session", zone_epoch="visit", expected_zone="zone", stopping=False,
            bridge=SimpleNamespace(input_namespace=uuid.uuid4()), control=Mock(),
            gameplay_action=AsyncMock(side_effect=[ValueError("game_snapshot_unavailable"),
                                                   ValueError("native_guest_selection_refused_slot")]),
            last_equipment_selection=None, equipment_selection_retry=(None, 0.0),
        )
        with patch.object(native_guest_weapon.time, "monotonic", return_value=10):
            await native_guest_weapon.service_equipment_selection(client, True)
            client.zone_epoch = "new-visit"
            client.last_game["pawns"]["local"]["name"] = "new-pawn"
            await native_guest_weapon.service_equipment_selection(client, True)
            self.assertEqual(client.gameplay_action.await_count, 1)
            report.update(pawn="new-pawn", sequence=2, guid=next_guid)
            await native_guest_weapon.service_equipment_selection(client, True)
            await native_guest_weapon.service_equipment_selection(client, True)
        first, second = client.gameplay_action.await_args_list
        self.assertNotEqual(first.args[1], second.args[1])
        self.assertEqual(second.args[2], f"new-visit@{next_guid}")
        self.assertEqual(client.last_equipment_selection, (("session", "new-visit", "new-pawn"), 2))
        client.control.event.assert_called_once_with("native_guest_equipment_selection_rejected", sequence=2,
                                                     reason="native_guest_selection_refused_slot")

    async def test_quick_slot_selection_uses_the_enrolled_guest_without_a_checkpoint(self):
        host = self.host()
        host.native_zones, host.zone_epoch = True, "current"
        guid = "1" * 32
        proof = {"map": "zone", "action": "select", "pawn": "exact pawn", "guid": guid, "ok": True,
                 "status": "equipped", "actor_ammo": 1, "stored_ammo": 1}
        bridge = SimpleNamespace(command=AsyncMock(return_value={
            "state": "hosting", "map": "zone", "native_guest_weapon": proof,
        }))
        with self.assertRaisesRegex(party.RuleError, "selection_expired"):
            await native_guest_weapon.select_equipment(host, bridge, "character", f"previous@{guid}", "a" * 32)
        bridge.command.assert_not_awaited()

        result = await native_guest_weapon.select_equipment(host, bridge, "character", f"current@{guid}", "a" * 32)
        self.assertEqual(result, {"native_guest_weapon": proof})
        bridge.command.assert_awaited_once_with(native_guest_weapon.SELECT_EQUIPMENT, "exact pawn", guid, timeout=3)
        self.assertFalse(host.native_checkpoint_unsafe)
        self.assertFalse(host.stopping)
        self.assertEqual(host.party["receipts"], {})
        host.checkpoint_native.assert_not_awaited()

    async def test_resident_quick_slot_and_reload_use_authenticated_owner_and_compact_replies(self):
        host = self.host()
        character, pawn, guid, operation = str(uuid.uuid4()), "exact pawn", "A" * 32, "b" * 32
        party.add_player(host.party, character)
        host.native_zones, host.zone_epoch, host.resident_native_host = True, "current", True
        host.native_recipients = lambda: {character: {"connected": True, "pawn": pawn}}
        host.authenticated_guest = lambda peer: ("guest", character) if peer == "peer" else None
        host.guest_leave_pending = lambda peer: False
        host.smg_holds, host.native_requests = None, asyncio.Queue()
        host.native_request_ready = asyncio.Event()
        host.enqueue_native_request = lambda *args: service.Host.enqueue_native_request(host, *args)
        host.native_request_visit = lambda: service.Host.native_request_visit(host)
        host.next_guest_native_request = lambda: service.Host.next_guest_native_request(host)
        host.guest_lease_ids = lambda: {character: "lease"}
        host.pickup_audio = SimpleNamespace(frame=lambda *args, **kwargs: None)
        host.pending_guest_saves = {character: (pawn, {})}

        status = "schema\t1\nseq\t20\nsession\thost\thosting\tzone\t1\t0\nnative-resident-host-status\t1\n"

        async def reply(payload, timeout):
            nonce, action, sent_pawn, item, sent_character, op = payload.decode().strip().split("\t")
            self.assertEqual((action, sent_pawn, item, sent_character, op),
                             (native_guest_weapon.SELECT_EQUIPMENT, pawn, guid, character, "op:" + operation))
            return (native_guest_weapon.REPLY_HEADER + status + f"ack\t{nonce}\taccepted\tstock equipment selected\n"
                    + f"native-guest-weapon\tzone\tselect\t{pawn}\t{guid}\t1\tequipped\t-\t-\t1\t1\t-\t-\t-\t-\n")

        bridge = runtime.Bridge(Path("."), None)
        command = AsyncMock(side_effect=reply)
        bridge.local_bridge = SimpleNamespace(command=command, read_status=Mock(return_value=(
            status + f"native-guest-equipped-weapon\t{pawn}\t{guid}\trusty-pistol\t1\n")))
        host.last_game = bridge.snapshot()
        host.last_game["native_guest_save_retention"] = True
        before = host.last_game

        request = {"action": native_guest_weapon.SELECT_EQUIPMENT, "target": f"current@{guid}", "operation_id": operation, "zone_epoch": "current"}
        self.assertEqual(service.Host.guest_request(host, "unknown", request), {"ok": False, "error": "guest_not_active"})
        rejected = service.Host.guest_request(host, "peer", dict(request, action="native-guest-weapon-fire"))
        self.assertEqual(rejected, {"ok": False, "error": "native_host_action_unavailable"})
        task = asyncio.create_task(service.Host.guest_request(host, "peer", request))
        await asyncio.wait_for(host.native_request_ready.wait(), 1)
        await service.Host.service_guest_native_requests(host, bridge)
        result = await task

        self.assertTrue(result["ok"])
        self.assertEqual(result["native_guest_weapon"]["guid"], guid)
        self.assertIs(host.last_game, before)
        self.assertEqual(host.last_game[native_guest_weapon.EQUIPPED][pawn],
                         {"guid": guid, "kind": "rusty-pistol", "rounds": 1})
        self.assertFalse(host.native_checkpoint_unsafe)
        command.assert_awaited_once()
        host.checkpoint_native.assert_not_awaited()

        ammo_path = "/Game/Classes/Items/Ammo_Pistol_BP.Ammo_Pistol_BP_C"
        reserve = "B" * 32
        reload_operation = "c" * 32

        async def reload_reply(payload, timeout):
            nonce, action, sent_pawn, item, mode, sent_character, op = payload.decode().strip().split("\t")
            self.assertEqual((action, sent_pawn, item, mode, sent_character, op),
                             (native_guest_weapon.RELOAD, pawn, guid, "same-ammo", character, "op:" + reload_operation))
            return (native_guest_weapon.REPLY_HEADER + status + f"ack\t{nonce}\taccepted\tstock reload verified\n"
                    + f"native-guest-weapon\tzone\treload\t{pawn}\t{guid}\t1\tequipped\t1\t8\t8\t8\t-\t9\t2\t{ammo_path}"
                    + f"\tsame@{ammo_path}@{reserve},9,2\n"
                    + f"native-guest-equipped-weapon\t{pawn}\t{guid}\trusty-pistol\t8\t-\t{ammo_path}\n")

        command.side_effect = reload_reply
        request = {"action": native_guest_weapon.RELOAD, "target": f"{guid}@current@same-ammo",
                   "operation_id": reload_operation, "zone_epoch": "current"}
        with self.assertRaisesRegex(party.RuleError, "native_guest_reload_stock_round_required"):
            await native_guest_weapon.perform(host, bridge, character, reload_operation, native_guest_weapon.RELOAD,
                                              f"{guid}@current")
        for _ in range(2):
            task = asyncio.create_task(service.Host.guest_request(host, "peer", request))
            await asyncio.wait_for(host.native_request_ready.wait(), 1)
            await service.Host.service_guest_native_requests(host, bridge)
            result = await task
            self.assertTrue(result["ok"], result)
            self.assertEqual(native_guest_weapon.reload_transfer(result["native_guest_weapon"]),
                             (ammo_path, f"{reserve},9,2"))
        self.assertEqual(command.await_count, 2)
        self.assertEqual(host.last_game[native_guest_weapon.EQUIPPED][pawn]["rounds"], 8)
        self.assertFalse(host.native_checkpoint_unsafe)
        host.checkpoint_native.assert_not_awaited()

        alternate = guest_weapon_profiles.NINE_MM_AP.item_path
        returned, row = "C" * 32, "(Ammo=8)"
        switched_operation = "d" * 32
        transfer = f"switch@{alternate}@{reserve},9,1@{ammo_path}@8@{returned}@{row}"

        async def switch_reply(payload, timeout):
            nonce, *arguments = payload.decode().strip().split("\t")
            self.assertEqual(arguments, [native_guest_weapon.RELOAD, pawn, guid, "primary", alternate,
                                         character, "op:" + switched_operation])
            return (native_guest_weapon.REPLY_HEADER + status + f"ack\t{nonce}\taccepted\tstock reload verified\n"
                    + f"native-guest-weapon\tzone\treload\t{pawn}\t{guid}\t1\tequipped\t0\t8\t8\t8\t-\t9\t1\t{alternate}\t{transfer}\n"
                    + f"native-guest-equipped-weapon\t{pawn}\t{guid}\trusty-pistol\t8\t-\t{alternate}\n")

        command.side_effect = switch_reply
        request = dict(request, target=f"{guid}@current@primary@{alternate}", operation_id=switched_operation)
        task = asyncio.create_task(service.Host.guest_request(host, "peer", request))
        await asyncio.wait_for(host.native_request_ready.wait(), 1)
        await service.Host.service_guest_native_requests(host, bridge)
        result = await task
        self.assertTrue(result["ok"], result)
        self.assertEqual(native_guest_weapon.reload_transfer(result["native_guest_weapon"]),
                         (alternate, f"{reserve},9,1", ammo_path, "8", returned, row))
        self.assertEqual(host.last_game[native_guest_weapon.EQUIPPED][pawn]["ammo_class"], alternate)
        self.assertEqual(command.await_count, 3)
        host.checkpoint_native.assert_not_awaited()

    async def test_selector_choice_retains_the_enrolled_guest_save_without_a_checkpoint(self):
        host = self.host()
        host.native_zones, host.zone_epoch = True, "current"
        host.last_game["native_guest_save_retention"] = True
        host.pending_guest_saves = {}
        host.queue_guest_save = Mock()
        guid = "1" * 32
        current = {"state": "hosting", "map": "zone"}
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[current, {**current, "ack": {"message": "semi"}}]))
        for target in (f"previous@{guid}@semi", f"current@{guid}@burst"):
            with self.assertRaisesRegex(party.RuleError, "fire_mode_expired"):
                await native_guest_weapon.store_fire_mode(host, bridge, "character", target)
        bridge.command.assert_not_awaited()

        result = await native_guest_weapon.store_fire_mode(host, bridge, "character", f"current@{guid}@semi")
        self.assertEqual(result, {"guid": guid, "fire_mode": "semi"})
        self.assertEqual(bridge.command.await_args_list[0].args, ("native-guest-save-retain", "exact pawn", "character"))
        self.assertEqual(bridge.command.await_args_list[1].args,
                         (native_guest_weapon.SET_FIRE_MODE, "exact pawn", guid, "semi"))
        host.queue_guest_save.assert_called_once_with("character", "exact pawn")
        host.checkpoint_native.assert_not_awaited()

    async def test_lost_compact_fire_reply_recovers_without_overwriting_the_world_frame(self):
        host = self.host()
        pawn, guid = "exact pawn", "1" * 32
        action = "native-guest-weapon-fire"
        scope = "session\thost\thosting\tzone\t1\t0\n"
        def equipped(rounds):
            return f"native-guest-equipped-weapon\t{pawn}\t{guid}\trusty-pistol\t{rounds}\t-\t-\n"
        def frame(sequence, rounds):
            return (f"schema\t1\nseq\t{sequence}\n" + scope + f"native-guest-save\tbound\t{pawn}\n"
                    + "wallet\t50\n" + equipped(rounds))
        attempts = []

        async def reply(payload, timeout):
            nonce, sent, owner, weapon, operation = payload.decode().strip().split("\t")
            self.assertEqual((sent, owner, weapon, operation), (action, pawn, guid, "op:" + "a" * 32))
            attempts.append(nonce)
            if len(attempts) == 1:
                self.assertEqual(timeout, .75)
                raise TimeoutError()
            self.assertEqual(timeout, 5)
            return (native_guest_weapon.REPLY_HEADER + "schema\t1\nseq\t40\n" + scope
                    + f"ack\t{nonce}\taccepted\tguest shot\n" + equipped(7)
                    + f"native-guest-weapon\tzone\tfire\t{pawn}\t{guid}\t1\tequipped\t8\t7\t7\t7\t1\t-\t-\t-\n")
        bridge = runtime.Bridge(Path("."), None)
        command = AsyncMock(side_effect=reply)
        bridge.local_bridge = SimpleNamespace(command=command, read_status=Mock(return_value=frame(40, 8)))
        host.last_game = bridge.snapshot()
        host.last_game["native_guest_save_retention"] = True
        host.pending_guest_saves = {"character": (pawn, {})}

        result = await native_guest_weapon.perform(host, bridge, "character", "a" * 32, action, guid)
        self.assertEqual(result["native_guest_weapon"]["after"], 7)
        self.assertLess(result[native_guest_weapon.REPLY_BYTES], 600)
        self.assertTrue(result[native_guest_weapon.REPLY_RECOVERED])
        self.assertEqual(len(set(attempts)), 2)
        self.assertEqual(host.last_game["native_wallet"], 50)
        self.assertEqual(host.last_game[native_guest_weapon.EQUIPPED][pawn]["rounds"], 7)
        self.assertEqual(bridge.snapshot()[native_guest_weapon.EQUIPPED][pawn]["rounds"], 7)
        self.assertIsNone(bridge._local_status)
        bridge.local_bridge.read_status.return_value = frame(41, 6)
        self.assertEqual(bridge.snapshot()[native_guest_weapon.EQUIPPED][pawn]["rounds"], 6)
        self.assertEqual(await native_guest_weapon.perform(host, bridge, "character", "a" * 32, action, guid), result)
        self.assertEqual(command.await_count, 2)
        host.checkpoint_native.assert_not_awaited()

    async def test_malformed_selection_receipt_recovers_without_stopping_host(self):
        action, pawn, guid, operation = native_guest_weapon.SELECT_EQUIPMENT, "exact pawn", "1" * 32, "a" * 32
        for malformed, failed in (("ticket", False), ("missing weapon", False),
                                  ("generic", False), ("ticket", True)):
            with self.subTest(malformed=malformed, failed=failed):
                host = self.host()
                host.native_zones, host.zone_epoch = True, "epoch"
                host.last_game["native_guest_save_retention"] = True
                host.pending_guest_saves = {"character": (pawn, {})}
                bridge = runtime.Bridge(Path("."), None)

                async def reply(payload, timeout):
                    nonce, *arguments = payload.decode().strip().split("\t")
                    self.assertEqual(arguments, [action, pawn, guid, "character", "op:" + operation])
                    bad_reply = failed or command.await_count == 1
                    ack = "0" * 32 if bad_reply and malformed == "ticket" else nonce
                    prefix = "" if bad_reply and malformed == "generic" else native_guest_weapon.REPLY_HEADER
                    raw = (prefix + "schema\t1\nseq\t10\nsession\thost\thosting\tzone\t1\t0\n"
                           + f"ack\t{ack}\taccepted\tguest selection\n")
                    if not bad_reply or malformed == "ticket":
                        raw += f"native-guest-weapon\tzone\tselect\t{pawn}\t{guid}\t1\tequipped\t-\t-\t1\t1\t-\t-\t-\t-\n"
                    return raw

                command = AsyncMock(side_effect=reply)
                bridge.local_bridge = SimpleNamespace(command=command)
                selection = native_guest_weapon.select_equipment(
                    host, bridge, "character", f"epoch@{guid}", operation, resident=True)
                if failed:
                    with self.assertRaisesRegex(party.RuleError, "^native_guest_weapon_reply_unavailable$"):
                        await selection
                else:
                    result = await selection
                    self.assertTrue(result[native_guest_weapon.REPLY_RECOVERED])
                    self.assertEqual(result["native_guest_weapon"]["guid"], guid)
                self.assertEqual(command.await_count, 2)
                self.assertFalse(host.stopping)
                self.assertFalse(host.native_checkpoint_unsafe)
                host.checkpoint_native.assert_not_awaited()

    async def test_preflight_denies_weapon_request_without_stopping_host(self):
        for action, target, refusal in (
            ("fire", "1" * 32, "guest_weapon_refused_detached_save"),
            ("equip", "1" * 32, "guest_weapon_refused_detached_save"),
            ("reload", "equipped", "guest_weapon_refused_detached_save"),
            ("fire", "1" * 32, "A native weapon operation needs an exact guest and item GUID"),
            ("reload", "equipped", "The matched native weapon add-on is unavailable"),
        ):
            with self.subTest(action=action, refusal=refusal):
                host = self.host()
                bridge = SimpleNamespace(command=AsyncMock(side_effect=RuntimeError(refusal)))
                with self.assertRaisesRegex(party.RuleError, f"^{refusal}$"):
                    await native_guest_weapon.perform(host, bridge, "character", "a" * 32,
                                                      f"native-guest-weapon-{action}", target)
                bridge.command.assert_awaited_once_with(f"native-guest-weapon-{action}", "exact pawn", target, timeout=5)
                self.assertFalse(host.stopping)
                self.assertFalse(host.native_checkpoint_unsafe)
                self.assertEqual(host.party["receipts"], {})
                host.checkpoint_native.assert_not_awaited()

    async def test_native_reload_requires_in_memory_save_custody(self):
        host = self.host()
        host.zone_epoch = "current"
        bridge = SimpleNamespace(command=AsyncMock())
        target = f"{'1' * 32}@current@same-ammo"
        with self.assertRaisesRegex(party.RuleError, "^native_guest_reload_memory_scope_unavailable$"):
            await native_guest_weapon.perform(host, bridge, "character", "a" * 32, native_guest_weapon.RELOAD, target)
        bridge.command.assert_not_awaited()
        host.checkpoint_native.assert_not_awaited()
        self.assertFalse(host.stopping)
        self.assertFalse(host.native_checkpoint_unsafe)

    async def test_quick_slot_selection_denies_detached_save_loss_without_stopping_host(self):
        host = self.host()
        host.native_zones, host.zone_epoch = True, "current"
        guid = "1" * 32
        bridge = SimpleNamespace(command=AsyncMock(side_effect=RuntimeError("guest_weapon_refused_detached_save")))

        with self.assertRaisesRegex(party.RuleError, "^guest_weapon_refused_detached_save$"):
            await native_guest_weapon.select_equipment(host, bridge, "character", f"current@{guid}", "a" * 32)

        bridge.command.assert_awaited_once_with(native_guest_weapon.SELECT_EQUIPMENT, "exact pawn", guid, timeout=3)
        self.assertFalse(host.stopping)
        self.assertFalse(host.native_checkpoint_unsafe)
        self.assertEqual(host.party["receipts"], {})
        host.checkpoint_native.assert_not_awaited()

    async def test_trigger_view_is_scoped_to_the_current_visit(self):
        host = self.host()
        host.zone_epoch = "current"
        guid, operation = "1" * 32, "a" * 32
        action = "native-guest-weapon-fire"
        direction = "0.600000,-0.800000,0.000000"
        eye, target, muzzle = "7.000,9.000,1100.000", "607.000,-791.000,1100.000", "53.000,-32.000,1094.000"
        shot = f"{direction};{eye};{target};{muzzle}"
        bridge = SimpleNamespace(command=AsyncMock(return_value={
            "state": "hosting", "map": "zone",
            "native_guest_weapon": {"map": "zone", "action": "fire", "pawn": "exact pawn", "guid": guid,
                                    "ok": True, "status": "equipped", "actor_ammo": 5, "stored_ammo": 5,
                                    "before": 6, "after": 5, "projectiles": 1},
        }))
        for invalid in (f"{guid}@previous@{shot}", f"{guid}@current@0.000000,0.000000,0.000000",
                        f"{guid}@current@{direction};{eye}", f"{guid}@current@{direction};{eye};1e10,0,0"):
            with self.assertRaisesRegex(party.RuleError, "view_unqualified"):
                await native_guest_weapon.perform(host, bridge, "character", operation, action, invalid)
        bridge.command.assert_not_awaited()

        result = await native_guest_weapon.perform(host, bridge, "character", operation, action,
                                                   f"{guid}@current@{shot}")
        bridge.command.assert_awaited_once_with(action, "exact pawn", guid, shot, timeout=5)
        self.assertEqual(result["native_guest_trigger_direction"], direction)
        self.assertEqual(result["native_guest_trigger_view"], {"eye": eye, "target": target, "muzzle": muzzle})
        with self.assertRaisesRegex(party.RuleError, "operation_id_conflict"):
            await native_guest_weapon.perform(host, bridge, "character", operation, action,
                                              f"{guid}@current@{direction};{eye};{target}")

    async def test_missing_acknowledgment_keeps_host_checkpoint_unsafe(self):
        host = self.host()
        bridge = SimpleNamespace(command=AsyncMock(side_effect=TimeoutError("missing acknowledgment")))
        with self.assertRaises(TimeoutError):
            await native_guest_weapon.perform(host, bridge, "character", "a" * 32,
                                              "native-guest-weapon-fire", "1" * 32)
        self.assertTrue(host.stopping)
        self.assertTrue(host.native_checkpoint_unsafe)
        host.checkpoint_native.assert_not_awaited()

    async def test_native_command_rejection_before_ticket_keeps_weapon_host_active(self):
        for action in ("native-guest-weapon-fire", "native-guest-weapon-reload", native_guest_weapon.SELECT_EQUIPMENT):
            with self.subTest(action=action):
                host = self.host()
                host.native_zones, host.zone_epoch = True, "epoch"
                bridge = runtime.Bridge(Path("."), None)
                library = Mock()
                library.SilverfishBridgeSubmitV1.return_value = 0
                bridge.local_bridge = LocalBridge(library)
                guid = "1" * 32

                with self.assertRaisesRegex(party.RuleError, "could not queue the local co-op command"):
                    if action == native_guest_weapon.SELECT_EQUIPMENT:
                        await native_guest_weapon.select_equipment(host, bridge, "character", f"epoch@{guid}", "a" * 32)
                    else:
                        await native_guest_weapon.perform(host, bridge, "character", "a" * 32, action, guid)

                library.SilverfishBridgeSubmitV1.assert_called_once()
                library.SilverfishBridgeWaitV1.assert_not_called()
                library.SilverfishBridgeCancelV1.assert_not_called()
                self.assertFalse(host.stopping)
                self.assertFalse(host.native_checkpoint_unsafe)
                self.assertEqual(host.party["receipts"], {})
                host.checkpoint_native.assert_not_awaited()

    async def test_failed_native_shot_readback_keeps_host_checkpoint_unsafe(self):
        host = self.host()
        guid = "1" * 32
        bridge = SimpleNamespace(command=AsyncMock(return_value={
            "state": "hosting", "map": "zone",
            "native_guest_weapon": {"map": "zone", "action": "fire", "pawn": "exact pawn", "guid": guid,
                                    "ok": False, "status": "mutation_unverified_guest_weapon_shot"},
        }))
        with self.assertRaisesRegex(RuntimeError, "mutation_unverified_guest_weapon_shot"):
            await native_guest_weapon.perform(host, bridge, "character", "a" * 32, "native-guest-weapon-fire", guid)
        self.assertTrue(host.stopping)
        self.assertEqual(host.session_stop_reason, 'native_guest_weapon_verification_failed')
        host.control.event.assert_called_once()
        self.assertTrue(host.native_checkpoint_unsafe)
        host.checkpoint_native.assert_not_awaited()

    async def test_verified_weapon_shot_requires_exact_guest_checkpoint(self):
        guid, operation = "1" * 32, "a" * 32
        proof = {"map": "zone", "action": "fire", "pawn": "exact pawn", "guid": guid, "ok": True,
                 "status": "equipped", "actor_ammo": 5, "stored_ammo": 5, "before": 6, "after": 5, "projectiles": 1}
        for missing in (False, True):
            with self.subTest(missing=missing):
                host = self.host()
                bridge = SimpleNamespace(command=AsyncMock(return_value={
                    "state": "hosting", "map": "zone", "native_guest_weapon": proof,
                }))
                if missing:
                    host.checkpoint_native.side_effect = RuntimeError("Required native guest frame is unavailable")
                    with self.assertRaisesRegex(RuntimeError, "Required native guest frame"):
                        await native_guest_weapon.perform(host, bridge, "character", operation,
                                                          "native-guest-weapon-fire", guid)
                    self.assertTrue(host.stopping)
                    self.assertTrue(host.native_checkpoint_unsafe)
                    self.assertNotIn("character", host.party["receipts"])
                else:
                    result = await native_guest_weapon.perform(host, bridge, "character", operation,
                                                               "native-guest-weapon-fire", guid)
                    self.assertEqual(result["native_guest_weapon"], proof)
                    self.assertEqual(host.party["receipts"]["character"][0]["id"], operation)
                    self.assertFalse(host.native_checkpoint_unsafe)
                self.assertEqual(host.checkpoint_native.await_args.kwargs,
                                 {"require_guest_frames": frozenset({"character"})})

    async def test_weapon_inspection_does_not_checkpoint(self):
        host = self.host()
        guid = "1" * 32
        proof = {"map": "zone", "action": "inspect", "pawn": "exact pawn", "guid": guid, "ok": True,
                 "status": "backpack", "actor_ammo": -1, "stored_ammo": 6}
        bridge = SimpleNamespace(command=AsyncMock(return_value={
            "state": "hosting", "map": "zone", "native_guest_weapon": proof,
        }))
        self.assertEqual(await native_guest_weapon.perform(host, bridge, "character", "a" * 32,
                                                            "native-guest-weapon-inspect", guid),
                         {"native_guest_weapon": proof})
        host.checkpoint_native.assert_not_awaited()

    async def test_nine_projectile_receipt_requires_same_authenticated_equipped_shotgun(self):
        guid, operation = "1" * 32, "a" * 32
        proof = {"map": "zone", "action": "fire", "pawn": "exact pawn", "guid": guid, "ok": True,
                 "status": "equipped", "actor_ammo": 5, "stored_ammo": 5, "before": 6, "after": 5, "projectiles": 9}
        slugs = guest_weapon_profiles.TWELVE_GAUGE_SLUGS.item_path
        dragon = guest_weapon_profiles.TWELVE_GAUGE_DRAGON_BREATH.item_path
        for pawn, kind, equipped_guid, ammo, count, accepted in (
            ("exact pawn", "sg-71-a", guid, None, 9, True),
            ("exact pawn", "sg-71-a", "2" * 32, None, 9, False),
            ("other pawn", "sg-71-a", guid, None, 9, False),
            ("exact pawn", "pistol", guid, dragon, 12, False),
            ("exact pawn", "sg-71-a", guid, None, 1, False),
            ("exact pawn", "sg-71-a", guid, None, 8, False),
            ("exact pawn", "sg-71-a", guid, slugs, 1, True),
            ("exact pawn", "sg-71-a", guid, slugs, 9, False),
            ("exact pawn", "sg-71-a", guid, dragon, 12, True),
        ):
            with self.subTest(pawn=pawn, kind=kind, equipped_guid=equipped_guid, ammo=ammo, count=count):
                host = self.host()
                observed = dict(proof, projectiles=count)
                bridge = SimpleNamespace(command=AsyncMock(return_value={
                    "state": "hosting", "map": "zone", "native_guest_weapon": observed,
                    "native_guest_equipped_weapons": {pawn: {"kind": kind, "guid": equipped_guid, "ammo_class": ammo}},
                }))
                request = native_guest_weapon.perform(
                    host, bridge, "character", operation, "native-guest-weapon-fire", guid
                )
                if accepted:
                    self.assertEqual((await request)["native_guest_weapon"], observed)
                    self.assertEqual(host.checkpoint_native.await_args.kwargs,
                                     {"require_guest_frames": frozenset({"character"})})
                else:
                    with self.assertRaisesRegex(RuntimeError, "projectile count"):
                        await request
                    self.assertTrue(host.native_checkpoint_unsafe)
                    self.assertTrue(host.stopping)
                    host.checkpoint_native.assert_not_awaited()

    async def test_verified_bandage_consumption_requires_exact_guest_checkpoint(self):
        guid, operation = "1" * 32, "b" * 32
        proof = {"state": "used", "map": "zone", "pawn": "exact pawn", "guid": guid,
                 "quantity_before": 2, "quantity_after": 1, "health_before": 25, "health_after": 25,
                 "regen_before": 25, "regen_after": 52, "max_health": 100, "hemophilia": True}
        for missing in (False, True):
            with self.subTest(missing=missing):
                host = self.host()
                bridge = SimpleNamespace(command=AsyncMock(return_value={
                    "state": "hosting", "map": "zone", "native_guest_bandage": proof,
                }))
                if missing:
                    host.checkpoint_native.side_effect = (5, RuntimeError("Required native guest frame is unavailable"))
                    with self.assertRaisesRegex(RuntimeError, "Required native guest frame"):
                        await native_guest_consumable.use(host, bridge, "character", guid, operation)
                    self.assertTrue(host.stopping)
                    self.assertTrue(host.native_checkpoint_unsafe)
                    self.assertNotIn("character", host.party["receipts"])
                    host.native_pickup.forget_committed_row.assert_not_called()
                else:
                    result = await native_guest_consumable.use(host, bridge, "character", guid, operation)
                    self.assertEqual(result["native_guest_bandage"], proof)
                    self.assertEqual(host.party["receipts"]["character"][0]["id"], operation)
                    self.assertFalse(host.native_checkpoint_unsafe)
                    host.native_pickup.forget_committed_row.assert_called_once_with("character", guid)
                before, after = host.checkpoint_native.await_args_list
                self.assertEqual(before.args, (bridge,))
                self.assertEqual(before.kwargs, {})
                self.assertEqual(after.kwargs, {"require_guest_frames": frozenset({"character"})})

    async def test_starter_bag_awards_only_after_typed_checkpoint_and_replays_once(self):
        action = native_guest_consumable.STARTER_BAG
        key = native_guest_consumable.RESULT[action]
        guid, operation, award = "1" * 32, "b" * 32, "A" * 32
        proof = {"state": "used", "map": "zone", "pawn": "exact pawn", "guid": guid,
                 "quantity_before": 1, "quantity_after": 0, "awarded_guids": [award],
                 "class_path": native_guest_consumable.STARTER_BAGS["random"]}
        for verified in (True, False):
            with self.subTest(verified=verified):
                host = self.host()
                host.last_game["native_paired_save_capture"] = True
                bridge = SimpleNamespace(command=AsyncMock(return_value={
                    "state": "hosting", "map": "zone",
                    key: proof if verified else dict(proof, awarded_guids=[award, guid]),
                }))
                pending = native_guest_consumable.use(host, bridge, "character", guid, operation, action=action)
                if not verified:
                    with self.assertRaisesRegex(RuntimeError, "exact stock rewards"):
                        await pending
                    self.assertTrue(host.stopping)
                    self.assertNotIn("character", host.party["receipts"])
                    host.native_pickup.forget_committed_row.assert_not_called()
                    host.checkpoint_native.assert_awaited_once_with(bridge)
                    continue
                result = await pending
                self.assertEqual(result, {key: proof})
                self.assertEqual(host.checkpoint_native.await_args.kwargs,
                                 {"require_guest_frames": frozenset({"character"}), "typed_inventory": True})
                self.assertEqual(await native_guest_consumable.use(host, bridge, "character", guid, operation,
                                                                  action=action), result)
                bridge.command.assert_awaited_once_with(action, "exact pawn", guid, timeout=6)

    def test_starter_bag_bridge_receipt_rejects_repeated_and_wrong_award_identities(self):
        area = "/Game/Map"
        source, award = "1" * 32, "A" * 32
        fields = [native_guest_consumable.STARTER_BAG, "used", area, "Player_FP_C /Game/Map.ExactPawn",
                  source, "hyperrandom", award]
        parsed = native_guest_consumable.parse_starter_bag(fields)
        self.assertEqual(parsed["class_path"], native_guest_consumable.STARTER_BAGS["hyperrandom"])
        self.assertEqual(parsed["awarded_guids"], [award])
        for invalid in (source, award + "," + award, award + ",", ""):
            with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                native_guest_consumable.parse_starter_bag(fields[:-1] + [invalid])

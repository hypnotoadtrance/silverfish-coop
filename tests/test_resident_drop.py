"""Verify the drag-and-drop package layout offline."""

import asyncio
from hashlib import sha256
import json
import os
from pathlib import Path
from tempfile import TemporaryDirectory
import threading
import unittest
from unittest.mock import patch
from zipfile import ZipFile

from bootstrap import install_stage, install_stock, release_bundle, release_setup, resident_boot_config, resident_drop, resident_install
from tools.silverfish import runtime, service, steam_session


class ForegroundStockTests(unittest.IsolatedAsyncioTestCase):
    async def test_foreground_stock_prewarm_leaves_title_reactive_and_gates_admission(self):
        with TemporaryDirectory() as directory:
            root = Path(directory).resolve()
            work, game = root / "work", root / "game"
            work.mkdir()
            paths = [game / relative for relative in runtime.STOCK_BUILD_FILES]
            digest = sha256()
            for path in paths:
                path.parent.mkdir(parents=True, exist_ok=True)
                data = path.name.encode("ascii")
                path.write_bytes(data)
                digest.update(sha256(data).digest())
            runtime.write_json(game / runtime.PORTABLE_STAGE_MANIFEST, {
                "schema": 1, "native_foreground": True, "lua_files": {}, "game_build": digest.hexdigest(),
            })
            loop, started = asyncio.get_running_loop(), asyncio.Event()
            resume = threading.Event()
            file_hash = runtime._file_sha256
            reads = []

            def hash_stock(path):
                reads.append(path)
                if len(reads) == 1:
                    loop.call_soon_threadsafe(started.set)
                    if not resume.wait(4):
                        raise RuntimeError("The event loop blocked during a stock hash")
                return file_hash(path)

            with (runtime.installed_content(work, game), patch.object(runtime, "_file_sha256", side_effect=hash_stock),
                  runtime.prewarm_foreground_stock(work)):
                admission = asyncio.create_task(runtime.network_stock_ready())
                try:
                    await asyncio.wait_for(started.wait(), 3)
                    self.assertFalse(admission.done())
                finally:
                    resume.set()
                self.assertTrue(await admission)
                self.assertTrue(await runtime.network_stock_ready())
                self.assertEqual(reads, paths)
                paths[-1].write_bytes(b"replaced cooked content")
                self.assertFalse(await runtime.network_stock_ready())


class ResidentDropTests(unittest.TestCase):
    def setUp(self):
        directory = self.enterContext(TemporaryDirectory())
        self.root = Path(directory).resolve()
        self.game = self.root / "stock"
        self.shipping = self.write(self.game / runtime.SHIPPING, b"test stock executable")
        self.write(self.game / "SilverFish.exe", b"launcher")
        self.write_stock(self.game)
        shipping_sha = sha256(self.shipping.read_bytes()).hexdigest()
        self.enterContext(patch.object(resident_drop, "_SHIPPING_SHA256", shipping_sha))
        self.enterContext(patch.object(resident_install, "_GAME_BUILD", runtime.stock_game_build(self.game)))

        gameplay = bytearray(96)
        gameplay[:2] = b"MZ"
        gameplay[60:64] = b"\x40\x00\x00\x00"
        gameplay[64:70] = b"PE\0\0\x64\x86"
        gameplay[87] = 0x20
        gameplay[88:90] = b"\x0b\x02"
        symbols = resident_drop._REQUIRED_GAMEPLAY_BINDINGS + resident_drop._FOREGROUND_BINDINGS
        symbols += (
            "SilverfishHostPauseFixtureSubmitV1", "SilverfishHostPauseFixtureResultV1",
            "SilverfishZoneTravelFixtureSubmitV1", "SilverfishZoneTravelFixtureCopyV1",
        )
        gameplay.extend(b"\0".join(name.encode("ascii") for name in symbols) + b"\0")
        gameplay.extend(self.provenance("gameplay"))
        self.gameplay = self.write(self.root / "native.dll", gameplay)

        self.ue4ss = self.root / "UE4SS"
        pins = install_stock.UE4SS_OFFICIAL.copy()
        for relative, contents in ((runtime.CPP_RUNTIME_DLL, b"loader"), (install_stock.PROXY, b"proxy"),
                                   (install_stock.SETTINGS, b"settings")):
            self.write(self.ue4ss / relative, contents)
            pins[relative] = sha256(contents).hexdigest()
        self.enterContext(patch.object(install_stock, "UE4SS_OFFICIAL", pins))
        self.write(self.ue4ss / "ue4ss/LICENSE", b"notice")

        self.scripts = {
            "main.lua": b"return true\r\n",
            "authored_zone_maps.lua": b"return {}\n",
            "authored_wall_routes.lua": b"return {}\n",
        }
        sources = {f"mod/SilverfishCoop/Scripts/{name}": data for name, data in self.scripts.items()}
        sources["mod/SilverfishCoop/Scripts/authored_loot_registry.lua"] = b"return {}\n"
        sources["mod/SilverfishCoop/Scripts/native_host_save_source.lua"] = b"return {}\n"
        sources["mod/SilverfishCoop/Scripts/native_roster_source.lua"] = b"return {}\n"
        self.sources = self.enterContext(patch.object(release_bundle, "_sources", return_value=sources))
        manifest = b'{"schema":1}'
        self.runtime_folder = "runtime-" + sha256(manifest).hexdigest()[:16]
        self.runtime = {f"{release_setup.RUNTIME}/{install_stage.MANIFEST}": manifest,
                        f"{release_setup.RUNTIME}/python314.dll": b"python dll"}
        self.embedded = b"MZ" + "resident-portable.json\0resident-install.json".encode("utf-16-le")
        self.embedded += self.provenance("embedded")
        self.packed = self.enterContext(patch.object(release_bundle, "_runtime",
                                                    return_value=(self.runtime, self.embedded)))

    def write(self, path, contents):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(contents)
        return path

    def write_stock(self, game):
        self.write(game / runtime.SHIPPING, b"test stock executable")
        for name in runtime.STOCK_PACKAGES:
            self.write(game / runtime.PAKS / name, name.encode("ascii"))

    def provenance(self, name, *, profile="Game__Shipping__Win64", revision="a" * 40):
        return f"SilverfishReleaseProvenanceV1|{name}|{profile}|{revision}\0".encode("ascii")

    def assemble(self, filename, *, include_loader=False, steam_api=None, signatures=None, **options):
        return resident_drop.assemble(
            self.root / filename, version="fixture-1", revision="a" * 40, shipping=self.shipping,
            cpp_addon=self.gameplay, embedded_addon=self.root / "embedded.dll",
            embedded_runtime=self.root / "runtime", ue4ss=self.ue4ss,
            signatures=signatures, include_loader=include_loader, steam_api=steam_api, **options,
        )

    def private_replica(self, name="private-stock"):
        game, work = self.root / name, self.root / "private-work"
        stock = sha256(sha256(self.shipping.read_bytes()).digest())
        self.write(game / runtime.SHIPPING, self.shipping.read_bytes())
        for filename in runtime.STOCK_PACKAGES:
            body = filename.encode()
            self.write(game / runtime.PAKS / filename, body)
            stock.update(sha256(body).digest())
        self.enterContext(patch.object(resident_drop, "_GAME_BUILD", stock.hexdigest()))
        self.enterContext(patch.object(runtime, "qualified_authored_routes", return_value=True))
        self.enterContext(patch.object(install_stage, "_verify"))
        result = self.assemble("private.zip", include_loader=True, native_only=True,
                               native_proof=("SELECTABLE_ROLE", "STOCK_INVENTORY", "STOCK_ZONE_TRAVEL", "STOCK_EXIT_WALL",
                                             "STOCK_MUSHROOM", "STOCK_LOCKPICK", "STOCK_JAMMER", "STOCK_GUEST_CLOCK",
                                             "STOCK_SCRIPTED_TRAVEL", "STOCK_MELEE",
                                             "CROSSROADS_TRANSPORT"))
        with ZipFile(result["file"]) as archive:
            archive.extractall(game)
        work.mkdir()
        mods = game / runtime.SHIPPING.parent / "ue4ss" / "Mods"
        return result, game, work, mods

    def test_private_native_archive_and_activation_consume_pinned_isolated_profile(self):
        result, game, work, mods = self.private_replica()
        embedded = mods / install_stage.MOD
        stage = runtime.read_json(game / runtime.PORTABLE_STAGE_MANIFEST)
        boot = runtime.read_json(embedded / runtime.PRIVATE_NATIVE_DESCRIPTOR)
        self.assertTrue(stage["private_native"])
        self.assertEqual(stage["lua_files"], {})
        self.assertEqual(boot["runtime_manifest_sha256"], result["runtime_manifest_sha256"])
        self.assertFalse((embedded / "resident-portable.json").exists())
        self.assertFalse((embedded / resident_boot_config.DESCRIPTOR).exists())
        self.assertFalse((mods / "SilverfishCoop").exists())
        self.assertTrue((embedded / "runtime/python314.dll").is_file())
        self.assertNotIn("mod/SilverfishCoop/Scripts/main.lua", self.sources.call_args.kwargs["fixed_sources"])
        self.assertIs(self.sources.call_args.kwargs["include_lua"], False)
        with ZipFile(result["file"]) as archive:
            self.assertFalse(any(name.casefold().endswith(".lua") for name in archive.namelist()))

        with self.assertRaisesRegex(ValueError, "matches the installed stage"):
            resident_boot_config.configure(game, work, isolated=True, bind="127.0.0.1")
        with self.assertRaisesRegex(ValueError, "isolated loopback"):
            resident_boot_config.configure(game, work, native_only=True, isolated=True)
        self.assertFalse((work / "titles").exists())
        destination = resident_boot_config.configure(game, work, native_only=True, isolated=True, bind="127.0.0.1")
        configured = runtime.read_json(destination)
        self.assertEqual(set(configured), {"schema", "work", "seat", "campaign", "shipping_sha256",
                                           "bind", "port", "isolated", "features"})
        self.assertEqual(configured["features"], boot["features"])
        for name in ("HEADLESS", "NATIVE_SELECTABLE_ROLE", "NATIVE_TITLE_FORMS", "NATIVE_LOOT",
                     "NATIVE_CAMPAIGN_NPC", "NATIVE_CAMPAIGN_NPC_NOTDEER", "NATIVE_CROSSROADS_ROSTER",
                     "NATIVE_GUEST_RELOAD_INPUT", "NATIVE_INVENTORY_VIEW", "NATIVE_STOCK_INVENTORY_PROOF",
                     "NATIVE_STOCK_ZONE_TRAVEL_PROOF", "NATIVE_STOCK_EXIT_WALL_PROOF", "NATIVE_STOCK_MUSHROOM_PROOF",
                     "NATIVE_STOCK_LOCKPICK_PROOF", "NATIVE_STOCK_JAMMER_PROOF", "NATIVE_STOCK_GUEST_CLOCK_PROOF",
                     "NATIVE_STOCK_SCRIPTED_TRAVEL_PROOF", "NATIVE_STOCK_MELEE_PROOF",
                     "NATIVE_CROSSROADS_TRANSPORT_PROOF"):
            self.assertEqual(configured["features"]["SILVERFISH_COOP_" + name], "1")
        self.assertEqual(configured["features"]["SILVERFISH_COOP_NATIVE_EXPANDED_ZONES"], "1")
        self.assertNotIn("SILVERFISH_COOP_NATIVE_GUEST_PRIMARY_INPUT", configured["features"])
        self.assertTrue((work / "titles/local/game-user").is_dir())
        self.assertTrue((work / "titles/local/run/game-bridge").is_dir())

        arguments = ("SilverFish-Win64-Shipping.exe", "-SilverfishCoopIsolated", "-RenderOffScreen", "-NoSteam")
        with runtime.installed_content(work, game):
            with patch.dict(os.environ, boot["features"], clear=True):
                runtime.verify_installed_lua(work, argv=arguments)
                self.assertRegex(runtime.staged_build(work), r"^[0-9a-f]{64}$")
                self.assertTrue(service.guest_engine_options(work, {"native_zones": True})["guest_clock"])
                with self.assertRaisesRegex(ValueError, "isolated offline"):
                    runtime.verify_installed_lua(work, argv=arguments[:-1])
                with patch.dict(os.environ, {"SILVERFISH_COOP_NATIVE_HOST_STATUS": "1"}):
                    with self.assertRaisesRegex(ValueError, "different feature flags"):
                        runtime.verify_installed_lua(work, argv=arguments)

    def test_private_native_refuses_leftover_script_or_descriptor_before_activation(self):
        _, game, work, mods = self.private_replica()
        def configure_private():
            return resident_boot_config.configure(game, work, native_only=True, isolated=True, bind="127.0.0.1")

        activation = self.write(mods / "mods.txt", b"SilverfishCoop : 1 ; previous activation\n")
        with self.assertRaisesRegex(ValueError, "enabled co-op Lua"):
            configure_private()
        activation.unlink()
        script = self.write(mods / "ScriptMod/Scripts/main.lua", b"return true")
        self.write(mods / "ScriptMod/enabled.txt", b"")
        with self.assertRaisesRegex(ValueError, "enabled UE4SS Lua"):
            configure_private()
        (script.parent.parent / "enabled.txt").unlink()
        portable = self.write(mods / install_stage.MOD / "resident-portable.json", b"{}")
        with self.assertRaisesRegex(ValueError, "existing portable bootstrap"):
            configure_private()
        portable.unlink()
        descriptor = mods / install_stage.MOD / runtime.PRIVATE_NATIVE_DESCRIPTOR
        boot = runtime.read_json(descriptor)
        boot["features"]["SILVERFISH_COOP_NATIVE_HOST_STATUS"] = "1"
        runtime.write_json(descriptor, boot)
        with self.assertRaisesRegex(ValueError, "pinned feature flags"):
            configure_private()
        self.assertFalse((work / "titles").exists())

    def test_private_native_refuses_changed_pins_before_activation(self):
        _, game, work, mods = self.private_replica()
        embedded = mods / install_stage.MOD
        paths = (game / runtime.SHIPPING, game / runtime.PORTABLE_STAGE_MANIFEST,
                 embedded / "runtime" / install_stage.MANIFEST, embedded / "dlls/main.dll")
        for path in paths:
            with self.subTest(path=path.name):
                original = path.read_bytes()
                path.write_bytes(original + b" ")
                with self.assertRaisesRegex(ValueError, "does not match its pin"):
                    resident_boot_config.configure(game, work, native_only=True, isolated=True, bind="127.0.0.1")
                path.write_bytes(original)
        self.assertFalse((work / "titles").exists())

    def test_private_native_refuses_steam_path(self):
        _, game, work, mods = self.private_replica("steamapps/common/replica")
        with self.assertRaisesRegex(ValueError, "separate private replica"):
            resident_boot_config.configure(game, work, native_only=True, isolated=True, bind="127.0.0.1")
        self.assertFalse((mods / install_stage.MOD / resident_boot_config.DESCRIPTOR).exists())

    def test_update_contains_only_mod_files_and_versioned_runtime(self):
        with patch.dict(os.environ, {"SILVERFISH_COOP_BRIDGE": "private-path", "SILVERFISH_COOP_HEADLESS": "1"}):
            result = self.assemble("update.zip")
        binary = runtime.SHIPPING.parent
        mods = binary / "ue4ss/Mods"
        embedded = mods / install_stage.MOD
        runtime_path = embedded / self.runtime_folder
        activation = [mods / module / "enabled.txt" for module in ("SilverfishCoop", runtime.CPP_MOD_NAME, install_stage.MOD)]
        files = {
            "SilverFish/Silverfish-Coop-README.txt", runtime.PORTABLE_STAGE_MANIFEST.as_posix(),
            (binary / runtime.CPP_ADDON_DLL).as_posix(), (embedded / "dlls/main.dll").as_posix(),
            (embedded / "resident-portable.json").as_posix(),
            (runtime_path / "runtime-manifest.json").as_posix(), (runtime_path / "python314.dll").as_posix(),
            *(path.as_posix() for path in activation),
            *((binary / runtime.MOD_SCRIPTS / name).as_posix() for name in self.scripts),
        }

        with ZipFile(result["file"]) as archive:
            self.assertEqual(set(archive.namelist()), files)
            self.assertIsNone(archive.testzip())
            self.assertTrue(all(archive.read(path.as_posix()) == b"" for path in activation))
            stage = json.loads(archive.read(runtime.PORTABLE_STAGE_MANIFEST.as_posix()))
            self.assertEqual(stage["lua_files"]["main.lua"], sha256(b"return true\n").hexdigest())
            self.assertNotIn("authored_loot_registry.lua", stage["lua_files"])
            self.assertNotIn((binary / runtime.MOD_SCRIPTS / "authored_loot_registry.lua").as_posix(), archive.namelist())
            self.assertNotIn("native_host_save_source.lua", stage["lua_files"])
            self.assertNotIn((binary / runtime.MOD_SCRIPTS / "native_host_save_source.lua").as_posix(), archive.namelist())
            self.assertNotIn("native_roster_source.lua", stage["lua_files"])
            self.assertNotIn((binary / runtime.MOD_SCRIPTS / "native_roster_source.lua").as_posix(), archive.namelist())
            self.assertEqual(stage["cpp_death_lab"]["addon"], sha256(self.gameplay.read_bytes()).hexdigest())
            descriptor = json.loads(archive.read((embedded / "resident-portable.json").as_posix()))
            self.assertEqual(set(descriptor), {"schema", "shipping_sha256", "features", "isolated_features"})
            self.assertEqual(descriptor["shipping_sha256"], result["shipping_sha256"])
            features = descriptor["features"]
            self.assertEqual(features["SILVERFISH_COOP_UNIFIED_TITLE"], "1")
            self.assertEqual(features["SILVERFISH_COOP_NATIVE_DEATH"], "cpp")
            self.assertNotIn("SILVERFISH_COOP_BRIDGE", features)
            self.assertNotIn("SILVERFISH_COOP_HEADLESS", features)
            self.assertNotIn("SILVERFISH_COOP_EMBEDDED_STARTUP", features)
            self.assertEqual(descriptor["isolated_features"]["SILVERFISH_COOP_HEADLESS"], "1")
            self.assertEqual(descriptor["isolated_features"]["SILVERFISH_COOP_TITLE_FIXTURES"], "1")
            self.assertFalse(features.keys() & descriptor["isolated_features"].keys())

        game = self.root / "legacy-install"
        work = self.root / "legacy-work"
        self.write(game / runtime.SHIPPING, self.shipping.read_bytes())
        self.write(game / binary / runtime.CPP_RUNTIME_DLL, (self.ue4ss / runtime.CPP_RUNTIME_DLL).read_bytes())
        with ZipFile(result["file"]) as archive:
            archive.extractall(game)
        lua_hasher = sha256()
        for name in sorted(self.scripts):
            lua_hasher.update(name.encode() + b"\0" + bytes.fromhex(stage["lua_files"][name]))
        worker_hash = runtime._code_fingerprint(runtime.REPO / "tools/silverfish", ".py")
        native = stage["cpp_death_lab"]
        expected = ":".join(("silverfish-coop-content-v1", stage["game_build"], lua_hasher.hexdigest(),
                             worker_hash, "release", stage["mod_version"], "native-death-cpp",
                             native["runtime"], native["addon"]))
        with runtime.installed_content(work, game):
            self.assertEqual(runtime.staged_build(work), sha256(expected.encode()).hexdigest())

    def test_first_time_variant_adds_only_approved_loader_files(self):
        update = self.assemble("update.zip")
        full = self.assemble("full.zip", include_loader=True)
        binary = runtime.SHIPPING.parent
        with ZipFile(update["file"]) as mod_only, ZipFile(full["file"]) as first_time:
            added = set(first_time.namelist()) - set(mod_only.namelist())
            self.assertEqual(added, {
                (binary / runtime.CPP_RUNTIME_DLL).as_posix(),
                (binary / install_stock.PROXY).as_posix(),
                (binary / install_stock.SETTINGS).as_posix(),
                (binary / "ue4ss/LICENSE").as_posix(),
            })

    def test_older_build_command_can_supply_the_retired_signatures_argument(self):
        result = self.assemble("older-command.zip", include_loader=True, signatures=self.root / "missing-signatures")
        with ZipFile(result["file"]) as archive:
            self.assertFalse(any("/UE4SS_Signatures/" in name for name in archive.namelist()))

    def test_rejects_gameplay_addon_missing_a_resident_binding(self):
        image = self.gameplay.read_bytes()
        for name in resident_drop._REQUIRED_GAMEPLAY_BINDINGS:
            with self.subTest(binding=name):
                self.gameplay.write_bytes(image.replace(name.encode("ascii"), b""))
                with self.assertRaisesRegex(ValueError, name):
                    self.assemble("stale.zip")
                self.assertFalse((self.root / "stale.zip").exists())

    def test_private_proof_refuses_addon_without_its_fixture_bindings(self):
        original = self.gameplay.read_bytes()
        for proof, binding in (
            ("SELECTABLE_ROLE", "SilverfishHostPauseFixtureResultV1"),
            ("STOCK_ZONE_TRAVEL", "SilverfishZoneTravelFixtureCopyV1"),
        ):
            with self.subTest(proof=proof):
                self.gameplay.write_bytes(original.replace(binding.encode("ascii"), b""))
                with self.assertRaisesRegex(ValueError, f"{proof}: missing {binding}"):
                    self.assemble("missing-fixture.zip", native_only=True, native_proof=(proof,))
                self.assertFalse((self.root / "missing-fixture.zip").exists())

    def test_steam_trial_bundles_only_the_qualified_redistributable_and_instructions(self):
        redistributable = self.gameplay.read_bytes()
        with patch.object(resident_drop, "STEAM_DLL_SHA256", sha256(redistributable).hexdigest()):
            release = self.assemble("steam.zip", steam_api=self.gameplay)
        with ZipFile(release["file"]) as archive:
            self.assertEqual(archive.read(resident_drop.STEAM_DLL.as_posix()), redistributable)
            self.assertIn(b"Invite Steam Friend", archive.read("SilverFish/Silverfish-Coop-README.txt"))
            self.assertFalse(any(name.endswith("steam_appid.txt") for name in archive.namelist()))

    def test_native_foreground_uses_pinned_portable_startup_without_lua_or_proof_flags(self):
        steam_hash = sha256(self.gameplay.read_bytes()).hexdigest()
        with (patch.object(resident_drop, "STEAM_DLL_SHA256", steam_hash),
              patch.object(steam_session, "STEAM_DLL_SHA256", steam_hash),
              patch.object(runtime, "QUALIFIED_GAME_BUILD", runtime.stock_game_build(self.game))):
            release = self.assemble("native-foreground.zip", include_loader=True,
                                    native_foreground=True, steam_api=self.gameplay)
            game, work = self.root / "steamapps/common/Silverfish", self.root / "foreground-work"
            self.write_stock(game)
            work.mkdir()
            with ZipFile(release["file"]) as archive:
                archive.extractall(game)
                self.assertFalse(any(name.endswith(".lua") for name in archive.namelist()))
                self.assertEqual(archive.read(steam_session.STEAM_DLL.as_posix()), self.gameplay.read_bytes())
            mods = game / runtime.SHIPPING.parent / "ue4ss/Mods"
            addon = mods / install_stage.MOD
            descriptor = runtime.read_json(addon / runtime.FOREGROUND_NATIVE_DESCRIPTOR)
            portable = runtime.read_json(addon / runtime.PORTABLE_NATIVE_DESCRIPTOR)
            features = portable["features"]
            self.assertEqual(descriptor["portable_sha256"],
                             sha256((addon / runtime.PORTABLE_NATIVE_DESCRIPTOR).read_bytes()).hexdigest())
            self.assertEqual(portable["isolated_features"], {})
            self.assertFalse(any("FIXTURE" in key or key.endswith("_PROOF") or key.endswith("HEADLESS") for key in features))
            self.assertFalse((addon / runtime.PRIVATE_NATIVE_DESCRIPTOR).exists())
            self.assertFalse((addon / resident_boot_config.DESCRIPTOR).exists())
            self.assertFalse((mods / "SilverfishCoop").exists())
            self.assertIs(self.sources.call_args.kwargs["include_lua"], False)
            self.assertEqual(features["SILVERFISH_COOP_NATIVE_SELECTABLE_ROLE"], "1")
            self.assertEqual(features["SILVERFISH_COOP_NATIVE_TITLE_FORMS"], "1")
            for name in ("NATIVE_CAMPAIGN_NPC", "NATIVE_CAMPAIGN_NPC_NOTDEER", "NATIVE_CROSSROADS_ROSTER"):
                self.assertEqual(features["SILVERFISH_COOP_" + name], "1")

            # An unrelated mod or a disabled old co-op directory does not own the title.
            self.write(mods / "Unrelated/Scripts/main.lua", b"return true")
            self.write(mods / "Unrelated/enabled.txt", b"")
            self.write(mods / "SilverfishCoop/Scripts/main.lua", b"return true")
            activation = self.write(mods / "mods.txt", b"SilverfishCoop : 0\nSilverfishCoopBootstrap : 0\nUnrelated : 1\n")
            arguments = (str(game / runtime.SHIPPING), "+connect_lobby", "1234567890")
            with runtime.installed_content(work, game), patch.dict(os.environ, features, clear=True):
                self.assertTrue(runtime.foreground_native_stage(work))
                self.assertFalse(runtime.private_native_stage(work))
                runtime.verify_installed_lua(work, argv=arguments)
                options = service.unified_title_options(work)
                self.assertTrue(options["native_loot_input"])
                self.assertTrue(options["native_shop_view"])
                self.assertTrue(options["guest_clock"])
                self.assertTrue(service.guest_engine_options(work, {
                    "native_zones": True, "native_wire_board": True, "native_loot_input": True,
                })["guest_reload_input"])
                self.assertRegex(runtime.staged_build(work), r"^[0-9a-f]{64}$")
                changed_package = game / runtime.STOCK_ARCHIVE
                original = changed_package.read_bytes()
                changed_package.write_bytes(original + b" changed cooked game")
                with self.assertRaisesRegex(ValueError, "stock game files"):
                    runtime.staged_build(work)
                changed_package.write_bytes(original)
                with self.assertRaisesRegex(ValueError, "normal foreground"):
                    runtime.verify_installed_lua(work, argv=(*arguments, "-SilverfishCoopIsolated", "-RenderOffScreen", "-NoSteam"))
                activation.write_text("SilverfishCoop : 1\n", encoding="ascii")
                with self.assertRaisesRegex(ValueError, "enabled co-op Lua"):
                    runtime.verify_installed_lua(work, argv=arguments)
                # A hand-edited activation list can override the ZIP's enabled.txt
                # markers. Check the stale entry and its repair for both modules.
                for module in (runtime.CPP_MOD_NAME, install_stage.MOD):
                    enabled = f"{module} : 1\n"
                    for entries in (f"{module} : 0\n", enabled * 2):
                        with self.subTest(module=module, entries=entries):
                            activation.write_text(entries, encoding="ascii")
                            with self.assertRaisesRegex(ValueError, f"requires the {module} module enabled"):
                                runtime.verify_installed_lua(work, argv=arguments)
                    activation.write_text(enabled, encoding="ascii")
                    runtime.verify_installed_lua(work, argv=arguments)
                activation.write_text("SilverfishCoop : 0\n", encoding="ascii")
                for name in ("resident-install.json", "resident-native-only.json"):
                    descriptor_path = self.write(addon / name, b"{}")
                    with self.assertRaisesRegex(ValueError, "automatic portable startup"):
                        runtime.verify_installed_lua(work, argv=arguments)
                    descriptor_path.unlink()
                legacy_marker = self.write(mods / "SilverfishCoopBootstrap/enabled.txt", b"")
                with self.assertRaisesRegex(ValueError, "enabled co-op Lua"):
                    runtime.verify_installed_lua(work, argv=arguments)
                legacy_marker.unlink()
                with patch.dict(os.environ, {"SILVERFISH_COOP_NATIVE_PARTY_RECOVERY_PROOF": "1"}):
                    with self.assertRaisesRegex(ValueError, "different feature flags"):
                        runtime.verify_installed_lua(work, argv=arguments)
                (game / steam_session.STEAM_DLL).write_bytes(b"changed Valve dll")
                with self.assertRaisesRegex(ValueError, "does not match its pin for steam_api64.dll"):
                    runtime.verify_installed_lua(work, argv=arguments)

    def test_foreground_requires_both_native_dlls_from_shipping_commit(self):
        gameplay = self.gameplay.read_bytes()
        self.gameplay.write_bytes(gameplay.replace(self.provenance("gameplay"), self.provenance("gameplay", revision="b" * 40)))
        with self.assertRaisesRegex(ValueError, "gameplay DLL.*release commit"):
            self.assemble("stale-gameplay.zip", native_foreground=True, steam_api=self.gameplay)
        self.gameplay.write_bytes(gameplay)
        embedded = self.embedded.replace(self.provenance("embedded"), self.provenance("embedded", profile="Debug"))
        self.packed.return_value = (self.runtime, embedded)
        with self.assertRaisesRegex(ValueError, "embedded DLL.*release commit and configuration"):
            self.assemble("wrong-config.zip", native_foreground=True, steam_api=self.gameplay)

    def test_foreground_packager_rejects_mismatched_cooked_stock(self):
        (self.game / runtime.STOCK_ARCHIVE).write_bytes(b"Mismatched stock data")
        with self.assertRaisesRegex(ValueError, "installed Project Silverfish build"):
            self.assemble("wrong-stock-content.zip", native_foreground=True, steam_api=self.gameplay)

    def test_native_foreground_requires_steam_and_uses_no_private_proof_options(self):
        with self.assertRaisesRegex(ValueError, "pinned Steamworks"):
            self.assemble("no-steam.zip", native_foreground=True)
        with self.assertRaisesRegex(ValueError, "either private native proof or foreground"):
            self.assemble("mixed.zip", native_foreground=True, native_only=True)
        with self.assertRaisesRegex(ValueError, "private package without the Steam"):
            self.assemble("private-steam.zip", native_only=True, steam_api=self.gameplay)
        with self.assertRaisesRegex(ValueError, "private package without the Steam"):
            self.assemble("foreground-proof.zip", native_foreground=True, steam_api=self.gameplay,
                          native_proof=("SELECTABLE_ROLE",))

    def test_overwrite_preserves_previous_runtime_and_local_configuration(self):
        installed = self.root / "previous install"
        with ZipFile(self.assemble("previous.zip", include_loader=True)["file"]) as archive:
            archive.extractall(installed)

        bin_dir = installed / runtime.SHIPPING.parent
        mods = bin_dir / "ue4ss/Mods"
        embedded = mods / install_stage.MOD
        old_runtime = embedded / self.runtime_folder
        workspace_records = {
            embedded / "resident-install.json": b'{"schema":1,"work":"prior_workspace"}',
            mods / "mods.txt": b"UnrelatedMod : 1",
            mods / "UnrelatedMod/Scripts/main.lua": b"print('keep')",
            bin_dir / runtime.SHIPPING.name: b"original stock binary",
            bin_dir / "ue4ss" / install_stock.SIGNATURE: b"signature left by an older release",
        }
        for file, contents in workspace_records.items():
            self.write(file, contents)

        new_manifest = b'{"schema":1,"version":"next"}'
        new_folder = "runtime-" + sha256(new_manifest).hexdigest()[:16]
        new_dll = self.embedded + b"next"
        self.packed.return_value = ({
            f"{release_setup.RUNTIME}/{install_stage.MANIFEST}": new_manifest,
            f"{release_setup.RUNTIME}/python314.dll": b"new runtime",
        }, new_dll)
        with ZipFile(self.assemble("overwrite.zip", include_loader=True)["file"]) as archive:
            archive.extractall(installed)

        self.assertEqual((embedded / "dlls/main.dll").read_bytes(), new_dll)
        self.assertEqual((embedded / new_folder / install_stage.MANIFEST).read_bytes(), new_manifest)
        self.assertEqual((old_runtime / install_stage.MANIFEST).read_bytes(), self.runtime[f"{release_setup.RUNTIME}/{install_stage.MANIFEST}"])
        self.assertEqual({file: file.read_bytes() for file in workspace_records}, workspace_records)

    def test_rejects_old_native_addon_and_mismatched_stock(self):
        self.packed.return_value = self.runtime, b"resident-portable.json"
        with self.assertRaisesRegex(ValueError, "does not support portable startup"):
            self.assemble("old.zip")
        self.assertFalse((self.root / "old.zip").exists())

        self.shipping.write_bytes(b"unsupported")
        with self.assertRaisesRegex(ValueError, "Shipping.exe does not match"):
            self.assemble("wrong-stock.zip")
        self.assertFalse((self.root / "wrong-stock.zip").exists())

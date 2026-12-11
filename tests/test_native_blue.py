import unittest

from tools.silverfish import native_blue, native_gold, party
from tools.silverfish.service import pending_cube
from tools.silverfish.travel import BOROUGH, CROSSROADS, DEAD_BRIDGE, OBSERVATORY, PLAYTEST_MAPS


class BlueCubeTests(unittest.TestCase):
    def test_exact_bed_and_fallback_have_distinct_durable_itineraries(self):
        guid = "A1" * 16
        rest = native_blue.saved_rest("DeadBridge_P", "SavePoint_BP_C_1-DeadBridge_P-")
        self.assertEqual(rest, {"destination": DEAD_BRIDGE, "bed": native_blue.BED_IDS[DEAD_BRIDGE]})
        self.assertIsNone(native_blue.saved_rest("DeadBridge_P", "SavePoint_BP_C_2-DeadBridge_P-"))
        self.assertFalse(native_blue.valid_rest(CROSSROADS, DEAD_BRIDGE, ""))
        self.assertTrue(native_blue.valid_rest(CROSSROADS, OBSERVATORY, ""))

        original = party.new_party()
        charged = native_blue.begin(original, guid, OBSERVATORY, **rest)
        self.assertNotIn("blue_transport", original)
        self.assertEqual(pending_cube(charged), ("blue", {
            "guid": guid, "source": OBSERVATORY, **rest,
        }))
        with self.assertRaisesRegex(ValueError, "two pending"):
            pending_cube(native_gold.begin(charged, "B2" * 16))
        with self.assertRaisesRegex(ValueError, "does not match"):
            native_blue.arrive(charged, guid, OBSERVATORY)
        arrived = native_blue.arrive(charged, guid, DEAD_BRIDGE)
        self.assertIsNone(pending_cube(arrived))
        self.assertEqual(native_blue.ledger(arrived)["spent"], {guid: "arrived"})

    def test_exact_stock_bed_ids_cover_normal_routes_only(self):
        self.assertEqual(len(native_blue.BED_IDS), 11)
        for destination, bed in native_blue.BED_IDS.items():
            level = destination.rsplit("/", 1)[-1]
            with self.subTest(level=level):
                self.assertEqual(native_blue.saved_rest(level, bed), {"destination": destination, "bed": bed})
                self.assertEqual(native_blue.saved_rest(destination, bed), {"destination": destination, "bed": bed})
                self.assertTrue(native_blue.valid_rest(CROSSROADS, destination, bed))
                self.assertFalse(native_blue.valid_rest(CROSSROADS, destination, bed[:-1]))
                self.assertIsNone(native_blue.saved_rest(level.lower(), bed))
        for test_map in PLAYTEST_MAPS:
            level = test_map.rsplit("/", 1)[-1]
            bed = f"SavePoint_BP_C_1-{level}-"
            self.assertIsNone(native_blue.saved_rest(test_map, bed))
            self.assertFalse(native_blue.valid_rest(test_map, BOROUGH, native_blue.BED_IDS[BOROUGH]))
        self.assertIsNone(native_blue.saved_rest("Slums_P", "BP_Prop_Bed_01_C_1-Slums_P-"))
        self.assertIsNone(native_blue.saved_rest("Borough", native_blue.BED_IDS[DEAD_BRIDGE]))

    def test_expanded_source_and_exact_rest_survive_pending_blue_debit(self):
        source = "/Game/Classes/Maps/Maps_OverWorld/DeadEnd_01_P"
        guid = "A1" * 16
        bed = native_blue.BED_IDS[BOROUGH]
        charged = native_blue.begin(party.new_party(), guid, source, BOROUGH, bed)
        self.assertEqual(native_blue.ledger(charged)["pending"], {
            "guid": guid, "source": source, "destination": BOROUGH, "bed": bed,
        })
        restored = native_blue.arrive(charged, guid, BOROUGH)
        self.assertEqual(native_blue.ledger(restored)["spent"], {guid: "arrived"})

    def test_mounted_bed_uses_full_package_and_exact_persistent_actor(self):
        destination = "/CoopPack/Maps/Shelter-West"
        actor = f"BP_CustomSavePoint_C {destination}.Shelter-West:PersistentLevel.Camp-Bed_2"
        bed = "Camp-Bed_2-Shelter-West-"
        self.assertEqual(native_blue.bed_actor(destination, actor), ("Shelter-West", bed, actor))
        self.assertEqual(native_blue.saved_rest(destination, bed), {"destination": destination, "bed": bed})
        self.assertTrue(native_blue.valid_rest(destination, OBSERVATORY, native_blue.BED_IDS[OBSERVATORY]))
        self.assertIsNone(native_blue.saved_rest("Shelter-West", bed))
        self.assertIsNone(native_blue.bed_actor(destination, "BP_CustomSavePoint_C Camp-Bed_2"))
        self.assertIsNone(native_blue.bed_actor(destination, actor.replace("PersistentLevel", "StreamedLevel")))
        self.assertIsNone(native_blue.bed_actor(destination, actor.replace(".Shelter-West:", ".WrongExport:")))
        self.assertIsNone(native_blue.saved_rest(destination, bed.replace("Shelter-West-", "Other-West-")))
        self.assertIsNone(native_blue.saved_rest(destination, bed.replace("Camp-Bed_2", "Camp.Bed_2")))

    def test_streamed_beds_with_identical_stock_ids_keep_distinct_checkpoints(self):
        destination = "/CoopPack/Maps/Shelter-West"
        paths = [f"/CoopPack/Maps/{wing}.{wing}:PersistentLevel.Camp-Bed_2" for wing in ("North", "South")]
        for path in paths:
            actor = f"BP_CustomSavePoint_C {path}"
            self.assertEqual(native_blue.bed_actor(destination, actor), ("Shelter-West", path, actor))
            self.assertEqual(native_blue.saved_rest(destination, path), {"destination": destination, "bed": path})
        self.assertIsNone(native_blue.saved_rest(destination, paths[0] + ".Arrow"))
        self.assertIsNone(native_blue.saved_rest(destination, paths[0].replace("/CoopPack/Maps/North.North", destination + ".Shelter-West")))

    def test_runtime_rest_requires_its_exact_persistent_start(self):
        destination = "/CoopPack/Maps/Shelter-West"
        marker = "start:Camp-Entry_1"
        actor = f"PlayerStart {destination}.Shelter-West:PersistentLevel.Camp-Entry_1"
        self.assertEqual(native_blue.saved_rest(destination, marker), {"destination": destination, "bed": marker})
        self.assertTrue(native_blue.valid_rest(CROSSROADS, destination, marker))
        self.assertTrue(native_blue.fallback_start_actor(marker, actor, destination=destination))
        self.assertFalse(native_blue.fallback_start_actor(marker, actor.replace("Camp-Entry_1", "Camp-Entry_2")))
        self.assertFalse(native_blue.fallback_start_actor(marker, actor.replace("Shelter-West:", "OtherExport:")))
        self.assertFalse(native_blue.fallback_start_actor(marker, actor, destination=OBSERVATORY))
        self.assertIsNone(native_blue.saved_rest(destination, "start:Camp-Entry_1.Component"))

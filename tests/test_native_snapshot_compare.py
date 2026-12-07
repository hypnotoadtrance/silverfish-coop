from copy import deepcopy
import unittest
from unittest.mock import patch

from tools.silverfish import gameplay_snapshot as snapshot
from tools.silverfish import party_members


@unittest.skipIf(snapshot._native_same_value is None, "requires the native snapshot comparison shim")
class NativeSnapshotComparisonTests(unittest.TestCase):
    @unittest.skipIf(party_members._native_valid_pawn_telemetry is None, "requires native pawn telemetry validation")
    def test_pawn_telemetry_matches_python_for_finite_and_malformed_values(self):
        class Coordinates(list):
            pass

        for row, expected in (
            (([1., -0.0, 3], 0, None), True),
            (((1, -1, 3), None, 100.), True),
            ((Coordinates([1., 2., 3.]), None, None), True),
            (([1, 2, -1], -(2**1024), None), False),
            (([1, 2, float("inf")], None, None), False),
            (([1, 2, float("nan")], None, None), False),
            (([1, 2, True], None, None), False),
            (([1, 2, 3], True, None), False),
            (([1, 2, 3], None, float("inf")), False),
            (([1, 2], None, None), False),
            ((None, None, None), False),
        ):
            with self.subTest(row=row):
                actual = party_members._valid_pawn_telemetry(*row)
                with patch.object(party_members, "_native_valid_pawn_telemetry", None):
                    fallback = party_members._valid_pawn_telemetry(*row)
                self.assertIs(actual, expected)
                self.assertIs(actual, fallback)

    @unittest.skipIf(snapshot._native_roster_delta is None, "requires the native roster delta")
    def test_native_roster_delta_preserves_wire_order(self):
        for section, previous, current, expected in (
            ("native_destructible_roster", ["a", "c", "d"], ["b", "c", "e"], (["b", "e"], ["a", "d"])),
            ("native_destructible_roster", ["ö", "🚪"], ["z", "🚪"], (["z"], ["ö"])),
            ("native_mobile_canisters", ["a:0", "b:0"], ["b:1"], (["b:1"], ["a"])),
            ("native_mobile_canisters", ["a:0", "b:0"], ["a:0\x00", "b:0"], (["a:0\x00"], [])),
            ("native_mobile_canisters", ["a:0"], ["a:0", "a:1"], None),
            ("native_resident_electrodes", ["p/map:Level.A:0"], ["p/map:Level.B:1"],
             (["p/map:Level.B:1"], ["p/map:Level.A"])),
        ):
            with self.subTest(section=section, previous=previous, current=current):
                actual = snapshot._roster_delta_rows(previous, current, section)
                with patch.object(snapshot, "_native_roster_delta", None), patch.object(snapshot, "_native_roster_members", None):
                    fallback = snapshot._roster_delta_rows(previous, current, section)
                self.assertEqual(actual, expected)
                self.assertEqual(actual, fallback)

    @unittest.skipIf(snapshot._native_restore_roster is None, "requires the native roster merge")
    def test_native_roster_merge_preserves_validation_and_order(self):
        blockers = "native_destructible_roster"
        canisters = "native_mobile_canisters"
        electrodes = "native_resident_electrodes"
        full = [f"actor{i:03d}" for i in range(512)]
        cases = (
            (blockers, ["a", "c", "d"], ["b", "e"], ["d", "a"], ["b", "c", "e"]),
            (blockers, ["ö", "🚪"], ["z"], ["ö"], ["z", "🚪"]),
            (blockers, ["a"], [], ["a", "a"], None),
            (blockers, ["b"], [], ["a"], None),
            (blockers, ["a", "b"], [], ["z"], None),
            (blockers, ["b", "a"], [], [], None),
            (blockers, ["a"], ["b", "b"], [], None),
            (blockers, full, ["other"], [], None),
            (blockers, full, ["other"], ["actor000"], full[1:] + ["other"]),
            (canisters, ["a:0", "b:0"], ["b:1"], ["a"], ["b:1"]),
            (canisters, ["a:0", "b:0"], ["b:1"], ["b"], None),
            (canisters, ["a:0"], ["b:"], [], None),
            (electrodes, ["p/map:Level.A:0"], ["p/map:Level.A:2"], [], ["p/map:Level.A:2"]),
        )
        for section, previous, changed, removed, expected in cases:
            with self.subTest(section=section, before=len(previous), changed=changed, removed=removed):
                actual = snapshot._restore_roster_rows(previous, changed, removed, section)
                with patch.object(snapshot, "_native_restore_roster", None), patch.object(snapshot, "_native_roster_members", None):
                    fallback = snapshot._restore_roster_rows(previous, changed, removed, section)
                self.assertEqual(actual, expected)
                self.assertEqual(actual, fallback)

    @unittest.skipIf(snapshot._native_roster_members is None, "requires the native roster parser")
    def test_roster_identities_keep_python_order_and_limits(self):
        for section, rows in (
            ("native_destructible_roster", ["Corpse_1", "Corpse_10"]),
            ("native_destructible_roster", ["ö", "🚪"]),
            ("native_destructible_roster", ["x" * 384]),
            ("native_destructible_roster", ["x" * 385]),
            ("native_destructible_roster", [f"actor{i:03d}" for i in range(513)]),
            ("native_resident_electrodes", ["p/map:Level.Electrode_1:0", "p/map:Level.Electrode_10:1"]),
            ("native_mobile_canisters", ["Canister_1:1", "Canister_10:2"]),
            ("native_mobile_canisters", ["Canister_1:1", "Canister_1:2"]),
            ("native_mobile_canisters", ["Canister_2:1", "Canister_1:2"]),
            ("native_mobile_canisters", ["Canister_1:"]),
            ("native_acid_pools", ["Pool_1:a:0,0,5", "Pool_10:f:4,1,0"]),
            ("native_acid_pools", [None]),
            ("native_acid_pools", ("Pool_1:a",)),
            ("native_acid_pools", []),
        ):
            with self.subTest(section=section, rows=len(rows)):
                actual = snapshot._roster_members(rows, section)
                with patch.object(snapshot, "_native_roster_members", None):
                    expected = snapshot._roster_members(rows, section)
                self.assertEqual(actual, expected)
                if actual is not None:
                    self.assertEqual(list(actual.values()), rows)

    @unittest.skipIf(snapshot._native_valid_patch is None, "requires the native snapshot patch validator")
    def test_patch_validation_keeps_python_acceptance_and_fallback(self):
        class Text(str):
            pass

        class Rows(dict):
            pass

        baseline = {"existing": 1, "other": None}
        cases = (
            (baseline, {"new": 2}, [], True),
            (baseline, {"new": 2}, ["existing"], True),
            (baseline, {}, ["existing", "other"], True),
            (baseline, {}, ["other", "other"], False),
            (baseline, {}, ["missing"], False),
            (baseline, {"other": 2}, ["other"], False),
            (baseline, {7: 2}, [], None),
            (baseline, {}, [[]], None),
            (baseline, {}, ("existing",), None),
            (baseline, {}, [Text("existing")], None),
            (baseline, {Text("new"): 2}, [], None),
            (Rows(baseline), {}, ["existing"], None),
        )
        for previous, changed, removed, native_result in cases:
            with self.subTest(previous=previous, changed=changed, removed=removed):
                self.assertIs(snapshot._native_valid_patch(previous, changed, removed), native_result)
                default = snapshot._valid_patch(previous, changed, removed)
                with patch.object(snapshot, "_native_valid_patch", None):
                    self.assertIs(default, snapshot._valid_patch(previous, changed, removed))

    def test_wire_values_preserve_container_and_numeric_types(self):
        first = {"items": [{"quantity": 3, "enabled": True, "pose": (1.0, 2.0, 3.0)}], "note": None}
        same = deepcopy(first)
        self.assertIs(snapshot._native_same_value(first, same), True)
        for field, value in (("quantity", 3.0), ("enabled", 1), ("pose", [1.0, 2.0, 3.0])):
            with self.subTest(field=field):
                changed = deepcopy(first)
                changed["items"][0][field] = value
                self.assertIs(snapshot._native_same_value(first, changed), False)
                self.assertFalse(snapshot._same_value(first, changed))

    def test_reordered_keys_remain_equal_and_unknown_values_use_python(self):
        first = {"id": "door", "x": 1, "y": [2, 3]}
        reordered = {"id": "door", "y": [2, 3], "x": 1}
        self.assertIs(snapshot._native_same_value(first, reordered), True)
        self.assertTrue(snapshot._same_value(first, reordered))
        self.assertEqual(snapshot._difference({"doors": first}, {"doors": reordered}), ({}, []))
        self.assertIs(snapshot._native_same_value(first, {**reordered, "x": 1.0}), False)
        self.assertIs(snapshot._native_same_value(first, {"id": "door", "y": [2, 3], "z": 1}), False)

        class Text(str):
            pass

        custom_key = {"id": "door", "y": [2, 3], Text("x"): 1}
        self.assertIsNone(snapshot._native_same_value(first, custom_key))
        self.assertIsNone(snapshot._native_same_value(custom_key, first))
        self.assertTrue(snapshot._same_value(first, custom_key))

        class ModelRow(dict):
            pass

        first = ModelRow({"value": [1]})
        same = ModelRow({"value": [1]})
        changed = ModelRow({"value": [1.0]})
        self.assertIsNone(snapshot._native_same_value(first, same))
        self.assertTrue(snapshot._same_value(first, same))
        self.assertFalse(snapshot._same_value(first, changed))

    def test_deep_values_fall_back_to_python(self):
        first, second = [], []
        left, right = first, second
        for _ in range(70):
            left.append([])
            right.append([])
            left, right = left[0], right[0]
        self.assertIsNone(snapshot._native_same_value(first, second))
        self.assertTrue(snapshot._same_value(first, second))
        right.append(1)
        self.assertFalse(snapshot._same_value(first, second))


@unittest.skipIf(snapshot._native_copy_frame is None, "requires the native snapshot processing shim")
class NativeSnapshotProcessingTests(unittest.TestCase):
    def test_copy_detaches_each_mutable_wire_container(self):
        row = {"quantity": 3, "enabled": True, "pose": ([1.0, 2.0, 3.0], None)}
        frame = {"doors": [row, row], "items": {"row": row}}
        copy = snapshot._native_copy_frame(frame)
        self.assertIs(snapshot._native_same_value(frame, copy), True)
        self.assertEqual(list(copy), list(frame))
        self.assertEqual(list(copy["doors"][0]), list(row))
        copy["doors"][0]["pose"][0][0] = 5.0
        self.assertEqual(copy["doors"][1], row)
        self.assertEqual(copy["items"]["row"], row)
        self.assertEqual(row["pose"][0][0], 1.0)

    def test_copy_falls_back_for_custom_values_and_deep_frames(self):
        class ModelRow(dict):
            pass

        custom = {"rows": [ModelRow({"quantity": 3})]}
        self.assertIsNone(snapshot._native_copy_frame(custom))
        copy = snapshot._copy_frame(custom)
        self.assertIs(type(copy["rows"][0]), ModelRow)
        self.assertIsNot(copy["rows"][0], custom["rows"][0])
        self.assertIsNone(snapshot._native_copy_frame({1: []}))

        value = []
        for _ in range(70):
            value = [value]
        self.assertIsNone(snapshot._native_copy_frame(value))
        self.assertEqual(snapshot._copy_frame(value), value)

    def test_copy_long_lists_without_sharing_mutable_entries(self):
        class CustomId(str):
            pass

        ids = [f"Door_{index}_山" for index in range(64)]
        mixed = [*ids, {"open": False}]
        frame = {"ids": ids, "mixed": mixed}
        result = snapshot._native_copy_frame(frame)
        self.assertEqual(result, frame)
        result["ids"].clear()
        result["mixed"][-1]["open"] = True
        self.assertEqual(len(ids), 64)
        self.assertFalse(mixed[-1]["open"])
        self.assertIsNone(snapshot._native_copy_frame([*ids, CustomId("custom")]))

    def test_difference_preserves_wire_types_and_order(self):
        before = {"z": 3, "vacuum": 9, "door": {"open": False}, "a": 1, "quantity": 3}
        after = {"quantity": 3.0, "door": {"open": False}, "z": 3, "drop": ["bandage"]}
        changed, removed = snapshot._native_difference(before, after)
        self.assertEqual(list(changed), ["quantity", "drop"])
        self.assertIs(type(changed["quantity"]), float)
        self.assertIs(changed["drop"], after["drop"])
        self.assertEqual(removed, ["a", "vacuum"])

    def test_difference_ignores_reordered_rows_and_falls_back_for_custom_keys(self):
        before = {"row": {"a": 1, "b": 2}}
        after = {"row": {"b": 2, "a": 1}}
        self.assertEqual(snapshot._native_difference(before, after), ({}, []))
        self.assertEqual(snapshot._difference(before, after), ({}, []))

        class Key(str):
            pass

        self.assertIsNone(snapshot._native_difference({Key("row"): 1}, {"row": 1}))

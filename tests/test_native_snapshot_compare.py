from copy import deepcopy
import unittest

from tools.silverfish import gameplay_snapshot as snapshot


@unittest.skipIf(snapshot._native_same_value is None, "requires the native snapshot comparison shim")
class NativeSnapshotComparisonTests(unittest.TestCase):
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
        first = {"x": 1, "y": [2, 3]}
        reordered = {"y": [2, 3], "x": 1}
        self.assertIsNone(snapshot._native_same_value(first, reordered))
        self.assertTrue(snapshot._same_value(first, reordered))
        self.assertEqual(snapshot._difference({"doors": first}, {"doors": reordered}), ({}, []))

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

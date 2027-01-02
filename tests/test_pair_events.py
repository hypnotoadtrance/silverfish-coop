import json
from pathlib import Path
import tempfile
import unittest

from tests.pair_events import audit_events


class PairEventsTests(unittest.TestCase):
    def test_rejection_matters_even_after_matching_door_observations(self):
        proof = dict(campaign="pair", crossroads=[dict(action="unlock")], crossroads_findings=[])
        with tempfile.TemporaryDirectory() as directory:
            case = Path(directory)
            audit_events(case, proof)
            self.assertIn("unavailable", proof["crossroads_findings"].pop())
            run = case / "guest/clients/local/run"
            run.mkdir(parents=True)
            events = [{"event": "stock_drop_projection_unavailable", "reason": "private player text"},
                      {"event": "interaction_rejected", "reason": "stock_switch_toggle_unverified"}]
            (run / "events.jsonl").write_text("\n".join(map(json.dumps, events)), encoding="utf-8")
            audit_events(case, proof)
            self.assertIn("stock_switch_toggle_unverified", proof["crossroads_findings"].pop())
            self.assertNotIn("private player text", json.dumps(proof))
            proof["crossroads"] = [dict(action="jump")]
            audit_events(case, proof)
            self.assertFalse(proof["crossroads_findings"])
            self.assertEqual(proof["event_review"]["guest"]["stock_drop_projection_unavailable"], 1)
            proof["ammo_handoff"] = {"after": [18, 18]}
            audit_events(case, proof)
            self.assertIn("legacy projection", proof["crossroads_findings"].pop())
            (run / "events.jsonl").write_text('{"event":"guest_worker_failed"}', encoding="utf-8")
            audit_events(case, proof)
            self.assertIn("worker stopped", proof["crossroads_findings"].pop())

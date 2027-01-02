import json
from pathlib import Path
import tempfile
import unittest

from tests.pair_events import audit_events, tv_playback_matches, verify_tv_impact


class PairEventsTests(unittest.TestCase):
    def test_crossing_needs_settled_reports_for_each_departure(self):
        with tempfile.TemporaryDirectory() as root:
            case = Path(root)
            run = case / "host/campaigns/pair/run"
            run.mkdir(parents=True)
            proof = dict(campaign="pair", visits=[dict(area=area) for area in ("dock", "hub", "dock", "dock")])
            report = dict(event="native_departure_reports_checked", kind="exit", epoch="one",
                          awaiting=0, interrupted=False)
            for change in ({}, {"awaiting": 1}, {"interrupted": True}, {"kind": "rest"}, {"epoch": "one"}):
                second = dict({**report, "epoch": "two"}, **change)
                (run / "events.jsonl").write_text(json.dumps(report) + "\n" + json.dumps(second), encoding="utf-8")
                if change:
                    with self.assertRaisesRegex(RuntimeError, "settled exits"):
                        audit_events(case, proof)
                else:
                    audit_events(case, proof)
                    self.assertEqual(proof["settled_exits"], 2)

    def test_tv_proof_checks_playback_even_if_the_switch_reports_off(self):
        tv = "Prop_TV_01_C_1"
        on = tv + "|1|1|1|0|film.mov|1|1|1|20|1|1"
        off = tv + "|0|0|0|1||0|0|1|0|1|0"
        self.assertTrue(tv_playback_matches([on, on], tv, broken=False))
        self.assertTrue(tv_playback_matches([off, off], tv, broken=True))
        for index, value in ((0, "Prop_TV_01_C_11"), (1, "1"), (2, "1"), (4, "0"), (5, "film.mov"),
                             (6, "1"), (7, "1"), (11, "1")):
            other = off.split("|")
            other[index] = value
            self.assertFalse(tv_playback_matches([off, "|".join(other)], tv, broken=True), index)
        self.assertFalse(tv_playback_matches([on, on.replace("film", "show")], tv, broken=False))
        self.assertFalse(tv_playback_matches([on, on.replace("film.mov", "")], tv, broken=False))

    def test_broken_bottle_requires_a_separate_melee_report_after_player_hit(self):
        with tempfile.TemporaryDirectory() as root:
            case = Path(root)
            run = case / "guest/clients/local/run"
            run.mkdir(parents=True)
            first = dict(event="native_melee_contact_relayed", status="applied", operation_id="player")
            for second in (first, dict(first, operation_id="glass", status="refused"), dict(first, operation_id="glass")):
                proof = dict(campaign="pair", glass_destroyed=True, friendly_fire=True,
                             crossroads=[dict(action="player-swing"), dict(action="glass-swing")],
                             crossroads_findings=[])
                (run / "events.jsonl").write_text(json.dumps(first) + "\n" + json.dumps(second), encoding="utf-8")
                audit_events(case, proof)
                accepted = second != first and second["status"] == "applied"
                self.assertEqual(proof["applied_melee_contacts"], 2 if accepted else 1)
                self.assertEqual(bool(proof["crossroads_findings"]), not accepted)

    def test_tv_shot_needs_the_right_actor_sequence_and_report(self):
        shot = dict(actor="Prop_TV_01_C_1", sequence=3)
        line = ("Stock projectile fixture shot=3 impact_actor=/Test.Test:PersistentLevel.Prop_TV_01_C_1 "
                "component=PropMesh point=(1,2,3) reportable=true")
        self.assertEqual(verify_tv_impact(shot, line), dict(shot, component="PropMesh"))
        for old, new in (("shot=3", "shot=1"), ("_C_1", "_C_11"), ("true", "false")):
            with self.assertRaises(RuntimeError):
                verify_tv_impact(shot, line.replace(old, new))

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

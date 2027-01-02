"""Read finalized private-pair events, independently of the last observed game state."""
from collections import Counter
import json
import re


def audit_events(case, proof):
    """Summarize warnings without copying player data or arbitrary log strings."""
    counts = proof["event_review"] = {}
    interactions = any(step["action"] in {"unlock", "lock", "tv-on", "tv-off"}
                       for step in proof.get("crossroads", []))
    for role, folder in (("host", case / "host/campaigns" / proof["campaign"]),
                         ("guest", case / "guest/clients/local")):
        log = folder / "run/events.jsonl"
        if not log.is_file() or log.stat().st_size == 0:
            counts[role] = None
            if role == "guest" and interactions:
                proof["crossroads_findings"].append("Guest switch event history unavailable")
            continue
        warnings = counts[role] = Counter()
        with log.open("rb") as lines:
            for line in lines:
                event = json.loads(line)
                kind = event["event"]
                if kind.endswith(("_rejected", "_unavailable", "_deferred", "_failed", "_timeout")):
                    reason = event.get("reason")
                    code = reason if isinstance(reason, str) and re.fullmatch("[a-z_]{1,90}", reason) else ""
                    warnings[kind + ("." + code if code else "")] += 1
        if "crossroads_findings" in proof:
            for key in warnings:
                if key.split(".", 1)[0].endswith("_worker_failed"):
                    proof["crossroads_findings"].append(f"{role} worker stopped ({key})")
        if role == "guest" and proof.get("ammo_handoff") and "stock_drop_projection_unavailable" in warnings:
            proof["crossroads_findings"].append("Unexpected legacy projection during resident pickup")
        if interactions and role == "guest":
            for key, count in warnings.items():
                if key.startswith("interaction_rejected.stock_switch_"):
                    proof["crossroads_findings"].append(f"Guest switch rejected {count} time(s) ({key})")

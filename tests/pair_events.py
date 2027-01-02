"""Read finalized private-pair events, independently of the last observed game state."""
from collections import Counter
import json
import re


def tv_playback_matches(values, actor, *, broken):
    """Test the stock player as well as the mirrored switch on both peers."""
    if len(values) != 2:
        return False
    clips = []
    for value in values:
        parts = value.split("|")
        if len(parts) != 12 or parts[0] != actor:
            return False
        _, working, box, power, destroyed, clip, playing, url, source, health, raw_power, light = parts
        if broken:
            # PropBroken can leave Power set, even after it removes the Box.
            if (working, box, power, destroyed, clip, playing, url, light) != (
                    "0", "0", "0", "1", "", "0", "0", "0"):
                return False
        elif not clip or (working, box, power, destroyed, playing, url, source, raw_power) != (
                "1", "1", "1", "0", "1", "1", "1", "1"):
            return False
        clips.append(clip)
    return clips[0] == clips[1]


def verify_tv_impact(shot, log):
    """Require the actual projectile to land on the inspected set."""
    sequence, actor = shot["sequence"], shot["actor"]
    if not re.fullmatch(r"Prop_TV_\d+_C_\d+", actor):
        raise ValueError("Unexpected TV actor")
    contact = re.compile(rf"Stock projectile fixture shot={sequence} impact_actor=\S+:PersistentLevel\."
                         rf"{re.escape(actor)} component=(\S+) point=\([^)]*\) reportable=true\b")
    if match := contact.search(log):
        return dict(shot, component=match[1])
    raise RuntimeError(f"Guest shot {sequence} did not report contact with {actor}")


def audit_events(case, proof):
    """Summarize warnings without copying player data or arbitrary log strings."""
    counts = proof["event_review"] = {}
    visits = proof.get("visits", [])
    crossings = sum(a["area"] != b["area"] for a, b in zip(visits, visits[1:]))
    exits = set()
    melee_contacts = set()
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
                if (role == "host" and kind == "native_departure_reports_checked" and event.get("kind") == "exit"
                        and event.get("awaiting") == 0 and event.get("interrupted") is False and event.get("epoch")):
                    exits.add(event["epoch"])
                if (role == "guest" and kind == "native_melee_contact_relayed"
                        and event.get("status") == "applied" and event.get("operation_id")):
                    melee_contacts.add(event["operation_id"])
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
    if proof.get("glass_destroyed"):
        expected = 1 + int(bool(proof.get("friendly_fire")) and any(
            step["action"] == "player-swing" for step in proof["crossroads"]))
        proof["applied_melee_contacts"] = len(melee_contacts)
        if len(melee_contacts) < expected:
            proof["crossroads_findings"].append("Missing guest melee report for broken glass")
    if crossings:
        proof["settled_exits"] = len(exits)
        if len(exits) != crossings:
            raise RuntimeError(f"Expected {crossings} settled exits, found {len(exits)} distinct visits")

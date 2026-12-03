"""Send scoped native Stardust route queries and settle exact stock effects."""

import re

from . import native_blue, native_dream, native_gold, native_resident_transport


COMMAND = "native-resident-dream-stock"
TRAVEL = "native-resident-host-dream-travel"
_ERROR = re.compile(r"[a-z][a-z0-9_]{1,95}")
_SIGNED = re.compile(r"0|-?[1-9][0-9]{0,9}")


def parse_reply(raw, request):
    if len(raw) > 1536 or not raw.endswith("\n") or len(request) not in (7, 11):
        raise RuntimeError("Invalid stock Stardust receipt")
    header, *body = (line.split("\t") for line in raw[:-1].split("\n"))
    verb, kind = request[5:7]
    if (len(header) != 9 or tuple(header[:8]) != (COMMAND + "-reply", "1", request[0], *request[2:7])
            or kind not in native_dream.BASE_SECONDS
            or (verb, len(request)) not in (("route", 7), ("effects", 11))):
        raise RuntimeError("The Stardust receipt did not match this host request")
    status = header[-1]
    if not body and _ERROR.fullmatch(status) and status not in ("ready", "applied"):
        raise RuntimeError(status)
    source, pawn = request[3:5]
    if verb == "route" and status == "ready" and len(body) == 1 and len(body[0]) == 4:
        destination, tarot, return_map, return_bed = body[0]
        tarot = "" if tarot == "-" else tarot
        return_bed = "" if return_bed == "-" else return_bed
        profile = native_dream.PROFILES.get(destination)
        if (profile and native_dream.destination_for(source, tarot) == destination
                and native_blue.valid_rest(source, return_map, return_bed)):
            return {"source": source, "pawn": pawn, "kind": kind, "destination": destination, "tarot": tarot,
                    "arrival": native_dream.ARRIVAL, "visit_seconds": profile.duration(kind),
                    "startup_seconds": profile.startup, "fade_seconds": profile.fade,
                    "return_map": return_map, "return_bed": return_bed}
    if verb == "effects" and status == "applied" and len(body) == 1 and len(body[0]) == 6:
        operation, destination, tarot, *values = body[0]
        mode = request[10]
        if ([operation, destination, tarot] == list(request[7:10]) and native_gold.valid_guid(operation)
                and native_dream.destination_for(source, "" if tarot == "-" else tarot) == destination
                and all(map(_SIGNED.fullmatch, values))):
            before, after, presentation_ms = map(int, values)
            if (-(2**31) <= before < after < 2**31 and mode in ("use", "recover")
                    and (presentation_ms == 0 or mode == "use" and 800 < presentation_ms <= 5800)):
                return {"source": source, "pawn": pawn, "kind": kind, "destination": destination,
                        "tarot": "" if tarot == "-" else tarot, "before": before, "after": after,
                        "stock_event": "Player_Teleport", "presentation_ms": presentation_ms}
    raise RuntimeError("The stock Stardust receipt did not verify the requested result")


async def route(host, bridge, kind):
    game = host.last_game
    scope, area, pawn = native_resident_transport._host_scope(host, game)
    result = await bridge.command(COMMAND, scope, area, pawn, "route", kind, timeout=4, update_status=False)
    return native_resident_transport._observed_host(bridge, scope, area, pawn, game), result


async def effects(host, bridge, trip, *, present):
    game = host.last_game
    scope, area, pawn = native_resident_transport._host_scope(host, game)
    if trip["source"] != area or not native_gold.valid_guid(trip["id"]):
        raise RuntimeError("The committed Stardust effects belong to another visit")
    result = await bridge.command(COMMAND, scope, area, pawn, "effects", trip["kind"], trip["id"], trip["destination"],
                                  trip["tarot"] or "-", "use" if present else "recover", timeout=5, update_status=False)
    return native_resident_transport._observed_host(bridge, scope, area, pawn, game), result


def travel_arguments(scope, source, destination, generation, trip):
    if trip["phase"] == "departing" and trip["effects"] == "applied":
        expected = trip["source"], trip["destination"]
        direction, bed, remaining = "outbound", "-", str(trip["before"] - 1)
    elif trip["phase"] == "returning":
        expected = trip["destination"], trip["return_map"]
        direction, bed, remaining = "return", trip["return_bed"] or "-", "-"
    else:
        raise ValueError("The stock dream travel phase is not committed")
    if (source, destination) != expected or source == destination:
        raise ValueError("The committed dream visit belongs to a different route")
    return [scope, direction, source, destination, bed, trip["kind"], trip["guid"], remaining, generation]


def verify_arrival(observed, trip):
    if trip["phase"] == "returning":
        marker = native_resident_transport.Travel("blue", trip["guid"], trip["destination"], trip["return_map"],
                                                 "Bed", trip["return_bed"])
    else:
        marker = native_resident_transport.Travel("dream", trip["guid"], trip["source"], trip["destination"],
                                                 native_dream.ARRIVAL)
    marker.verify_arrival(observed)

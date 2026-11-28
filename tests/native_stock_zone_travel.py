"""Drive two real stock overlaps and compare both seats' private stock saves."""

import asyncio
import ctypes
from hashlib import sha256
import os
import re

from tools.silverfish import native_host_save, runtime
from tools.silverfish.authored_routes import AUTHORED_ROUTES
from tools.silverfish.embedded_engine import _current_startup
from tools.silverfish.local_bridge import _loaded_bridge_library
from tools.silverfish.travel import CROSSROADS, OBSERVATORY

from ._native_resident_host_detached_save_fixture import (
    STARTER_BAG, character_state, message, wait_for, worker_events,
)


STOCK_ZONE_TRAVEL_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_ZONE_TRAVEL_PROOF"
STOCK_DOOR_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_DOOR_PROOF"
STOCK_CRATE_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_CRATE_PROOF"
ROUTES = tuple(next(route for route in AUTHORED_ROUTES if
                    (route.source, route.destination, route.entrance, route.kind) == (*leg, "Obsv_Etr", "overlap"))
               for leg in ((OBSERVATORY, CROSSROADS), (CROSSROADS, OBSERVATORY)))
COMPLETE = "b-stock-travel-complete.json"


class StockZoneFixture:
    def __init__(self, worker, pause_exit, role):
        assert pause_exit is not None
        library = _loaded_bridge_library(_current_startup(()).image)
        assert library is not None, "The isolated stock zone test add-on was not loaded"
        self.submit = library.SilverfishZoneTravelFixtureSubmitV1
        self.submit.argtypes, self.submit.restype = [ctypes.c_char_p, ctypes.c_uint, ctypes.c_char_p], ctypes.c_uint64
        self.copy = library.SilverfishZoneTravelFixtureCopyV1
        self.copy.argtypes, self.copy.restype = [ctypes.c_uint64, ctypes.c_void_p, ctypes.c_uint32], ctypes.c_uint32
        self.worker, self.pause_exit, self.role = worker, pause_exit, role

    async def action(self, action, pawn=""):
        def offered():
            armed = self.worker.last_game.get("stock_pause_exit", {})
            if (armed.get("role"), armed.get("state"), armed.get("press")) == (self.role, "armed", 0):
                return self.pause_exit.active_token()
            return None

        token = await wait_for(offered, f"the current {self.role} fixture scene", timeout=12)
        serial = self.submit(token.encode("ascii"), action, pawn.encode("ascii"))
        assert serial, (action, pawn)
        buffer = ctypes.create_string_buffer(16_384)

        def read():
            size = self.copy(serial, buffer, len(buffer))
            return buffer[:size] if size else None

        return await wait_for(read, f"the exact stock zone fixture action {action}", timeout=7)


def stock_inventory(profile, guid, name):
    assert isinstance(profile, bytes) and profile.startswith(b"(") and profile.endswith(b")")
    assert re.fullmatch(rb"[A-F0-9]{32}", guid)
    assert all(value in profile for value in (name.encode(), b"WeirdLuck", b"Fem_02", b"SM_Head_UV_01"))
    return {"profile_sha256": sha256(profile).hexdigest(), "starter_guid": guid.decode("ascii")}


async def detached_inventory(bridge, host, name, character, pawn):
    body = await bridge.capture_guest_inventory(
        host.control.generation, host.zone_epoch, host.last_game["map"], character, pawn)
    layout, row, *items = body.splitlines()
    assert layout.startswith(b"inventory-layout\t"), layout
    tag, schema, encoded = row.split(b"\t")
    assert (tag, schema) == (b"character-profile", b"1")
    starters = [item.split(b"\t", 5) for item in items if STARTER_BAG in item]
    assert len(starters) == 1 and starters[0][:2] == [b"item", b"backpack"], starters
    return stock_inventory(bytes.fromhex(encoded.decode("ascii")), starters[0][3], name)


async def local_inventory(fixture, name):
    async with asyncio.timeout(14):
        while True:
            reply = await fixture.action(1)
            if reply not in (b"zone_fixture_guest_save_not_ready", b"zone_fixture_pause_lease_unavailable"):
                break
            await asyncio.sleep(.075)
    tag, _, fields = reply.partition(b"\t")
    assert tag == b"inventory", reply
    guid, profile = fields.split(b"\t", 1)
    return stock_inventory(profile, guid, name)


async def travel_guest(shared, client, pause_exit, identity, name, role_frame):
    fixture = StockZoneFixture(client, pause_exit, "guest")
    before = expected = await local_inventory(fixture, name)
    runtime.write_json(shared / "a-travel-0.json", {**identity, "map": OBSERVATORY, "inventory": before})
    if os.environ.get(STOCK_CRATE_FLAG) == "1":
        from . import _native_stock_crate_live_fixture as crates

        initial = {**identity, "map": OBSERVATORY}
        await crates.run_optional(shared, initial, "a", crates.guest(shared, fixture, client, initial),
                                  name="crate", area=OBSERVATORY)
        if os.environ.get(crates.CLAIM_FLAG) == "1":
            await crates.run_optional(shared, initial, "a", crates.guest_claim(shared, fixture, client, initial),
                                      name="crate-claim", area=OBSERVATORY)
    for index, route in enumerate(ROUTES, 1):
        old = identity

        def arrived():
            frame = client.last_game
            if (client.host_session == old["session"] and client.zone_epoch != old["visit"]
                    and frame.get("state") == "connected" and frame.get("map") == route.destination
                    and frame.get("save_scope") == old["scope"] and frame.get("server_connection") is True):
                return frame
            return None

        frame = await wait_for(arrived, f"the ordinary guest reattach on leg {index}", timeout=50)
        sequence = role_frame(frame, "guest", client.bridge, area=route.destination)
        assert sequence > old["sequence"]
        inventory = await local_inventory(fixture, name)
        assert inventory == expected, (route, inventory, expected)
        identity = {**old, "map": route.destination, "visit": client.zone_epoch, "sequence": sequence,
                    "pawn": frame["pawns"]["local"]["name"], "inventory": inventory}
        assert identity["pawn"] != old["pawn"]
        runtime.write_json(shared / f"a-travel-{index}.json", identity)
        if index == 1 and os.environ.get(STOCK_DOOR_FLAG) == "1":
            from . import _native_stock_door_live_fixture as doors

            await doors.run_optional(shared, identity, "a", doors.guest(shared, fixture, client, identity))
            if doors.guest_presses_verified(shared, identity):
                await doors.run_optional(shared, identity, "a", doors.observe_host_local(shared, fixture, client, identity),
                                         name="door-host")
    complete = await message(shared / COMPLETE, lambda row: row.get("session") == identity["session"], timeout=45)
    assert complete["legs"][-1]["arrival_visit"] == identity["visit"], complete
    return identity


async def travel_host(shared, engine, host, pause_exit, identity, character, pawn, name, checkpoint, bound):
    fixture = StockZoneFixture(host, pause_exit, "host")
    session = identity["session"]
    guest = await message(shared / "a-travel-0.json", lambda row: row.get("session") == session, timeout=28)
    expected = await detached_inventory(engine.bridge, host, name, character, pawn)
    assert guest["inventory"] == expected
    if os.environ.get(STOCK_CRATE_FLAG) == "1":
        from . import _native_stock_crate_live_fixture as crates

        await crates.run_optional(shared, guest, "b", crates.host(shared, fixture, engine, host, guest,
                                                                    character, pawn, checkpoint),
                                  name="crate", area=OBSERVATORY)
        if os.environ.get(crates.CLAIM_FLAG) == "1":
            await crates.run_optional(shared, guest, "b", crates.host_claim(shared, fixture, engine, host, guest,
                                                                            character, pawn, checkpoint),
                                      name="crate-claim", area=OBSERVATORY)
    old_driver = None
    legs = []

    def prior_event(route):
        matches = [row for row in worker_events(host.control) if
                   row.get("event") == "native_authored_zone_request" and row.get("source") == route.source
                   and row.get("destination") == route.destination and row.get("actor") == route.actor
                   and row.get("entrance") == route.entrance]
        assert len(matches) <= 1, matches
        return matches[0] if matches else None

    for index, route in enumerate(ROUTES, 1):
        start = host.last_game
        driver = start["native_roster"]["driver"]
        assert start["map"] == route.source and start["save_scope"] == identity["scope"]
        assert host.zone_epoch == guest["visit"] and (old_driver is None or old_driver == driver)
        revision = checkpoint(engine)["revision"]
        assert prior_event(route) is None
        for step, result in ((2, b"stock_approach_positioned"), (3, b"stock_approach_positioned"),
                             (4, b"stock_overlap_entered")):
            actual = await fixture.action(step, pawn)
            assert actual == result, (route, step, actual)
        event = await wait_for(lambda: prior_event(route), f"the exact stock overlap result on leg {index}", timeout=42)
        assert event.get("kind") == "overlap" and type(event.get("exit_crossing")) is int and event["exit_crossing"] > 0
        result = event["result"]
        assert result["ok"] and result["map"] == route.destination and result["entrance"] == route.entrance, event
        visit = result["travel_epoch"]
        assert visit != guest["visit"] and visit == host.zone_epoch
        assert checkpoint(engine)["revision"] == result["revision"] > revision, result
        committed = checkpoint(engine)
        guest_save = character_state(committed, character)["native_guest_save"]
        native_host_save.guest_record(host.native_profile, guest_save, character)
        assert committed["world"]["map"] == route.destination and guest_save["map"] == route.source

        guest = await message(shared / f"a-travel-{index}.json", lambda row: (
            row.get("session"), row.get("visit"), row.get("map")) == (session, visit, route.destination), timeout=45)
        target = await wait_for(bound, f"the exact detached destination guest on leg {index}", timeout=18)
        frame = host.last_game
        assert target != pawn and frame["map"] == route.destination and frame["remote_clients"] == 1
        rebound = frame.get("native_guest_save_member_frames", {}).get(target, {})
        assert rebound.get("state") == "restored" and rebound.get("slot") == guest_save["slot"], rebound
        assert rebound.get("pawn") == target and frame["save_scope"] == identity["scope"]
        old_driver = frame["native_roster"]["driver"]
        assert old_driver != driver
        arrival = frame.get("native_authored_arrival", {})
        assert arrival.get("destination") == route.destination and arrival.get("placement") == "arrow", arrival
        assert arrival.get("actor", "").endswith("." + route.arrival_actor), arrival
        inventory = await detached_inventory(engine.bridge, host, name, character, target)
        assert inventory == guest["inventory"] == expected
        legs.append({"departure": event, "arrival": arrival, "arrival_visit": visit, "source_driver": driver,
                     "destination_driver": old_driver, "guest_pawn": target, "guest_save": guest_save,
                     "verified_inventory": inventory})
        pawn = target
        if index == 1 and os.environ.get(STOCK_DOOR_FLAG) == "1":
            from . import _native_stock_door_live_fixture as doors

            await doors.run_optional(shared, guest, "b", doors.host(shared, fixture, engine, host, guest,
                                                                   character, pawn, checkpoint))
            if doors.guest_presses_verified(shared, guest):
                await doors.run_optional(shared, guest, "b",
                                         doors.press_host_local(shared, fixture, engine, host, guest, character, checkpoint),
                                         name="door-host")
    runtime.write_json(shared / COMPLETE, {"pid": engine.pid, "session": session, "legs": legs,
                                         "verified": True, "character": character})
    return pawn

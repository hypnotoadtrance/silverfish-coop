"""Drive stock travel and verify the two seats in their current private saves."""

import asyncio
from contextlib import contextmanager, nullcontext
from dataclasses import replace
import ctypes
from hashlib import sha256
import math
import os
import re
from shutil import copyfile
import sys
import time
import uuid
from unittest.mock import patch

from tools.silverfish import (
    link, local_bridge, native_anomaly_effects, native_blue, native_board_contract, native_destructibles, native_dream,
    native_finite_shop, native_flood_jammer, native_guest_weapon,
    native_guest_clock, native_guest_drop_record, native_host_save, native_inventory, native_inventory_layout,
    native_footsteps, native_loot, native_mushrooms, native_resident_combat, native_resident_consumable,
    native_resident_transport, native_sealed_package,
    native_stock_quest_journal, native_stock_switch, native_storm_ambience,
    native_weather_view, native_world_loot, resident_avatar, runtime, steam_cloud,
)
from tools.silverfish.authored_routes import AUTHORED_ROUTES, MAPS as EXPANDED_MAPS
from tools.silverfish.content_paths import named_actor
from tools.silverfish.embedded_engine import _current_startup
from tools.silverfish.guest_weapon_profiles import NINE_MM_AP, NINE_MM_BALL
from tools.silverfish.local_bridge import (
    FRAME_INTERVAL_UPPER_US, LocalCommandNotSubmitted, LocalCommandReplyUnavailable, _loaded_bridge_library,
)
from tools.silverfish.travel import AUTHORED_MAPS, CISTERN, CROSSROADS, EXCHANGE, LAB_E206, LAKE, OBSERVATORY

from ._native_resident_host_detached_save_fixture import (
    SELECTABLE_SETTINGS, STARTER_BAG, character_state, fingerprint, message, wait_for, worker_events,
)


STOCK_ZONE_TRAVEL_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_ZONE_TRAVEL_PROOF"
LAB_TERMINAL_ACTOR = f"Terminal_BP_C {LAB_E206}.Lab_E206_P:PersistentLevel.Terminal_BP_C_1"
STOCK_DOOR_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_DOOR_PROOF"
STOCK_CRATE_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_CRATE_PROOF"
STOCK_OBSERVATORY_CABINET_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_OBSERVATORY_CABINET_PROOF"
STOCK_QUICK_SLOT_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_QUICK_SLOT_PROOF"
STOCK_INVENTORY_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_INVENTORY_PROOF"
STOCK_RELOAD_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_RELOAD_PROOF"
STOCK_MELEE_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_MELEE_PROOF"
GUEST_ONLY_MELEE_COMPONENT = "GuestOnlyPresentationComponent"
STOCK_LINGERING_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_LINGERING_PROOF"
STOCK_ANOMALY_MAP_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_ANOMALY_MAP_PROOF"
STOCK_PERSONAL_USE_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_PERSONAL_USE_PROOF"
STOCK_POWER_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_POWER_PROOF"
STOCK_GAS_LAMP_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_GAS_LAMP_PROOF"
STOCK_LAMP_RETIREMENT_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_LAMP_RETIREMENT_PROOF"
STOCK_AVATAR_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_AVATAR_PROOF"
STOCK_GAS_LAMP_ACTION = 204
STOCK_AVATAR_READ_ACTION = 205
OBSERVATORY_GAS_LAMPS = tuple(
    f"Prop_GassLight_{variant}_C {OBSERVATORY}.Observitory_P:PersistentLevel.Prop_GassLight_{variant}_C_1"
    for variant in ("01", "02")
)
STOCK_FIRE_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_FIRE_PROOF"
STOCK_DIG_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_DIG_PROOF"
STOCK_HOST_PROP_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_HOST_PROP_PROOF"
STOCK_TIMED_CRATE_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_TIMED_CRATE_PROOF"
STOCK_GUEST_PROP_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_GUEST_PROP_PROOF"
STOCK_HOST_PROP_ACTOR = f"{CROSSROADS}.CrossRoads_P:PersistentLevel.Prop_TypeWriter_C_3"
STOCK_WEATHER_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_WEATHER_PROOF"
STOCK_STORM_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_STORM_PROOF"
STOCK_BOARD_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_BOARD_PROOF"
STOCK_COOKED_MEAL_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_COOKED_MEAL_PROOF"
STOCK_MERCHANT_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_MERCHANT_PROOF"
STOCK_WORKBENCH_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_WORKBENCH_PROOF"
STOCK_FLAYER_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_FLAYER_PROOF"
STOCK_NPC_IDENTITY_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_NPC_IDENTITY_PROOF"
STOCK_NPC_BARTER_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_NPC_BARTER_PROOF"
STOCK_SPAWNED_NPC_SHOT_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_SPAWNED_NPC_SHOT_PROOF"
STOCK_SPAWNED_NPC_MELEE_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_SPAWNED_NPC_MELEE_PROOF"
STOCK_REST_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_REST_PROOF"
STOCK_INVENTORY_DROP_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_INVENTORY_DROP_PROOF"
STOCK_SCRIPTED_TRAVEL_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_SCRIPTED_TRAVEL_PROOF"
STOCK_MAP_PACKAGE_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_MAP_PACKAGE_PROOF"
STOCK_PLACED_PICKUP_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_PLACED_PICKUP_PROOF"
STOCK_MUSHROOM_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_MUSHROOM_PROOF"
STOCK_LOCKPICK_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_LOCKPICK_PROOF"
STOCK_STASH_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_STASH_PROOF"
STOCK_STREAMED_STASH_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_STREAMED_STASH_PROOF"
STOCK_JAMMER_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_JAMMER_PROOF"
STOCK_AUTHORED_CONTAINERS_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_AUTHORED_CONTAINERS_PROOF"
STOCK_GUEST_CLOCK_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_GUEST_CLOCK_PROOF"
CROSSROADS_TRANSPORT_FLAG = "SILVERFISH_COOP_NATIVE_CROSSROADS_TRANSPORT_PROOF"
CROSSROADS_STATUS_MEMORY_TRIAL = False
CROSSROADS_BLUEPRINT_TIMING_TRIAL = False
CROSSROADS_NATURAL_COLLECTION_TRIAL = False
AUTHORED_TRUNK_TRIAL = False
CROSSROADS_TIMING_TIMEOUT = (26 + 18 * CROSSROADS_STATUS_MEMORY_TRIAL
                             + 48 * CROSSROADS_BLUEPRINT_TIMING_TRIAL + 27 * CROSSROADS_NATURAL_COLLECTION_TRIAL)
PARTY_RECOVERY_FLAG = "SILVERFISH_COOP_NATIVE_PARTY_RECOVERY_PROOF"
WIPE_TRAVEL_FLAG = "SILVERFISH_COOP_NATIVE_PARTY_WIPE_TRAVEL_PROOF"
STORM_ROOT = "/Game/Classes/Weather/Storms/"
STORM_LIGHTNING = STORM_ROOT + "LightningStorm_BP.LightningStorm_BP_C"
STORM_PESTILENCE = STORM_ROOT + "PestilenceStorm_BP.PestilenceStorm_BP_C"
STORM_PHASES = (("lightning", "active", STORM_LIGHTNING, 44), ("pestilence", "active", STORM_PESTILENCE, 45),
                ("fading", "fading", STORM_PESTILENCE, 46), ("idle", "idle", None, None))
# StormMaster reverses the stock ten-second timeline at half speed.
STORM_IDLE_TIMEOUT = 33
QUICK_SLOT_RECEIPT = "b-stock-quick-slot-proof.json"
QUICK_SLOT_PISTOL = b"/Game/Classes/Weapons/Wep_RustyPistol.Wep_RustyPistol_C"
ROUTES = tuple(next(route for route in AUTHORED_ROUTES if
                    (route.source, route.destination, route.entrance, route.kind) == (*leg, "Obsv_Etr", "overlap"))
               for leg in ((OBSERVATORY, CROSSROADS), (CROSSROADS, OBSERVATORY)))
SCRIPTED_LEGS = (
    ("green", OBSERVATORY), ("purple", CISTERN), ("discovered-door", CROSSROADS), ("red", LAB_E206), ("red", LAB_E206),
    ("red", CISTERN), ("purple", LAKE), ("blue", OBSERVATORY), ("stardust", EXCHANGE), ("dream-return", OBSERVATORY),
)
COMPLETE = "b-stock-travel-complete.json"
SIMMI_QUEST = "Clt_Brandy"
SIMMI_BOARD = f"BountyBoard_BP_C {OBSERVATORY}.Observitory_P:PersistentLevel.BountyBoard_BP_C_0"
BOARD_INTERACT_RETRY = {b"door_fixture_guest_not_at_knob", b"door_fixture_guest_input_not_ready",
                        b"door_fixture_stock_input_not_ready", b"zone_fixture_pause_lease_unavailable"}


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
        self._wipe_token = None
        self._resumed_wipe = False
        self._crossroads_sample_token = None

    def reset_wipe_token(self):
        self._wipe_token = None

    def use_resumed_wipe(self):
        assert self.role == "guest" and self._wipe_token is None
        self._resumed_wipe = True

    async def action(self, action, pawn=""):
        def offered():
            armed = self.worker.last_game.get("stock_pause_exit", {})
            if (armed.get("role"), armed.get("state"), armed.get("press")) == (self.role, "armed", 0):
                return self.pause_exit.active_token()
            return None

        def submit():
            argument = pawn
            if action == 153:
                token = self._crossroads_sample_token
            elif (106 <= action <= 108 or action == 188) and self._wipe_token:
                token = self._wipe_token
            elif 106 <= action <= 108 and self._resumed_wipe:
                visit = self.worker.stock_interaction_scope()
                if visit is None:
                    return None
                session, token, area, local = visit
                save = self.worker.last_game.get("save_scope", "")
                argument = f"resume-wipe|{session}|{save}|{area}|{local}|{pawn}"
            else:
                token = offered()
            if token and (serial := self.submit(token.encode("ascii"), action, argument.encode("ascii"))):
                return serial, token
            return None

        serial, token = await wait_for(submit, f"the {self.role} fixture to accept action {action}", timeout=12)
        buffer = ctypes.create_string_buffer(16_384)

        def read():
            size = self.copy(serial, buffer, len(buffer))
            return buffer[:size] if size else None

        result = await wait_for(read, f"the exact stock zone fixture action {action}", timeout=7)
        if action == 152 and result == b"stock-crossroads-frame-sample-started":
            self._crossroads_sample_token = token
        elif action == 153:
            self._crossroads_sample_token = None
        if action == 104:
            if (result.startswith((b"stock-party-wipe-staged\t", b"stock-party-wipe-travel-staged\t"))
                    or result == b"stock-party-wipe-guest-seeded"):
                self._wipe_token = token
            elif result == b"stock-party-wipe-rules-restored":
                self._wipe_token = None
        return result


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


def quick_slot_match(identity, row):
    return (row.get("session"), row.get("visit"), row.get("map")) == (
        identity["session"], identity["visit"], identity["map"])


def quick_slot_row(reply, guid, selected=True):
    tag, identity, index, selection, actor = reply.decode("ascii").split("\t")
    assert (tag, identity, index) == ("quick-slot", guid, "1"), reply
    if selected is not None:
        assert (selection == index) == selected and actor.startswith("Wep_RustyPistol_C ") == selected, reply
    return {"guid": guid, "slot": int(index), "selected": int(selection), "actor": actor}


def quick_slot_arguments(host, character, pawn, guid):
    return "|".join((host.last_game["save_scope"], character, pawn, guid))


async def quick_slot_canonical(engine, host, character, pawn, guid, area, expected_rounds=7, *, captured=None):
    body = await engine.bridge.capture_guest_inventory(host.control.generation, host.zone_epoch, area, character, pawn)
    header, *rows = body.splitlines()
    layout, _, _, selected, _ = header.split(b"\t")
    assert layout == b"inventory-layout" and selected == b"1", header
    row, = [entry.split(b"\t", 5) for entry in rows
            if entry.startswith(b"item\tequipment\t1\t" + guid.encode("ascii") + b"\t")]
    count = re.search(rb"\bAmmo_6_4B455DAC4579E0B5AA2B1794FFE3E788=([0-9]+)\b", row[5])
    assert row[4] == QUICK_SLOT_PISTOL and count, row
    assert int(count[1]) == expected_rounds, row
    if captured is not None:
        captured.update(item=row[5].decode("utf-8"), magazine=int(count[1]))
    return sha256(row[5]).hexdigest()


async def observe_stock_ladder(fixture, actor, state):
    expected = f"stock-ladder-{state}".encode("ascii")
    latest = None
    try:
        async with asyncio.timeout(8):
            while (latest := await fixture.action(127, actor)) != expected:
                assert latest in {b"stock-ladder-released", b"stock-ladder-pending", b"stock-ladder-mounted",
                                  b"zone_fixture_pause_lease_unavailable"}, latest
                await asyncio.sleep(.08)
    except TimeoutError as error:
        raise AssertionError(f"The {fixture.role} ladder did not report {state} for {actor}. Last reply {latest!r}.") from error


async def _mushroom_fixture_action(fixture, action, argument):
    async with asyncio.timeout(8):
        while True:
            reply = await fixture.action(action, argument)
            if not (reply == b"zone_fixture_pause_lease_unavailable" or reply.startswith(b"stock_mushroom_waiting_")
                    or reply.startswith((b"stock_placed_waiting_interact\tdoor_fixture_guest_input_not_ready",
                                         b"stock_placed_waiting_interact\tdoor_fixture_stock_input_not_ready"))):
                return reply
            await asyncio.sleep(.075)


async def prove_guest_stock_mushroom(shared, fixture, client, identity):
    before = fingerprint(client.bridge.process.profile)
    matches = lambda row: quick_slot_match(identity, row)
    for lane in range(4):
        target = await message(shared / f"b-stock-mushroom-stage-{lane}.json", matches, timeout=14)
        mushroom = target["fruit"]
        assert (mushroom["map"], mushroom["id"]) == (
            CROSSROADS, native_mushrooms.identity(mushroom["patch"], mushroom["patch_guid"]))
        projected = await wait_for(lambda: client.last_game.get(native_world_loot.KEY, {}).get(mushroom["id"]),
                                   "the natural mushroom's guest replica", timeout=9)
        assert (client.host_session, client.zone_epoch) == (identity["session"], identity["visit"])
        assert (projected["map"], projected["epoch"], projected["class_path"], projected["pawn"]) == (
            CROSSROADS, client.world_loot.epoch, mushroom["class_path"], identity["pawn"])
        raw = await _mushroom_fixture_action(fixture, 144, projected["actor"])
        pressed = raw.startswith(b"stock-placed-fired\t")
        if pressed:
            _, actor, class_path = raw.decode("utf-8").split("\t")
            assert (actor, class_path) == (projected["actor"].split(" ", 1)[1], mushroom["class_path"])
        else:
            assert raw.startswith((b"stock_placed_waiting_interact\tdoor_fixture_guest_not_at_knob",
                                   b"stock_placed_waiting_interact\tdoor_fixture_stock_focus_missed_exact_knob")), raw
        runtime.write_json(shared / f"a-stock-mushroom-press-{lane}.json", {
            **identity, "pressed": pressed, "replica": projected["actor"], "stock_result": raw.decode("utf-8"),
        })
        if pressed:
            break
    else:
        raise AssertionError("The exact mushroom replica was out of reach of stock Interact")

    settled = await message(shared / "b-stock-mushroom-settled.json", matches, timeout=16)
    assert (settled["id"], settled["class_path"]) == (mushroom["id"], mushroom["class_path"])
    raw = await _mushroom_fixture_action(fixture, 144, f"inventory:{settled['guid']}")
    tag, guid, class_path, row = raw.decode("utf-8").split("\t", 3)
    assert (tag, guid, class_path) == ("stock-mushroom-inventory", settled["guid"], mushroom["class_path"]), raw
    assert sha256(row.encode("utf-8")).hexdigest() == settled["inventory_sha256"], (row, settled)
    await wait_for(lambda: mushroom["id"] not in client.last_game.get(native_world_loot.KEY, {}),
                   "retirement of the exact guest mushroom replica", timeout=8)
    assert fingerprint(client.bridge.process.profile) == before
    runtime.write_json(shared / "a-stock-mushroom-proof.json", {
        **identity, "verified": True, "id": mushroom["id"], "guid": settled["guid"],
        "class_path": mushroom["class_path"], "replica": projected["actor"], "stock_interact": True,
        "inventory_sha256": settled["inventory_sha256"], "guest_files_unchanged": True,
    })


async def prove_host_stock_mushroom(shared, fixture, engine, host, identity, character, pawn, checkpoint):
    before = fingerprint(engine.profile, engine.session_directory)
    revision = checkpoint(engine)["revision"]
    matches = lambda row: quick_slot_match(identity, row)
    inventory = (host.control.generation, identity["visit"], CROSSROADS, character, pawn)
    previous = stock_reload_rows(await engine.bridge.capture_guest_inventory(*inventory))
    staged = False
    try:
        for lane in range(4):
            raw = await _mushroom_fixture_action(fixture, 143, pawn)
            tag, patch, actor = raw.decode("utf-8").split("\t")
            assert tag == "stock-mushroom-staged", raw
            staged = True
            fruit = await wait_for(lambda: next((row for row in host.last_game.get(native_mushrooms.KEY, {}).values()
                                                if (row["patch"], row["actor"]) == (patch, actor)), None),
                                   "the authoritative patch's exact fruit GUID", timeout=10)
            source = native_mushrooms.placed_source(patch, fruit["patch_guid"])
            runtime.write_json(shared / f"b-stock-mushroom-stage-{lane}.json", {**identity, "fruit": fruit})
            pressed = await message(shared / f"a-stock-mushroom-press-{lane}.json", matches, timeout=17)
            if pressed["pressed"]:
                break
        else:
            raise AssertionError("The guest could not harvest the target mushroom with stock Interact")

        claim = await wait_for(lambda: next((event for event in worker_events(host.control)
                               if event.get("event") == "native_resident_mushroom_claimed"
                               and (event.get("actor"), event.get("owner"), event.get("epoch")) ==
                                   (source, character, identity["visit"])), None),
                               "the qualified stock mushroom claim", timeout=12)
        guid, class_path = claim["guid"], fruit["class_path"]
        assert (claim["class_path"], claim["map"], claim["mode"]) == (class_path, CROSSROADS, 0)
        assert claim["status"] in ("claimed", "merged"), claim
        current = stock_reload_rows(await engine.bridge.capture_guest_inventory(*inventory))
        origin, item, row = current.pop(guid)
        assert (origin, item) == ("backpack", class_path), claim
        if claim["status"] == "merged":
            old_origin, old_item, old_row = previous.pop(guid)
            assert (old_origin, old_item) == (origin, item)
            assert int(RELOAD_ROUNDS.search(row)[1]) - int(RELOAD_ROUNDS.search(old_row)[1]) == max(1, fruit["amount"])
        assert current == previous, "The claim changed an unrelated inventory row"

        await wait_for(lambda: fruit["id"] not in host.last_game.get(native_mushrooms.KEY, {}),
                       "removal from the authoritative mushroom patch", timeout=8)
        inventory_sha256 = sha256(row.encode("utf-8")).hexdigest()
        runtime.write_json(shared / "b-stock-mushroom-settled.json", {
            **identity, "id": fruit["id"], "guid": guid, "class_path": class_path,
            "operation_id": claim["operation_id"], "inventory_sha256": inventory_sha256,
        })
        local = await message(shared / "a-stock-mushroom-proof.json", matches, timeout=15)
        assert (local["id"], local["guid"], local["replica"]) == (fruit["id"], guid, pressed["replica"])
        assert_checkpoint_unchanged(engine, checkpoint, revision, before)
        runtime.write_json(shared / "b-stock-mushroom-proof.json", {
            **local, "authoritative_actor": actor, "patch": patch, "patch_guid": fruit["patch_guid"],
            "checkpoint_unchanged": True,
        })
    finally:
        if staged:
            restored = await _mushroom_fixture_action(fixture, 145, pawn)
            assert restored == b"stock-mushroom-restored", restored


async def _lockpick_fixture_action(fixture, action, argument=""):
    async with asyncio.timeout(8):
        while True:
            result = await fixture.action(action, argument)
            if not (result == b"zone_fixture_pause_lease_unavailable" or result.startswith(b"stock_lockpick_waiting_")):
                return result
            await asyncio.sleep(.075)


async def _lockpick_state(fixture, argument="", *, locked, looted, in_stock, held=None):
    async with asyncio.timeout(8):
        while True:
            raw = await _lockpick_fixture_action(fixture, 148, argument)
            tag, current_lock, current_loot, stored, active, slot = raw.decode("utf-8").split("\t")
            assert tag == "stock-lockpick-state", raw
            if ((int(current_lock), int(current_loot), int(stored)) == (locked, looted, in_stock)
                    and (held is None or int(active) == held)):
                return int(slot)
            await asyncio.sleep(.1)


async def _restore_lockpick_fixture(fixture, pawn=""):
    result = await _lockpick_fixture_action(fixture, 150, pawn)
    assert result in (b"stock-lockpick-restored", b"stock_lockpick_fixture_not_staged"), result


def _lockpick_actor_path(identity):
    return identity.rsplit(" ", 1)[-1].rsplit("|", 1)[-1]


async def prove_guest_stock_lockpick(shared, fixture, client, identity):
    before = fingerprint(client.bridge.process.profile)
    matches = lambda row: quick_slot_match(identity, row)
    armed = False
    try:
        for lane in range(4):
            stage = await message(shared / f"b-stock-lockpick-stage-{lane}.json", matches, timeout=16)
            if not armed:
                armed = True
                assert await _lockpick_fixture_action(fixture, 147, str(stage["slot"])) == b"stock-lockpick-equipped"
                assert await _lockpick_state(fixture, locked=1, looted=0, in_stock=2, held=2) == stage["slot"]
            result = await _lockpick_fixture_action(fixture, 149)
            assert result in (b"stock-lockpick-started", b"stock_lockpick_fixture_focus_miss"), result
            runtime.write_json(shared / f"a-stock-lockpick-start-{lane}.json", {
                **identity, "started": result == b"stock-lockpick-started",
            })
            if result == b"stock-lockpick-started":
                break
        else:
            raise AssertionError("Could not focus the stock Heavy Lockpick on the Observatory locker")

        event = await wait_for(lambda: next((row for row in worker_events(client.control)
                               if row.get("event") == "native_guest_lockpick"
                               and row.get(native_loot.LOCKPICK_RESULT, {}).get("guid") == stage["guid"]), None),
                               "the Heavy Lockpick stock result", timeout=14)
        proof = event[native_loot.LOCKPICK_RESULT]
        assert (proof["map"], proof["locked"], proof["remaining"]) == (OBSERVATORY, False, 1), proof
        assert native_loot.resident_lockpick_actor(proof["crate"], OBSERVATORY, "crate"), proof
        assert _lockpick_actor_path(proof["crate"]) == _lockpick_actor_path(stage["actor"]), proof
        assert await _lockpick_state(fixture, locked=0, looted=0, in_stock=1, held=1) == stage["slot"]
        accepted = await message(shared / "b-stock-lockpick-settled.json", matches, timeout=12)
        assert accepted["guid"] == proof["guid"], accepted

        opened = await _lockpick_fixture_action(fixture, 151)
        crate_path = _lockpick_actor_path(proof["crate"])
        assert crate_path and opened.startswith(b"stock-placed-fired\t" + crate_path.encode("ascii") + b"\t"), opened
        roll = await wait_for(lambda: client.gameplay.get(native_loot.STATE_KEY, {}).get(proof["crate"]),
                              "the newly opened locker's shared stock roll", timeout=12)
        assert fingerprint(client.bridge.process.profile) == before
        runtime.write_json(shared / "a-stock-lockpick-proof.json", {
            **identity, "verified": True, "actor": proof["crate"], "guid": proof["guid"], "slot": stage["slot"],
            "remaining": proof["remaining"], "lockpick_input": True, "stock_interact": True,
            "roll": roll["id"], "guest_files_unchanged": True,
        })
    finally:
        if armed:
            await _restore_lockpick_fixture(fixture)


async def prove_host_stock_lockpick(shared, fixture, engine, host, identity, character, pawn, checkpoint):
    before = fingerprint(engine.profile, engine.session_directory)
    revision = checkpoint(engine)["revision"]
    matches = lambda row: quick_slot_match(identity, row)
    attempted = False
    command = engine.bridge.command
    competing_unlock = False

    async def settle_after_competing_unlock(action, *fields, **options):
        nonlocal competing_unlock
        if action != native_loot.LOCKPICK_RESIDENT or fields[4:6] != (OBSERVATORY, guid) or competing_unlock:
            return await command(action, *fields, **options)
        # Change the host lock before forwarding the real report, leaving the guest's pick count intact.
        crate, guest_pawn, guest, _, area, pick, _, quantity, spent, kind = fields
        assert (quantity, spent) == ("2", "1"), fields
        first = await command(action, crate, guest_pawn, guest, uuid.uuid4().hex, area, pick,
                              "1", quantity, "0", kind, **options)
        assert first["ack"]["message"] == "unlocked:2", first
        competing_unlock = True
        receipt = await command(action, *fields, **options)
        replay = await command(action, *fields, **options)
        assert receipt["ack"]["message"] == replay["ack"]["message"] == "unlocked:1", (receipt, replay)
        return receipt

    try:
        with patch.object(engine.bridge, "command", settle_after_competing_unlock):
            for lane in range(4):
                attempted = True
                raw = await _lockpick_fixture_action(fixture, 146, pawn)
                tag, slot, guid, actor = raw.decode("utf-8").split("\t")
                assert tag == "stock-lockpick-staged", raw
                runtime.write_json(shared / f"b-stock-lockpick-stage-{lane}.json", {
                    **identity, "actor": actor, "guid": guid, "slot": int(slot),
                })
                attempt = await message(shared / f"a-stock-lockpick-start-{lane}.json", matches, timeout=19)
                if attempt["started"]:
                    break
            else:
                raise AssertionError("The guest did not start a stock lockpick attempt")
            assert await _lockpick_state(fixture, pawn, locked=0, looted=0, in_stock=1) == int(slot)
        assert competing_unlock
        inventory = (host.control.generation, identity["visit"], OBSERVATORY, character, pawn)
        origin, item_class, row = stock_reload_rows(await engine.bridge.capture_guest_inventory(*inventory))[guid]
        assert (origin, item_class, RELOAD_ROUNDS.search(row)[1]) == (
            "equipment", "/Game/Classes/Equipment/Eqp_LockPick_Hev.Eqp_LockPick_Hev_C", "1"), row
        runtime.write_json(shared / "b-stock-lockpick-settled.json", {**identity, "actor": actor, "guid": guid})
        local = await message(shared / "a-stock-lockpick-proof.json", matches, timeout=17)
        assert _lockpick_actor_path(local["actor"]) == _lockpick_actor_path(actor), local
        roll = host.party[native_loot.STATE_KEY][local["actor"]]
        assert (local["guid"], local["roll"]) == (guid, roll["id"]), local
        assert_checkpoint_unchanged(engine, checkpoint, revision, before)
        runtime.write_json(shared / "b-stock-lockpick-proof.json", {
            **local, "checkpoint_unchanged": True, "competing_unlock_settled_once": True,
        })
    finally:
        if attempted:
            await _restore_lockpick_fixture(fixture, pawn)


async def _crossroads_frame_action(fixture, action, mode=""):
    async with asyncio.timeout(8):
        while (result := await fixture.action(action, mode)) == b"zone_fixture_pause_lease_unavailable":
            await asyncio.sleep(.075)
        return result


async def sample_crossroads_transport(shared, fixture, worker, identity, side):
    await _sample_crossroads_transport_window(shared, fixture, worker, identity, side)
    await _sample_crossroads_transport_window(shared, fixture, worker, identity, side, mode="walk")
    if CROSSROADS_BLUEPRINT_TIMING_TRIAL:
        modes = ("blueprint", "blueprint-unfiltered", "blueprint-unfiltered", "blueprint")
        for index, mode in enumerate(modes, 1):
            await _sample_crossroads_transport_window(shared, fixture, worker, identity, side,
                                                     mode=mode, trial_index=index)
    if CROSSROADS_NATURAL_COLLECTION_TRIAL:
        await _crossroads_collection_control(shared, fixture, identity, side)


async def _crossroads_collection_control(shared, fixture, identity, side):
    peer = "b" if side == "a" else "a"
    scope = {key: identity[key] for key in ("pid", "session", "visit", "map")}

    def matched(row):
        return row.get("verified") is True and all(row.get(key) == value for key, value in scope.items())

    # Both seats must finish all timed windows before either requests collection.
    windows = ("transport", "walk", "blueprint-4") if CROSSROADS_BLUEPRINT_TIMING_TRIAL else ("transport", "walk")
    for window in windows:
        await message(shared / f"{peer}-stock-crossroads-{window}-proof.json", matched, timeout=8, limit=128_000)
    requested_ns = time.monotonic_ns()
    queued = await _crossroads_frame_action(fixture, 152, "gc-control-arm")
    assert queued == b"stock-crossroads-gc-control-queued", queued
    async with asyncio.timeout(8):
        while True:
            receipt = await _crossroads_frame_action(fixture, 152, "gc-control-read")
            if receipt != b"stock-crossroads-gc-control-waiting":
                break
            await asyncio.sleep(.075)
    assert receipt == b"stock-crossroads-gc-control-collected", receipt
    runtime.write_json(shared / f"{side}-stock-crossroads-gc-control.json",
                       {**scope, "native_pid": os.getpid(), "verified": True,
                        "outside_timed_window": True, "same_stock_save_witness": True, "requested_ns": requested_ns})
    await message(shared / f"{peer}-stock-crossroads-gc-control.json", matched, timeout=8)


def _crossroads_collection_timing(values, intervals, first_begin, last_end, longest_sequence):
    assert values[0] == "stock-gc", values
    observed, live, stale, sequence, begin, engine_begin, engine_end, end = map(int, values[1:])
    assert 0 <= observed <= intervals and 0 <= live <= last_end and 0 <= stale <= last_end, values
    assert not stale or live <= stale, values
    result = {"observed_frames": observed, "last_live_us": live or None, "first_stale_us": stale or None}
    if sequence:
        assert 1 <= sequence <= intervals and observed and stale, values
        assert first_begin <= begin <= engine_begin <= engine_end <= end <= last_end, values
        assert begin <= live <= stale <= end, values
        if stale <= engine_begin:
            phase = "before_engine_tick"
        elif live >= engine_end:
            phase = "between_engine_ticks"
        elif engine_begin <= live and stale <= engine_end:
            phase = "engine_tick"
        else:
            phase = "across_phase_boundary"
        result.update(state="frame_qualified", phase=phase, frame_sequence=sequence,
                      frame_begin_us=begin, engine_begin_us=engine_begin, engine_end_us=engine_end,
                      frame_end_us=end, longest_frame=sequence == longest_sequence)
    else:
        assert not any((begin, engine_begin, engine_end, end)), values
        if not stale:
            assert observed == intervals and live == last_end, values
            result["state"] = "alive_through_last_frame"
        elif not live:
            assert stale <= first_begin and observed == 0, values
            result["state"] = "stale_before_first_complete_frame"
        else:
            result["state"] = "qualification_gap"
    return result


def _crossroads_blueprint_timing(values, intervals, frame_sequence, max_engine, frame_engine):
    assert values[0] == "script-dispatch", values
    complete, unpaired, calls, ticks, pre_total, body_total, post_total = map(int, values[1:8])
    assert 0 < complete <= intervals and unpaired >= 0 and complete + unpaired == intervals, values
    assert calls > 0 and ticks > 0 and min(pre_total, body_total, post_total) >= 0, values

    def peak(columns):
        sequence, engine_us, count, prevented, pre, body, post = map(int, columns)
        if sequence == 0:
            assert unpaired and not any((engine_us, count, prevented, pre, body, post)), columns
            return None
        assert 1 <= sequence <= intervals and 0 <= prevented <= count <= calls, columns
        assert 0 <= engine_us <= max_engine and min(pre, body, post) >= 0, columns
        assert pre + body + post <= (engine_us + 1) * 1000, columns
        return {"sequence": sequence, "engine_us": engine_us, "calls": count, "prevented_calls": prevented,
                "pre_callbacks_ns": pre, "dispatch_body_ns": body, "post_callbacks_ns": post}

    longest_frame, longest_engine = peak(values[8:15]), peak(values[15:])
    assert longest_frame is None or (longest_frame["sequence"], longest_frame["engine_us"]) == (
        frame_sequence, frame_engine), values
    assert longest_engine is None or longest_engine["engine_us"] == max_engine, values
    return {"complete_frames": complete, "unpaired_frames": unpaired, "calls": calls, "interaction_ticks": ticks,
            "pre_callbacks_ns": pre_total, "dispatch_body_ns": body_total, "post_callbacks_ns": post_total,
            "longest_frame": longest_frame, "longest_engine_frame": longest_engine}


@contextmanager
def _measure_crossroads_packet_mix(transport):
    # Attach the existing Steam report's aggregate observer to the exact Direct IP seat for this window.
    if isinstance(transport, link.ClientLink):
        protocol = transport._protocol
    else:
        active = [peer for guest_id, peer in transport._protocols.items()
                  if transport.connected(guest_id) and peer.game_access]
        protocol = active[0] if len(active) == 1 else None
    assert protocol is not None and protocol.authorized and protocol.game_access and not protocol.terminated
    assert protocol._packet_mix_trace is None and protocol._quic._quic_logger is None
    capture = link._PacketMixLogger()
    trace = capture.start_trace(is_client=isinstance(transport, link.ClientLink), odcid=b"")
    with patch.object(protocol._quic, "_quic_logger", trace), patch.object(protocol, "_packet_mix_trace", trace):
        yield capture.counts.copy


def _verified_steam_frame_timing(sample, seconds):
    assert sample and sample["frames"] > 0 and sample["missed_frames"] >= 0, sample
    longest = sample.get("longest", {})
    assert {"interval_us", "dispatch_us", "engine_bracket_us", "title_hook_us"} <= longest.keys(), sample
    interval = longest["interval_us"]
    phases = (longest["dispatch_us"], longest["engine_bracket_us"], longest["title_hook_us"])
    assert min(phases) >= 0 and phases[1] > 0 and 0 < sum(phases) <= interval, sample
    assert interval <= sample["total_us"] <= round(seconds * 1e6) + interval, sample
    assert 0 <= sample["over_50_ms"] <= sample["over_33_ms"] <= sample["frames"], sample
    if counts := sample.get("interval_counts"):
        assert len(counts) == len(FRAME_INTERVAL_UPPER_US) + 1 and sum(counts) == sample["frames"], sample
    return {**sample, "pid": os.getpid()}


async def _sample_crossroads_transport_window(shared, fixture, worker, identity, side, *, mode="", trial_index=0):
    from collections import deque
    from contextlib import ExitStack

    from tools.silverfish import control as control_module

    walk, blueprint = mode == "walk", mode.startswith("blueprint")
    natural_collection = CROSSROADS_NATURAL_COLLECTION_TRIAL and not blueprint
    guest = side == "a"
    transport = worker.transport if guest else worker.relay
    assert isinstance(transport, link.ClientLink if guest else link.HostLink)

    def current_visit():
        if (worker.transport if guest else worker.relay) is not transport:
            return False
        frame = worker.last_game
        session = worker.host_session if guest else worker.control.generation
        admitted = transport.connected and transport.game_access if guest else frame.get("remote_clients") == 1
        return (admitted and (frame.get("state"), frame.get("map")) == ("connected" if guest else "hosting", CROSSROADS)
                and (session, worker.zone_epoch) == (identity["session"], identity["visit"]))

    scope = {key: identity[key] for key in ("pid", "session", "visit", "map")}
    counters = (
        "quic_payload_bytes_sent", "quic_payload_bytes_received", "quic_datagrams_sent", "quic_datagrams_received",
        "quic_timer_callbacks", "quic_timer_late_over_20ms", "quic_timer_late_over_100ms",
        "game_packets_queued", "game_packets_compressed", "game_payload_bytes_queued", "game_wire_payload_bytes_queued",
        "game_compact_packets_queued", "game_compact_packets_received",
        "game_payload_bytes_delivered", "snapshot_plaintext_bytes", "snapshot_encoded_bytes", "snapshot_received_bytes",
        "snapshot_requests_issued", "snapshot_requests_received", "snapshot_replies_queued", "snapshot_client_timeouts",
        "snapshot_priority_passes",
        "snapshot_responses_encoded", "snapshot_delta_responses", "snapshot_unchanged_responses",
        "snapshot_responses_decoded",
        "keepalive_probes_queued", "keepalive_probes_acked", "keepalive_ticks_congested",
        "keepalive_rtt_total_us", "keepalive_rtt_over_100ms",
        "relay_queue_evicted_frames", "relay_queue_expired_frames",
    )

    async def collect(*, memory_trial=False):
        loop = asyncio.get_running_loop()
        interval = link.STATE_INTERVAL
        callback_lateness_us = []
        slow_spans = deque(maxlen=48)
        publications = {"written": 0, "bypassed": 0}
        status_path = worker.control.run / "status.json"
        control_write = control_module.write_json

        def call_measured(name, operation, *args, expected_wait=0., **kwargs):
            start, cpu = time.monotonic_ns(), time.thread_time_ns()
            try:
                return operation(*args, **kwargs)
            finally:
                elapsed_us = (time.monotonic_ns() - start) // 1000
                expected_us = round(expected_wait * 1e6)
                if elapsed_us - expected_us >= 10_000:
                    slow_spans.append({"operation": name, "start_ns": start, "wall_us": elapsed_us,
                                       "cpu_us": (time.thread_time_ns() - cpu) // 1000,
                                       "expected_wait_us": expected_us})

        def status_write(path, value):
            if path != status_path:
                return control_write(path, value)
            if (memory_trial and not guest and value.get("active") is True
                    and (value.get("generation"), value.get("zone_epoch"), value.get("role"), value.get("state"))
                    == (scope["session"], scope["visit"], "host", "hosting")
                    and value.get("game", {}).get("map") == CROSSROADS):
                publications["bypassed"] += 1
                return
            publications["written"] += 1
            return call_measured("control.write_json(status.json)", control_write, path, value)

        def sample_callback(deadline):
            nonlocal callback
            late = max(0., loop.time() - deadline)
            callback_lateness_us.append(round(late * 1e6))
            next_tick = deadline + interval * (1 + int(late / interval))
            callback = loop.call_at(next_tick, sample_callback, next_tick)

        with ExitStack() as probes:
            if CROSSROADS_STATUS_MEMORY_TRIAL:
                probes.enter_context(patch.object(control_module, "write_json", status_write))
                if not guest:
                    publish = worker.publish_host_status

                    def publish_status(*args, **kwargs):
                        return call_measured("Host.publish_host_status", publish, *args, **kwargs)

                    probes.enter_context(patch.object(worker, "publish_host_status", publish_status))
                selector = getattr(loop, "_selector", None)
                if selector is not None:
                    wait = selector.select

                    def select(timeout=None):
                        if timeout is None:
                            return wait(timeout)
                        return call_measured("event_loop.select", wait, timeout, expected_wait=timeout)

                    probes.enter_context(patch.object(selector, "select", select))
            if memory_trial:
                ready = shared / "a-stock-crossroads-status-memory-ready.json"
                clock = shared / "b-stock-crossroads-status-memory-clock.json"
                if guest:
                    runtime.write_json(ready, scope)
                    offered = await message(clock, lambda row: all(row.get(key) == value for key, value in scope.items())
                                            and type(row.get("start_ns")) is int, timeout=8)
                    start_ns = offered["start_ns"]
                else:
                    await message(ready, lambda row: row == scope, timeout=8)
                    start_ns = time.monotonic_ns() + 350_000_000
                    runtime.write_json(clock, {**scope, "start_ns": start_ns})
                delay = (start_ns - time.monotonic_ns()) / 1e9
                assert -1.0 <= delay <= .5, "The second timing window lost its paired start"
                await asyncio.sleep(max(0., delay))
            assert current_visit(), "The Crossroads visit changed before the shared sample"
            counts_before = publications.copy()
            slow_spans.clear()
            with ExitStack() as window:
                heartbeat_frame = window.enter_context(link.measure_heartbeat_timing(transport))
                packet_mix = window.enter_context(_measure_crossroads_packet_mix(transport)) if not blueprint else None
                # Older private packages have no frame timing export.
                frame_capture = getattr(local_bridge, "SteamFrameTiming", None)
                frames = None
                if frame_capture is not None and not blueprint and not memory_trial:
                    frames = frame_capture.start(_current_startup(()).image)
                if frames is not None:
                    window.callback(frames.close)
                first = transport.statistics()
                started = time.monotonic_ns()
                first_tick = loop.time() + interval
                callback = loop.call_at(first_tick, sample_callback, first_tick)
                try:
                    await asyncio.sleep(6)
                finally:
                    callback.cancel()
                last = transport.statistics()
                finished = time.monotonic_ns()
                heartbeat_timing = heartbeat_frame()
                classified = packet_mix() if packet_mix else None
                steam_frames = frames.take() if frames is not None else None
        assert current_visit(), "The Crossroads visit changed during the transport sample"
        assert first["schema_version"] == last["schema_version"] == 1, (first, last)
        delta = {key: last[key] - first[key] for key in counters}
        assert all(value >= 0 for value in delta.values()), delta
        assert min(delta["quic_datagrams_sent"], delta["quic_datagrams_received"]) > 0, delta
        seconds = (finished - started) / 1e9
        result = {
            **identity, "verified": memory_trial, "transport_verified": True,
            "load": "guest walking" if walk else "settled idle", "connection": "private QUIC pair",
            "sample_seconds": round(seconds, 3), "counters": delta, "network_target_hz": round(1 / interval, 2),
            "quic_send_bps": round(8 * delta["quic_payload_bytes_sent"] / seconds),
            "quic_receive_bps": round(8 * delta["quic_payload_bytes_received"] / seconds),
            "window_start_ns": started, "window_end_ns": finished, "heartbeat_timing": heartbeat_timing,
            "event_loop": type(loop).__name__, "worker_callback_lateness_us": callback_lateness_us,
        }
        if frames is not None:
            result["steam_frame_timing"] = _verified_steam_frame_timing(steam_frames, seconds)
        if classified is not None:
            for direction in ("sent", "received"):
                # A datagram frame is already included in its QUIC packet's bytes.
                classified_bytes = sum(value for key, value in classified.items()
                                       if key.startswith(f"{direction}_") and key.endswith("_bytes")
                                       and not key.endswith("_frame_bytes"))
                assert 0 < classified_bytes <= delta[f"quic_payload_bytes_{direction}"], (direction, classified, delta)
                assert classified.get(f"{direction}_datagram_packets", 0) + classified.get(
                    f"{direction}_mixed_packets", 0) > 0, classified
            result["quic_packet_mix"] = classified
        if CROSSROADS_STATUS_MEMORY_TRIAL:
            result.update(status_publications={key: count - counts_before[key] for key, count in publications.items()},
                          slow_worker_spans=list(slow_spans), status_memory_trial=memory_trial)
        if guest:
            echoes = delta["keepalive_probes_acked"]
            result["keepalive_queued_hz"] = round(delta["keepalive_probes_queued"] / seconds, 2)
            result["keepalive_acknowledged_hz"] = round(echoes / seconds, 2)
            result["mean_keepalive_rtt_us"] = round(delta["keepalive_rtt_total_us"] / echoes) if echoes else None
            result["last_keepalive_rtt_us"] = last["keepalive_rtt_us"] if echoes else None
        return result

    # Let the post-travel traffic settle and arm the existing rendered frame sample.
    await asyncio.sleep(1)
    assert current_visit(), "The exact Crossroads visit is unavailable"
    sample_mode = ("walk-gc" if walk else "gc") if natural_collection else mode
    armed = await _crossroads_frame_action(fixture, 152, sample_mode)
    assert armed == b"stock-crossroads-frame-sample-started", armed
    proof = f"{mode}-{trial_index}" if blueprint else mode or "transport"
    phase = proof if mode else "frame"
    frame_error = None
    try:
        peer = "b" if guest else "a"
        runtime.write_json(shared / f"{side}-stock-crossroads-{phase}-armed.json", scope)
        await message(shared / f"{peer}-stock-crossroads-{phase}-armed.json",
                      lambda row: row == scope, timeout=4.5)
        result = await collect()
    finally:
        try:
            interval_frame = await _crossroads_frame_action(fixture, 153)
        except (AssertionError, RuntimeError, TimeoutError, OSError) as error:
            frame_error = error
    try:
        if frame_error is not None:
            raise frame_error
        tag, *values = interval_frame.decode("ascii").split("\t")
        count = (33 if walk else 53 if blueprint else 31) + (9 if natural_collection else 0)
        assert tag == "stock-crossroads-frame-sample" and len(values) == count, interval_frame
        (intervals, p50, p99, longest, max_pre, max_engine, viewport_frames, engine, between, resident, dispatch,
         crate_roll, crate_receipt) = map(int, values[:13])
        assert intervals > 0 and 0 < p50 <= p99 <= longest, interval_frame
        assert min(max_pre, max_engine, viewport_frames, engine, between, resident, dispatch,
                   crate_roll, crate_receipt) >= 0, interval_frame
        assert engine <= max_engine and engine + between <= longest, interval_frame
        result["engine_tick"] = {
            "intervals": intervals, "p50_us": p50, "p99_us": p99, "max_us": longest,
            "max_pre_us": max_pre, "max_engine_us": max_engine, "viewport_frames": viewport_frames,
            "longest_frame_engine_us": engine, "longest_frame_between_us": between,
            "max_resident_us": resident, "max_dispatch_us": dispatch,
            "max_crate_roll_us": crate_roll, "max_crate_receipt_us": crate_receipt,
        }
        (pid, game_thread_tid, first_begin, last_end, sequence, longest_begin, longest_end, viewport_calls,
         viewport_us, cycles, pre_cycles, engine_cycles, between_cycles, viewport_cycles,
         title_engine_us, title_between_us, title_engine_cycles, title_between_cycles) = map(int, values[13:31])
        assert pid == os.getpid() and game_thread_tid > 0 and 1 <= sequence <= intervals, interval_frame
        assert 0 < first_begin <= longest_begin < longest_end <= last_end, interval_frame
        assert longest_end - longest_begin == longest and viewport_calls >= -1, interval_frame
        assert min(viewport_us, cycles, pre_cycles, engine_cycles, between_cycles, viewport_cycles) >= 0, interval_frame
        assert 0 <= title_engine_us <= engine and 0 <= title_between_us <= between, interval_frame
        assert 0 <= title_engine_cycles <= engine_cycles and 0 <= title_between_cycles <= between_cycles, interval_frame
        result["engine_tick"]["longest_frame"] = {
            "native_pid": pid, "game_thread_tid": game_thread_tid, "sequence": sequence,
            "window_first_frame_begin_us": first_begin, "window_last_frame_end_us": last_end,
            "frame_begin_us": longest_begin, "frame_end_us": longest_end,
            "engine_begin_us": longest_end - between - engine,
            "engine_end_us": longest_end - between,
            "game_thread_cycles": cycles, "pre_cycles": pre_cycles, "engine_cycles": engine_cycles,
            "between_cycles": between_cycles, "viewport_calls": viewport_calls,
            "viewport_us": viewport_us, "viewport_cycles": viewport_cycles,
            "title_engine_us": title_engine_us, "title_between_us": title_between_us,
            "title_engine_cycles": title_engine_cycles, "title_between_cycles": title_between_cycles,
        }
        if walk:
            result["max_walk_cm"] = distance = float(values[-2])
            result["walk_input_ticks"] = input_ticks = int(values[-1])
            moved = 50 <= distance <= 450 and input_ticks >= 10 if guest else distance == input_ticks == 0
            assert moved, interval_frame
        if natural_collection:
            result["engine_tick"]["natural_collection"] = _crossroads_collection_timing(
                values[31:40], intervals, first_begin, last_end, sequence)
        if blueprint:
            result["engine_tick"]["script_dispatch"] = _crossroads_blueprint_timing(
                values[31:], intervals, sequence, max_engine, engine)
            result["engine_tick"]["script_dispatch"]["unfiltered_interaction_tick"] = mode == "blueprint-unfiltered"
        result["verified"] = True
    except (AssertionError, RuntimeError, ValueError, TimeoutError, OSError) as error:
        result["frame_error"] = repr(error)
        frame_error = error
    finally:
        runtime.write_json(shared / f"{side}-stock-crossroads-{proof}-proof.json", result)
    if CROSSROADS_STATUS_MEMORY_TRIAL and not mode:
        comparison = await collect(memory_trial=True)
        runtime.write_json(shared / f"{side}-stock-crossroads-status-memory-proof.json", comparison)
    if frame_error is not None:
        raise frame_error


async def prove_stock_authored_containers(shared, fixture, worker, profile, identity, side, *, host_guest_pawn=None):
    from ._native_stock_crate_live_fixture import prove_stock_container
    from ._native_stock_door_live_fixture import run_optional

    for leaf, opener, name in (("LootLocker_Small_BP_C_2", "a", "unlocked-locker"),
                               ("Loot_Dumpster_BP_C_1", "b", "dumpster"),
                               ("LootLocker_Small_BP_C_3", "b", "host-unlocked-locker"),
                               ("Loot_Dumpster_BP_C_3", "a", "guest-dumpster")):
        await run_optional(shared, identity, side, prove_stock_container(
            shared, fixture, worker, profile, identity, side, leaf, opener, host_guest_pawn=host_guest_pawn),
            name=name, timeout=56)


async def prove_stock_jammer_projection(shared, fixture, worker, identity, side, *, engine=None, host_pawn=None):
    key = native_flood_jammer.RESIDENT_STATE
    exact = lambda row: quick_slot_match(identity, row)
    host_proof = shared / "b-stock-jammer-proof.json"
    guest_proof = shared / "a-stock-jammer-proof.json"
    guest_placed = shared / "a-stock-jammer-placed.json"
    if side == "b":
        def observed_state():
            current = worker.last_game
            pose = current.get(key)
            if (current.get("state"), current.get("map"), worker.zone_epoch) == (
                    "hosting", CROSSROADS, identity["visit"]) and native_flood_jammer.valid_resident_state(pose):
                return pose
            return None

        quest = native_flood_jammer.CROSSROADS_JAMMER.quest

        def journal_row():
            frame = worker.stock_quest_journal.frame(CROSSROADS, identity["visit"])
            return frame["rows"].get(quest) if frame else None

        board_path = shared / "b-stock-board-completed.json"
        turned_in_before = board_path.is_file() and runtime.read_json(board_path).get("quest") == quest
        completed_steps = (native_board_contract.COMPLETE,) if turned_in_before else (2, -7)
        if turned_in_before:
            await wait_for(lambda: (prior := journal_row()) and prior[0] == native_board_contract.COMPLETE,
                           "the already redeemed jammer in the host's journal", timeout=8)

        pose = await wait_for(observed_state, "the host's exact stock Crossroads jammer", timeout=10)
        assert pose.startswith("pose,1,") and await fixture.action(211, "view") == b"stock-jammer-intact", pose
        runtime.write_json(host_proof, {**identity, "state": pose})
        observed = await message(guest_placed, exact, timeout=12)
        assert observed["state"] == pose, observed
        await wait_for(lambda: observed_state() == "hidden", "the host's destroyed jammer state", timeout=25)
        (visit, _, _), receipts = worker.resident_combat.completed.get(identity["character"], ((None, None, None), {}))
        assert visit is not None and visit.epoch == identity["visit"]
        contacts = [result[native_resident_combat.ContactInput.result_key] for _, result in receipts.values()
                    if native_resident_combat.ContactInput.result_key in result]
        target = native_flood_jammer.CROSSROADS_JAMMER.jammer.split(" ", 1)[1]
        defeated = next((row for row in contacts if row["effect"] == "defeated" and f"|{target}|" in row["contact"]), None)
        assert defeated, contacts
        firing = int(defeated["contact"].split("|", 1)[0])
        shot = receipts[firing][1][native_resident_combat.ShotInput.result_key]
        guid, _, magazine = shot["shot"].split("|")
        rounds = int(magazine)
        ready = await quick_slot_canonical(engine, worker, identity["character"], host_pawn, guid, CROSSROADS, rounds)
        fired = {"contact": defeated, "rounds": rounds, "payload_sha256": ready}
        runtime.write_json(host_proof, {**identity, "state": pose, **fired})

        step, final = await wait_for(lambda: (row := journal_row()) and row[0] in completed_steps and row,
                                     "the expected stock jammer journal step after the shot", timeout=6)
        journal = f"{quest}|{step}|{final}"
        runtime.write_json(shared / "b-stock-jammer-journal.json", {**identity, "row": journal})
        result = await message(shared / "a-stock-jammer-destroyed.json", exact, timeout=14)
        assert result["verified"] and result["state"] == "hidden" and result["journal"] == journal, result
        runtime.write_json(host_proof, {
            **identity, "state": pose, "destroyed_state": "hidden", **fired, "journal": journal, "verified": True,
        })
    else:
        reported = await message(host_proof, exact, timeout=12)
        pose = reported["state"]
        visit = identity["session"], identity["visit"], CROSSROADS, identity["pawn"]

        def projected(state):
            instance = worker.last_game.get(native_flood_jammer.RESIDENT_INSTANCE)
            return instance and worker.jammer_playback.applied == (visit, identity["scope"], (f"{instance};{state}",))

        def destroyed():
            host = worker.gameplay.get(key, {})
            return projected("hidden") or (
                (host.get("map"), host.get("epoch"), host.get("state")) == (CROSSROADS, identity["visit"], "hidden")
                and not worker.last_game.get(native_flood_jammer.RESIDENT_INSTANCE))

        await wait_for(lambda: projected(pose),
                       "the guest's verified native jammer placement", timeout=10)
        assert await fixture.action(211, "view") == b"stock-jammer-intact"
        runtime.write_json(guest_placed, {**identity, "state": pose})
        guid = quick_slot_proof(shared)["host"]["guid"]
        slot = quick_slot_row(await fixture.action(17, guid), guid, selected=None)
        if slot["selected"] != 1:
            assert await fixture.action(16, guid) == b"stock_sidearm_started"
            await observe_guest_sidearm(fixture, worker, identity, guid)
        shots = []
        for _ in range(8):
            if destroyed():
                break
            result = await fixture.action(211, f"fire|{guid}")
            if not result.startswith(b"stock-jammer-shot\t"):
                if shots and result in {b"stock-jammer-exact-placement-unavailable",
                                        b"native_resident_shot_fixture_target_unavailable"}:
                    # A fatal local shot can retire the target before the host projects destruction.
                    break
                raise AssertionError((result, shots))
            _, sequence, before, after = result.decode("ascii").split("\t")
            assert int(before) == int(after) + 1, result
            shots.append(int(sequence))
            if not int(after):
                break
            await asyncio.sleep(.65)
        assert shots, "The guest did not fire a stock shot"
        try:
            await wait_for(destroyed, "the host's destroyed state and the guest's hidden or retired jammer", timeout=12)
        except AssertionError as error:
            error.add_note(f"Jammer after shots {shots}: {await fixture.action(211, 'view')!r}; "
                           f"host frame {worker.gameplay.get(key)!r}; retry {worker.jammer_playback.retry!r}")
            raise
        state = await fixture.action(211, "view")
        assert state in {b"stock-jammer-hidden", b"stock-jammer-absent"}, state
        journal = await message(shared / "b-stock-jammer-journal.json", exact, timeout=8)
        stock_journal = await verify_guest_quest_row(worker, native_flood_jammer.CROSSROADS_JAMMER.quest, journal["row"])
        runtime.write_json(shared / "a-stock-jammer-destroyed.json", {
            **identity, "state": "hidden", "stock_readback": state.decode("ascii"), "journal": stock_journal, "verified": True,
        })
        runtime.write_json(guest_proof, {
            **identity, "state": pose, "destroyed_state": "hidden", "stock_readback": state.decode("ascii"),
            "journal": stock_journal, "shots": shots, "verified": True,
        })


async def prove_stock_guest_clock(shared, worker, identity, side):
    path = shared / "a-stock-guest-clock-proof.json"
    if side == "b":
        peer = await message(path, lambda row: quick_slot_match(identity, row), timeout=16)
        assert peer["verified"] and peer["projection"]["epoch"] == identity["visit"], peer
        runtime.write_json(shared / "b-stock-guest-clock-proof.json", {**identity, "verified": True})
        return
    visit = identity["session"], identity["visit"], CROSSROADS, identity["pawn"]
    assert worker.stock_interaction_scope() == visit

    def active_clock():
        report = worker.last_game.get(native_guest_clock.KEY, {})
        if (report.get("epoch"), report.get("map"), report.get("pawn")) == visit[1:]:
            return report
        return None

    async with asyncio.timeout(14):
        while True:
            report = await wait_for(active_clock, "the native host time projected into the guest clock")
            try:
                verified = await worker.bridge.command(native_guest_clock.FIXTURE,
                    visit[1], str(report["sequence"]), visit[2], str(report["milliseconds"]),
                    timeout=.5, skip_if_busy=True, update_status=False)
            except (LocalCommandNotSubmitted, RuntimeError, TimeoutError):
                assert worker.stock_interaction_scope() == visit
                await asyncio.sleep(.1)
                continue
            break
    widget = verified["native_guest_clock_widget"]
    clock = verified[native_guest_clock.KEY]
    assert widget["text"] and clock["calls"] > 0 and clock["state"] == "projected", verified
    assert worker.stock_interaction_scope() == visit
    runtime.write_json(path, {**identity, "projection": clock, "widget": widget, "verified": True})


async def dismount_stock_ladder(fixture, actor):
    async with asyncio.timeout(4):
        while (reply := await fixture.action(128, actor)) in (
                b"zone_fixture_pause_lease_unavailable", b"stock_ladder_fixture_waiting_for_snap"):
            await asyncio.sleep(.1)
    assert reply == b"stock-ladder-dismount-dispatched", reply
    await observe_stock_ladder(fixture, actor, "released")


async def prove_guest_stock_ladder(shared, fixture, client, identity):
    from ._native_stock_guest_prop_proof_fixture import await_stock_guest_prop_approach

    before = fingerprint(client.bridge.process.profile)
    match = lambda row: quick_slot_match(identity, row)
    for lane in range(4):
        stage = await message(shared / f"b-stock-ladder-stage-{lane}.json", match, timeout=10)
        actor = stage["actor"]
        where = await await_stock_guest_prop_approach(client, stage["position"], identity=identity, tolerance=35,
                                                     label="the guest's stock ladder approach")
        async with asyncio.timeout(4):
            while (pressed := await fixture.action(126, actor)) == b"zone_fixture_pause_lease_unavailable":
                await asyncio.sleep(.1)
        if pressed not in (b"door_fixture_guest_not_at_knob", b"door_fixture_stock_focus_missed_exact_knob"):
            assert pressed == b"stock-ladder-interact", pressed
        runtime.write_json(shared / f"a-stock-ladder-press-{lane}.json", {
            **identity, "pressed": pressed == b"stock-ladder-interact", "stock_result": pressed.decode("ascii"),
            "guest_position": where,
        })
        if pressed == b"stock-ladder-interact":
            break
    else:
        raise AssertionError("Could not aim stock Interact at a reachable Crossroads ladder")
    try:
        await observe_stock_ladder(fixture, actor, "mounted")
        await message(shared / "b-stock-ladder-guest-mounted.json", match, timeout=10)
        await dismount_stock_ladder(fixture, actor)
    except BaseException as error:
        try:
            if await fixture.action(127, actor) == b"stock-ladder-mounted":
                await dismount_stock_ladder(fixture, actor)
        except (AssertionError, RuntimeError, TimeoutError, OSError) as cleanup:
            error.add_note(f"Guest ladder cleanup failed with {cleanup!r}")
        raise
    runtime.write_json(shared / "a-stock-ladder-dismounted.json", {**identity, "actor": actor})
    restored = await message(shared / "b-stock-ladder-restored.json", match, timeout=12)
    await await_stock_guest_prop_approach(client, restored["position"], identity=identity, tolerance=35,
                                         label="the guest's restored stock ladder position")
    assert fingerprint(client.bridge.process.profile) == before
    runtime.write_json(shared / "a-stock-ladder-proof.json", {**identity, "verified": True, "actor": actor,
                      "stock_interact": True, "stock_dismount": True, "guest_files_unchanged": True})


async def prove_host_stock_ladder(shared, fixture, engine, identity, pawn, checkpoint):
    before = fingerprint(engine.profile, engine.session_directory)
    revision = checkpoint(engine)["revision"]
    match = lambda row: quick_slot_match(identity, row)
    staged = False
    try:
        for lane in range(4):
            stage = (await fixture.action(125, pawn)).decode("utf-8")
            tag, actor, *position = stage.split("\t")
            assert tag == "stock-ladder-staged" and len(position) == 3, stage
            staged = True
            runtime.write_json(shared / f"b-stock-ladder-stage-{lane}.json", {
                **identity, "actor": actor, "position": list(map(float, position)),
            })
            response = await message(shared / f"a-stock-ladder-press-{lane}.json", match, timeout=12)
            if response["pressed"] is True:
                break
        else:
            raise AssertionError("The guest could not aim the stock Crossroads ladder")
        await observe_stock_ladder(fixture, actor, "mounted")
        runtime.write_json(shared / "b-stock-ladder-guest-mounted.json", {**identity, "actor": actor})
        dismounted = await message(shared / "a-stock-ladder-dismounted.json", match, timeout=14)
        assert dismounted["actor"] == actor, dismounted
        await observe_stock_ladder(fixture, actor, "released")
    finally:
        if staged:
            async with asyncio.timeout(8):
                while (restored := await fixture.action(129, pawn)) in (
                        b"stock_ladder_fixture_guest_still_mounted", b"zone_fixture_pause_lease_unavailable"):
                    await asyncio.sleep(.1)
            tag, *position = restored.decode("ascii").split("\t")
            assert tag == "stock-ladder-restored" and len(position) == 3, restored
            runtime.write_json(shared / "b-stock-ladder-restored.json", {**identity, "position": list(map(float, position))})
    guest = await message(shared / "a-stock-ladder-proof.json", match, timeout=12)
    assert guest["verified"] and guest["actor"] == actor, guest
    assert_checkpoint_unchanged(engine, checkpoint, revision, before)
    runtime.write_json(shared / "b-stock-ladder-proof.json", {**guest, "checkpoint_unchanged": True})


async def observe_guest_sidearm(fixture, client, identity, guid, *, after=0):
    def observed():
        report = client.last_game.get("native_guest_equipment_selection", {})
        if (report.get("map"), report.get("pawn"), report.get("guid")) == (
                identity["map"], identity["pawn"], guid) and report["sequence"] > after:
            return report
        return None

    stock = await wait_for(observed, "the stock guest sidearm selection", timeout=8)
    readback = quick_slot_row(await fixture.action(17, guid), guid)
    return {**readback, "pawn": stock["pawn"], "selection_sequence": stock["sequence"]}


async def prove_guest_inventory(shared, fixture, client, identity, guid):
    prior = {row.get("operation_id") for row in worker_events(client.control)
             if row.get("event") == "native_inventory_layout_relayed"}
    assert await fixture.action(18) == b"stock_inventory_tab_invoked"
    view = await wait_for(lambda: client.last_game.get("native_inventory_view", {}),
                          "the guest's stock inventory widget", timeout=8)
    assert (view["state"], view["map"], view["pawn"]) == ("stock", OBSERVATORY, identity["pawn"]), view
    screen = await fixture.action(20)
    assert screen.startswith(b"stock-inventory\topen\t"), screen

    for destination in ("backpack", "sidearm"):
        moved = await fixture.action(21, guid)
        assert moved == f"stock-inventory-move\t{destination}\t{guid}\t7".encode("ascii"), moved
        relay = await wait_for(lambda: next((row for row in worker_events(client.control)
                                             if row.get("event") == "native_inventory_layout_relayed"
                                             and row.get("operation_id") not in prior), None),
                               f"the stock inventory move to {destination}", timeout=9)
        prior.add(relay["operation_id"])
        runtime.write_json(shared / f"a-stock-inventory-{destination}.json",
                           {**identity, "movement": destination, "guid": guid, "operation": relay["operation_id"]})
        await message(shared / f"b-stock-inventory-{destination}.json",
                      lambda row: quick_slot_match(identity, row), timeout=10)

    assert await fixture.action(19) == b"stock_inventory_tab_invoked"
    closed = await fixture.action(20)
    assert closed == b"stock-inventory\tclosed\t0", closed
    runtime.write_json(shared / "a-stock-inventory-proof.json", {**identity, "verified": True, "guid": guid})


async def prove_host_inventory(shared, engine, host, identity, character, pawn, guid):
    for destination in ("backpack", "sidearm"):
        evidence = await message(shared / f"a-stock-inventory-{destination}.json",
                                 lambda row: quick_slot_match(identity, row), timeout=16)
        assert evidence["guid"] == guid and evidence["movement"] == destination, evidence
        _, _, operation, delta, _ = host.guest_inventory_layouts.completed[character]
        expected = f"1:{guid}:-" if destination == "backpack" else f"1:-:{guid}"
        assert (operation, delta) == (evidence["operation"], expected), (evidence, operation, delta)
        body = await engine.bridge.capture_guest_inventory(
            host.control.generation, host.zone_epoch, OBSERVATORY, character, pawn)
        store = "backpack" if destination == "backpack" else "equipment"
        row, = [parts for raw in body.splitlines()
                if (parts := raw.split(b"\t", 5))[0] == b"item" and parts[3] == guid.encode("ascii")]
        assert row[1] == store.encode("ascii") and row[4] == QUICK_SLOT_PISTOL, row
        if store == "equipment":
            assert row[2] == b"1", row
        assert b"Ammo_6_4B455DAC4579E0B5AA2B1794FFE3E788=7" in row[5], row
        runtime.write_json(shared / f"b-stock-inventory-{destination}.json", evidence)
    guest = await message(shared / "a-stock-inventory-proof.json", lambda row: quick_slot_match(identity, row), timeout=10)
    assert guest["verified"] and guest["guid"] == guid
    runtime.write_json(shared / "b-stock-inventory-proof.json", guest)


async def prove_guest_backpack_merge(shared, fixture, client, identity):
    match = lambda row: quick_slot_match(identity, row)
    saved = fingerprint(client.bridge.process.profile)
    seed = await message(shared / "b-stock-backpack-merge-seed.json", match, timeout=16)
    source, destination = seed["stacks"]
    for guid in (source, destination):
        assert await fixture.action(22, guid) == b"stock_reload_reserve_seeded"
    await reopen_stock_inventory(fixture, "manual backpack stack merge")
    try:
        moved = await fixture.action(21, f"{source}|{destination}")
        assert moved == f"stock-inventory-merge\t{destination}\t18".encode(), moved
        assert await fixture.action(133, source) == b"stock_reload_fixture_row_missing"
        item, row = await guest_reload_row(fixture, destination)
        assert item == NINE_MM_BALL.item_path
        digest = sha256(row.encode()).hexdigest()
        runtime.write_json(shared / "a-stock-backpack-merge-local.json", {**identity, "stack": destination, "hash": digest})
        settlement = await message(shared / "b-stock-backpack-merge-applied.json", match, timeout=14)
        from . import native_inventory_layout

        receipt = settlement["receipt"]
        target = f"{identity['session']}@{identity['visit']}@{receipt['sequence']}@{receipt['delta']}"
        replay = await client.gameplay_action(native_inventory_layout.ACTION, receipt["operation_id"], target)
        assert replay[native_inventory_layout.RESULT] == receipt, replay
        assert await guest_reload_row(fixture, destination) == (item, row)
        assert fingerprint(client.bridge.process.profile) == saved
    finally:
        assert await fixture.action(19) == b"stock_inventory_tab_invoked"
    runtime.write_json(shared / "a-stock-backpack-merge-replayed.json", {**identity, "hash": digest})


async def prove_host_backpack_merge(shared, fixture, engine, host, identity, character, pawn, checkpoint):
    from . import native_inventory_layout

    match = lambda row: quick_slot_match(identity, row)
    saved = fingerprint(engine.profile, engine.session_directory)
    revision = checkpoint(engine)["revision"]
    scope = host.control.generation, host.zone_epoch, OBSERVATORY, character, pawn
    source, destination = (uuid.uuid4().hex.upper() for _ in range(2))
    for guid in (source, destination):
        target = quick_slot_arguments(host, character, pawn, guid)
        assert await fixture.action(22, target) == b"stock_reload_reserve_seeded"
    before = stock_reload_rows(await engine.bridge.capture_guest_inventory(*scope))
    runtime.write_json(shared / "b-stock-backpack-merge-seed.json", {**identity, "stacks": [source, destination]})
    local = await message(shared / "a-stock-backpack-merge-local.json", match, timeout=16)

    def result():
        entry = host.guest_inventory_layouts.completed.get(character)
        return entry[4][native_inventory_layout.RESULT] if entry and entry[3].startswith(
            f"pack|{source},9,-1,-,-;{destination},9,") else None

    receipt = await wait_for(result, "the host's matching manual backpack merge receipt", timeout=10)
    after = stock_reload_rows(await engine.bridge.capture_guest_inventory(*scope))
    store, item, row = after[destination]
    assert (store, item) == ("backpack", NINE_MM_BALL.item_path)
    assert "Ammo_6_4B455DAC4579E0B5AA2B1794FFE3E788=18" in row
    assert local["stack"] == destination and sha256(row.encode()).hexdigest() == local["hash"]
    assert after.keys() == before.keys() - {source}
    assert all(value == before[key] for key, value in after.items() if key != destination)
    runtime.write_json(shared / "b-stock-backpack-merge-applied.json", {**identity, "receipt": receipt})
    replayed = await message(shared / "a-stock-backpack-merge-replayed.json", match, timeout=14)
    assert replayed["hash"] == local["hash"]
    assert stock_reload_rows(await engine.bridge.capture_guest_inventory(*scope)) == after
    assert fingerprint(engine.profile, engine.session_directory) == saved and checkpoint(engine)["revision"] == revision
    runtime.write_json(shared / "b-stock-backpack-merge-proof.json", {
        **identity, "verified": True, "source": source, "survivor": destination, "quantity": 18,
        "inventory_sha256": local["hash"], "checkpoint_unchanged": True, "replay_unchanged": True})


async def prepare_streamed_stash(fixture):
    deadline = time.monotonic() + 14
    while time.monotonic() < deadline:
        current = await fixture.action(173, "stream")
        if current == b"stock-stash-stream-waiting":
            await asyncio.sleep(.1)
            continue
        fields = current.decode("ascii").split("\t", 2)
        assert len(fields) == 3, current
        status, world_match, path = fields
        assert status == "stock-stash-stream-ready" and world_match in {"0", "1"}, current
        assert "Coop-Observatory-Stash-Room.Observitory_P:PersistentLevel.Stash_Large_BP_C_2" in path, path
        return {"path": path, "same_world_pointer": world_match == "1"}
    raise TimeoutError("the stock stash in the streamed Observatory room")


async def prove_guest_stash(shared, fixture, client, identity):
    match = lambda row: quick_slot_match(identity, row)
    staged = await message(shared / "b-stock-stash-staged.json", match, timeout=16)
    guid = staged["guid"]
    streamed = None
    if os.environ.get(STOCK_STREAMED_STASH_FLAG) == "1":
        streamed = await prepare_streamed_stash(fixture)
        runtime.write_json(shared / "a-streamed-stash-ready.json", {**identity, **streamed})
    initial = fingerprint(client.bridge.process.profile)
    assert await fixture.action(22, guid) == b"stock_reload_reserve_seeded"
    assert (await fixture.action(173, guid)).split(b"\t")[:3] == [b"stock-stash-state", b"1", b"0"]
    baseline = time.time()
    opened = None
    for lane in range(4):
        runtime.write_json(shared / f"a-stock-stash-approach-{lane}.json", identity)
        await message(shared / f"b-stock-stash-approach-{lane}.json", match, timeout=6)
        for _ in range(8):
            opened = await fixture.action(171)
            if opened == b"stock_interact_pressed":
                break
            await asyncio.sleep(.1)
        runtime.write_json(shared / f"a-stock-stash-press-{lane}.json",
                           {**identity, "opened": opened == b"stock_interact_pressed"})
        if opened == b"stock_interact_pressed":
            break
    assert opened == b"stock_interact_pressed", opened
    try:
        moved = await fixture.action(172, f"split|{guid}")
        fields = moved.decode("ascii").split("\t")
        assert len(fields) == 2 and fields[0] == "stock-stash-split" and re.fullmatch(r"[A-F0-9]{32}", fields[1]), moved
        portion = fields[1]
        item, local = await guest_reload_row(fixture, guid)
        assert item == NINE_MM_BALL.item_path and "Ammo_6_4B455DAC4579E0B5AA2B1794FFE3E788=3" in local
        stored = await fixture.action(173, portion)
        assert stored.split(b"\t")[:3] == [b"stock-stash-state", b"0", b"1"], stored
        event = await wait_for(lambda: next((row for row in worker_events(client.control, since=baseline)
                                             if row.get("event") == "native_inventory_layout_relayed"), None),
                               "the guest split-to-stash receipt", timeout=8)
        runtime.write_json(shared / "a-stock-stash-moved.json", {**identity, "guid": guid, "portion": portion,
            "backpack_sha256": sha256(local.encode()).hexdigest(), "sequence": event["sequence"],
            "operation": event["operation_id"], "streamed": streamed})
        acknowledged = await message(shared / "b-stock-stash-applied.json", match, timeout=9)
        from . import native_inventory_layout

        operation = event["operation_id"]
        target = f"{identity['session']}@{identity['visit']}@{event['sequence']}@{acknowledged['delta']}"
        replay = await client.gameplay_action(native_inventory_layout.ACTION, operation, target)
        assert replay[native_inventory_layout.RESULT]["operation_id"] == operation, replay
        assert await fixture.action(173, portion) == stored
        assert fingerprint(client.bridge.process.profile) == initial
    finally:
        assert await fixture.action(172, "close") == b"stock-stash-closed"
    runtime.write_json(shared / "a-stock-stash-replayed.json", {**identity, "guid": guid})


async def prove_host_stash(shared, fixture, engine, host, identity, character, pawn, checkpoint):
    match = lambda row: quick_slot_match(identity, row)
    guid = uuid.uuid4().hex.upper()
    scope = (host.control.generation, host.zone_epoch, OBSERVATORY, character, pawn)
    saved = fingerprint(engine.profile, engine.session_directory)
    revision = checkpoint(engine)["revision"]
    streamed = None
    if os.environ.get(STOCK_STREAMED_STASH_FLAG) == "1":
        streamed = await prepare_streamed_stash(fixture)
        runtime.write_json(shared / "b-streamed-stash-ready.json", {**identity, **streamed})
    own = await fixture.action(173, guid)
    assert own.split(b"\t")[:3] == [b"stock-stash-state", b"0", b"0"], own
    assert await fixture.action(22, quick_slot_arguments(host, character, pawn, guid)) == b"stock_reload_reserve_seeded"
    seed = stock_reload_rows(await engine.bridge.capture_guest_inventory(*scope))[guid]
    assert seed[0] == "backpack", seed
    command = engine.bridge.local_bridge.command
    attempts = []
    commands = {action.encode("ascii") for action in native_inventory_layout.LOCAL_COMMANDS}

    async def with_one_bad_receipt(payload, timeout, **kwargs):
        reply = await command(payload, timeout, **kwargs)
        fields = payload.split(b"\t", 5)
        if (len(fields) == 6 and fields[1] in commands and fields[4].startswith(b"stash|")
                and guid.encode("ascii") in fields[4]):
            attempts.append((fields[1], fields[0], fields[4], fields[5], reply.split("\t")[-1].strip()))
            if len(attempts) == 1:
                return "truncated\n"
        return reply

    with patch.object(engine.bridge.local_bridge, "command", with_one_bad_receipt):
        runtime.write_json(shared / "b-stock-stash-staged.json", {**identity, "guid": guid})
        for lane in range(4):
            await message(shared / f"a-stock-stash-approach-{lane}.json", match, timeout=6)
            positioned = await fixture.action(170, pawn)
            assert positioned.startswith(b"stock-stash-approach\t"), positioned
            runtime.write_json(shared / f"b-stock-stash-approach-{lane}.json", identity)
            pressed = await message(shared / f"a-stock-stash-press-{lane}.json", match, timeout=6)
            if pressed["opened"]:
                break
        else:
            raise AssertionError("The stock Observatory stash did not open from any qualified approach")
        moved = await message(shared / "a-stock-stash-moved.json", match, timeout=12)
    _, sequence, operation, delta, _ = host.guest_inventory_layouts.completed[character]
    assert (sequence, operation) == (moved["sequence"], moved["operation"]) and moved["guid"] == guid
    assert delta.startswith("stash|248DE49340F13D2C5060A1BB4D0491C8|"), delta
    assert len(delta) > 1024 and len(attempts) == 2, attempts
    apply, recover = attempts
    assert apply[0] == native_inventory_layout.ACTION.encode("ascii"), attempts
    assert recover == (native_inventory_layout.RECOVER.encode("ascii"), *apply[1:]) and recover[-1] == "applied", attempts
    portion = moved["portion"]
    missing = await engine.bridge.command(
        native_inventory_layout.RECOVER, pawn, character, delta, f"op:{uuid.uuid4().hex}")
    assert missing["status"] == "native_inventory_layout_reply_unavailable", missing
    changed = delta.replace(portion, uuid.uuid4().hex.upper(), 1)
    assert changed != delta and native_inventory_layout.valid_body(changed)
    refused = await engine.bridge.command(native_inventory_layout.RECOVER, pawn, character, changed, f"op:{operation}")
    assert refused["status"] == "native_inventory_layout_operation_conflict", refused

    async def retained():
        current = await engine.bridge.capture_guest_inventory(*scope)
        source = stock_reload_rows(current)[guid]
        assert source[:2] == seed[:2] and sha256(source[2].encode()).hexdigest() == moved["backpack_sha256"]
        row, = [line.split("\t", 3) for line in current.decode("utf-8").splitlines()
                if line.startswith(f"stash-item\t{portion}\t")]
        assert row[2] == seed[1] and "Ammo_6_4B455DAC4579E0B5AA2B1794FFE3E788=6" in row[3], (row, seed)

    await retained()
    runtime.write_json(shared / "b-stock-stash-applied.json", {**identity, "delta": delta})
    await message(shared / "a-stock-stash-replayed.json", match, timeout=10)
    await retained()
    assert await fixture.action(173, guid) == own
    current = fingerprint(engine.profile, engine.session_directory)
    current_revision = checkpoint(engine)["revision"]
    changes = sorted(name for name in saved.keys() | current.keys() if saved.get(name) != current.get(name))
    assert not changes and current_revision == revision, (changes, revision, current_revision)
    assert not host.stopping and not host.native_checkpoint_unsafe
    runtime.write_json(shared / "b-stock-stash-proof.json", {**identity, "guid": portion, "verified": True,
        "source": guid, "quantity": [3, 6], "delta_bytes": len(delta), "receipt_recovered": True,
        "host_streamed": streamed, "guest_streamed": moved["streamed"],
        "host_storage_unchanged": True, "checkpoint_unchanged": True})


async def prove_guest_reload(shared, fixture, client, identity):
    initial = fingerprint(client.bridge.process.profile)
    match = lambda row: quick_slot_match(identity, row)
    expected = await message(shared / "b-stock-reload-seed.json", match, timeout=12)
    guid, reserve = expected["weapon_guid"], expected["reserve_guid"]
    previous_rounds = expected["rounds"]
    expected_reserve = 9 - (8 - previous_rounds)
    seeded = await fixture.action(22, reserve)
    assert seeded == b"stock_reload_reserve_seeded", seeded
    sent = asyncio.Event()
    release = asyncio.Event()
    request = client.transport.request
    first_report = {}

    async def hold_reload(report, *args, **kwargs):
        if report.get("action") == native_resident_combat.RELOAD and not first_report:
            first_report.update(report)
            sent.set()
            await release.wait()
        return await request(report, *args, **kwargs)

    start = time.time()
    try:
        with patch.object(client.transport, "request", hold_reload):
            stock = await client.bridge.command("native-guest-reload-input-fixture", identity["pawn"], timeout=3)
            press = stock["native_guest_reload_fixture"]
            assert (press["map"], press["pawn"], press["stock_wrappers"]) == (OBSERVATORY, identity["pawn"], 3), press
            try:
                await asyncio.wait_for(sent.wait(), timeout=6)
            except TimeoutError as error:
                stored_magazine = int(RELOAD_ROUNDS.search((await guest_reload_row(fixture, guid))[1])[1])
                stored_reserve = int(RELOAD_ROUNDS.search((await guest_reload_row(fixture, reserve))[1])[1])
                raise AssertionError((stock.get("ack"), stored_magazine, stored_reserve)) from error
            session, visit, sequence, report = first_report["target"].split("@", 3)
            assert (session, visit) == (identity["session"], identity["visit"])
            item, ammo, before, after, reserve_before, reserve_after, stacks = native_resident_combat.parse_body(
                native_resident_combat.RELOAD, report, int(sequence))
            assert (item, ammo, before, after) == (guid, NINE_MM_BALL.item_path, previous_rounds, 8), report
            assert stacks == f"{reserve},9,{expected_reserve}", report
            assert reserve_before - reserve_after == 8 - previous_rounds, report
            assert await guest_reload_row(fixture, guid) != await guest_reload_row(fixture, reserve)
            _, loaded_row = await guest_reload_row(fixture, guid)
            _, reserve_row = await guest_reload_row(fixture, reserve)
            assert int(RELOAD_ROUNDS.search(loaded_row)[1]) == 8
            assert int(RELOAD_ROUNDS.search(reserve_row)[1]) == expected_reserve
            assert all(row.get("event") != "native_guest_reload_input" for row in worker_events(client.control, since=start))
            runtime.write_json(shared / "a-stock-local-reload-ready.json", {**identity, "report": report})
            await message(shared / "b-stock-local-reload-before-relay.json", match, timeout=8)
            release.set()
            receipt = await wait_for(lambda: next((row for row in worker_events(client.control, since=start)
                                                  if row.get("operation_id") == first_report["operation_id"]
                                                  and row.get("event", "").startswith("native_weapon_reload_result_")), None),
                                     "the guest's native reload result receipt", timeout=10)
    finally:
        release.set()
    assert receipt["event"] == "native_weapon_reload_result_relayed", receipt
    reply = await client.gameplay_action(native_resident_combat.RELOAD, first_report["operation_id"], first_report["target"])
    proof = reply[native_resident_combat.ReloadInput.result_key]
    assert proof["reload"] == report and proof["sequence"] == int(sequence), proof
    assert fingerprint(client.bridge.process.profile) == initial
    result = {"guid": guid, "before": before, "after": after, "reserve_before": reserve_before,
              "reserve_after": reserve_after, "proof": proof}
    runtime.write_json(shared / "a-stock-reload-applied.json", {**identity, "result": result,
                                                               "guest_reloaded_before_send": True})


@contextmanager
def lose_stock_combat_reply(bridge, action, matches):
    original = bridge.command
    recover = action + native_resident_combat.RECOVER_SUFFIX
    mutations, reads = [], []

    async def command(name, *args, **options):
        if (name not in (action, recover) or not matches(args[4])
                or mutations and args != mutations[0][0]):
            return await original(name, *args, **options)
        if name == action:
            assert not mutations
            missing = await original(recover, *args, timeout=2, update_status=False)
            assert missing["status"] == "native_weapon_shot_reply_unavailable", missing
            applied = await original(name, *args, **options)
            assert applied["status"] == "applied", applied
            mutations.append((args, options["command_id"], applied))
            raise LocalCommandReplyUnavailable("private loss after stock combat settlement")
        receipt = await original(name, *args, **options)
        reads.append((args, options["command_id"], receipt))
        conflicts = {
            native_resident_combat.CONTACT: "native_weapon_contact_operation_conflict",
            native_resident_combat.DIG: "stock_guest_dig_operation_conflict",
        }
        if action in conflicts:
            altered = list(args)
            altered[3] = str(int(altered[3]) + 1)
            conflict = await original(recover, *altered, timeout=2, update_status=False)
            assert conflict["status"] == conflicts[action], conflict
        return receipt

    with patch.object(bridge, "command", new=command):
        yield
    assert len(mutations) == 1 and reads == mutations, (mutations, reads)


async def stock_dig_action(fixture, action, owner, expected, waiting):
    async with asyncio.timeout(10):
        while True:
            result = await fixture.action(action, owner)
            if result != waiting:
                assert result == expected, result
                return
            await asyncio.sleep(.15)


async def stock_dig_holes(fixture):
    tag, shared, preview, *point = (await fixture.action(235)).split(b"\t")
    assert tag == b"stock-dig-holes" and len(point) in (0, 3), (tag, point)
    return {"shared": int(shared), "preview": int(preview), "point": list(map(float, point))}


async def stock_dig_shared_hole(fixture):
    async with asyncio.timeout(6):
        while True:
            hole = await stock_dig_holes(fixture)
            assert hole["shared"] <= 1 and hole["preview"] <= 1, hole
            if hole["shared"] == 1 and hole["preview"] == 0:
                return hole
            await asyncio.sleep(.10)


FARMHOUSE_DIG = "farmhouse|"


async def stock_farmhouse_products(fixture):
    tag, count, source, actor = (await fixture.action(235, FARMHOUSE_DIG)).decode().split("\t")
    assert tag == "stock-farmhouse-products", (tag, count, source, actor)
    return {"count": int(count), "source": bool(int(source)), "actor": actor}


async def stock_farmhouse_visible(fixture, present):
    async with asyncio.timeout(6):
        while True:
            view = await stock_farmhouse_products(fixture)
            assert view["count"] <= 1, view
            if bool(view["count"]) == present:
                return view
            await asyncio.sleep(.10)


async def guest_farmhouse_pickup(shared, fixture, client, identity, drop):
    item_id = native_world_loot.player_drop_identity(drop["drop_id"])

    def projection():
        row = client.last_game.get(native_world_loot.KEY, {}).get(item_id)
        if (row and not row.get("moving") and
                (row.get("map"), row.get("pawn"), row.get("class_path")) ==
                (CROSSROADS, identity["pawn"], native_sealed_package.CLASS)):
            return row
        return None

    actor = (await wait_for(projection, "the excavated farmhouse package replica", timeout=8))["actor"]
    visible = await stock_farmhouse_visible(fixture, True)
    assert visible["actor"] == actor, (visible, actor)
    async with asyncio.timeout(6):
        while True:
            pressed = await fixture.action(238, FARMHOUSE_DIG + actor)
            if pressed == b"stock_interact_pressed":
                break
            assert pressed.startswith((b"stock-farmhouse-waiting-for-projection",
                                       b"stock_placed_waiting_interact")), pressed
            await asyncio.sleep(.12)
    received = await message(shared / "b-stock-farmhouse-claimed.json",
                             lambda row: quick_slot_match(identity, row), timeout=12)
    assert received["guid"] == drop["guid"]
    await stock_farmhouse_visible(fixture, False)
    expected = f"stock-reload-row\t{drop['guid']}\t{native_sealed_package.CLASS}\t".encode("ascii")
    async with asyncio.timeout(8):
        while True:
            row = await fixture.action(133, drop["guid"])
            if row != b"stock_reload_fixture_row_missing":
                assert row.startswith(expected), row
                break
            await asyncio.sleep(.12)
    return await guest_stock_package_use(shared, fixture, client, identity, 231, seeded=False)


async def prove_guest_dig_recovery(shared, fixture, client, identity, *, farmhouse=False):
    match = lambda row: quick_slot_match(identity, row)
    initial = fingerprint(client.bridge.process.profile)
    case = "farmhouse" if farmhouse else "dig"
    owner = FARMHOUSE_DIG + "local" if farmhouse else "local"
    if farmhouse:
        assert (await stock_farmhouse_products(fixture))["count"] == 0
    else:
        assert await stock_dig_holes(fixture) == {"shared": 0, "preview": 0, "point": []}
    ready = await message(shared / f"b-stock-{case}-seeded.json", match, timeout=16)
    guid = ready["guid"]
    await stock_dig_action(fixture, 233, owner, f"stock-dig-staged\t{guid}".encode(), b"stock-dig-waiting-for-spade")
    try:
        await message(shared / f"b-stock-{case}-armed.json", match, timeout=12)
        relay = client.guest_personal_actions
        send = relay._send
        reports = []

        async def observe_send(worker, record):
            if worker is client and isinstance(record, native_resident_combat.DigInput) and record.body.startswith(f"{guid}|"):
                if farmhouse:
                    assert (await stock_farmhouse_products(fixture))["count"] == 0
                else:
                    preview = await stock_dig_holes(fixture)
                    assert preview == {"shared": 0, "preview": 1, "point": []}, preview
                reports.append(record.body)
            return await send(worker, record)

        with patch.object(relay, "_send", observe_send):
            await stock_dig_action(fixture, 236, owner, b"stock-dig-pressed", b"stock-dig-waiting-for-position")
            applied = await message(shared / f"b-stock-{case}-applied.json", match, timeout=20)
        proof = applied["receipt"]
        assert reports == [proof["contact"]], (reports, proof)
        guest = await stock_farmhouse_visible(fixture, True) if farmhouse else await stock_dig_shared_hole(fixture)
        if not farmhouse:
            assert math.dist(guest["point"], applied["hole"]["point"]) < 1, (guest, applied)
        target = f"{identity['session']}@{identity['visit']}@{proof['sequence']}@{proof['contact']}"
        replay = await client.gameplay_action(native_resident_combat.DIG, proof["operation_id"], target)
        assert replay[native_resident_combat.DigInput.result_key] == proof
        current = await stock_farmhouse_products(fixture) if farmhouse else await stock_dig_holes(fixture)
        assert current == guest, current
        runtime.write_json(shared / f"a-stock-{case}-replayed.json",
                           {**identity, "verified": True, "view": guest, "preview_before_relay": not farmhouse})
        if farmhouse:
            await message(shared / "b-stock-farmhouse-ready-to-claim.json", match, timeout=8)
            await guest_farmhouse_pickup(shared, fixture, client, identity, applied["drop"])
        assert fingerprint(client.bridge.process.profile) == initial
    finally:
        await stock_dig_action(fixture, 237, owner, b"stock-dig-restored", b"stock-dig-waiting-for-original-item")
    runtime.write_json(shared / f"a-stock-{case}-restored.json", identity)


async def host_farmhouse_drop(host, identity, contact):
    def born():
        drops = host.party.get(native_guest_drop_record.STATE, {})
        matching = [(drop_id, row) for drop_id, row in drops.items()
                    if native_guest_drop_record.farmhouse_birth(row["map"], row["class_path"], row.get("pickup_flag"))
                    and row.get("claim_id") is None]
        assert len(matching) <= 1, matching
        return matching[0] if matching and not host.last_game.get("native_buried_birth_pending") else None

    drop_id, row = await wait_for(born, "one adopted stock farmhouse package", timeout=10)
    assert math.dist(row["location"], contact) < 180, row
    completed = [event for event in worker_events(host.control) if
                 event.get("event") == "native_resident_inventory_drop_published" and event.get("drop_id") == drop_id]
    assert len(completed) == 1 and completed[0]["guid"] == row["guid"], completed
    return {"drop_id": drop_id, "guid": row["guid"], "class_path": row["class_path"], "map": identity["map"]}


async def host_farmhouse_open(shared, fixture, engine, host, identity, character, pawn, drop):
    claim = await wait_for(lambda: next((event for event in worker_events(host.control) if
                          event.get("event") == "native_resident_inventory_drop_claimed"
                          and event.get("drop_id") == drop["drop_id"]), None),
                          "the guest's stock farmhouse package claim", timeout=14)
    assert claim["claimed_by"] == character and claim["inventory_guid"] == drop["guid"], claim
    assert drop["drop_id"] not in host.party.get(native_guest_drop_record.STATE, {})
    await stock_farmhouse_visible(fixture, False)
    runtime.write_json(shared / "b-stock-farmhouse-claimed.json", {**identity, "guid": drop["guid"]})
    member, = (member for member in host.members.members if member.character_id == character)
    scope = host.control.generation, host.zone_epoch, CROSSROADS, character, pawn
    return await prove_sealed_package_receipt(
        shared, engine, host, identity, member, character, pawn, scope, drop["guid"], 231)


async def prove_host_dig_recovery(shared, fixture, engine, host, identity, character, pawn, checkpoint, *, farmhouse=False):
    match = lambda row: quick_slot_match(identity, row)
    owner = f"{host.last_game['save_scope']}|{character}|{pawn}"
    case = "farmhouse" if farmhouse else "dig"
    if farmhouse:
        owner = FARMHOUSE_DIG + owner
        assert await stock_farmhouse_products(fixture) == {"count": 0, "source": True, "actor": ""}
    else:
        assert await stock_dig_holes(fixture) == {"shared": 0, "preview": 0, "point": []}
    before = fingerprint(engine.profile, engine.session_directory)
    revision = checkpoint(engine)["revision"]
    tag, guid = (await fixture.action(233, owner)).decode().split("\t")
    assert tag == "stock-dig-staged" and len(guid) == 32 and guid.isascii(), (tag, guid)
    try:
        runtime.write_json(shared / f"b-stock-{case}-seeded.json", {**identity, "guid": guid})
        await stock_dig_action(fixture, 234, owner, b"stock-dig-held", b"stock-dig-waiting-for-spade")

        def receipt():
            (visit, _, _), receipts = host.resident_combat.dig_completed.get(character, ((None, None, None), {}))
            if visit is None or (visit.session, visit.epoch, visit.area, visit.pawn) != (
                    identity["session"], identity["visit"], CROSSROADS, pawn):
                return None
            for _fingerprint, result in reversed(receipts.values()):
                proof = result[native_resident_combat.DigInput.result_key]
                _, point, _normal, _material = native_resident_combat.parse_body(
                    native_resident_combat.DIG, proof["contact"], proof["sequence"])
                if proof["contact"].startswith(f"{guid}|") and math.dist(point, expected) < 50:
                    return proof
            return None

        expected = (1665.2143 if farmhouse else 2265.2143, 5811.3060, 339.1511)
        with lose_stock_combat_reply(engine.bridge, native_resident_combat.DIG,
                                     lambda body: body.startswith(f"{guid}|")):
            runtime.write_json(shared / f"b-stock-{case}-armed.json", identity)
            proof = await wait_for(receipt, "one recovered host shovel settlement", timeout=12)
        _, contact, _normal, _material = native_resident_combat.parse_body(
            native_resident_combat.DIG, proof["contact"], proof["sequence"])
        if farmhouse:
            drop = await host_farmhouse_drop(host, identity, contact)
            view = await stock_farmhouse_visible(fixture, True)
            assert not view["source"], view
            result = {"drop": drop}
        else:
            view = await stock_dig_shared_hole(fixture)
            assert math.dist(view["point"], contact) < 5, (view, proof)
            result = {}
        runtime.write_json(shared / f"b-stock-{case}-applied.json", {**identity, "receipt": proof, "hole": view, **result})
        guest = await message(shared / f"a-stock-{case}-replayed.json", match, timeout=12)
        current = await stock_farmhouse_products(fixture) if farmhouse else await stock_dig_holes(fixture)
        assert guest["verified"] and current == view, (guest, current)
        if farmhouse:
            runtime.write_json(shared / "b-stock-farmhouse-ready-to-claim.json", identity)
            result["opened"] = await host_farmhouse_open(shared, fixture, engine, host, identity, character, pawn, drop)
        await message(shared / f"a-stock-{case}-restored.json", match, timeout=10)
    finally:
        await stock_dig_action(fixture, 237, owner, b"stock-dig-restored", b"stock-dig-waiting-for-original-item")
    assert_checkpoint_unchanged(engine, checkpoint, revision, before)
    runtime.write_json(shared / f"b-stock-{case}-proof.json", {
        **identity, **result, "verified": True, "checkpoint_unchanged": True, "reply_recovered": True,
        "hole": view, "guest_hole": guest["view"], "sequence": proof["sequence"], "operation": proof["operation_id"],
    })


async def prove_host_reload(shared, fixture, engine, host, identity, character, pawn, checkpoint):
    initial = package_save_fingerprint(engine)
    revision = checkpoint(engine)["revision"]
    weapon_guid = quick_slot_proof(shared)["host"]["guid"]
    rounds = rounds_after_crossroads(shared)
    reserve_after = 9 - (8 - rounds)
    reserve_guid = uuid.uuid4().hex.upper()
    seeded = await fixture.action(22, quick_slot_arguments(host, character, pawn, reserve_guid))
    assert seeded == b"stock_reload_reserve_seeded", seeded
    def guest_observer_id():
        if host.zone_epoch == identity["visit"] and host.last_game.get("map") == OBSERVATORY:
            return host.last_game.get(native_footsteps.PLAYER_ROWS, {}).get(pawn)
        return None

    player = await wait_for(guest_observer_id, "the guest's admitted stock observer identity", timeout=5)
    baseline = time.time()
    runtime.write_json(shared / "b-stock-reload-seed.json",
                       {**identity, "weapon_guid": weapon_guid, "reserve_guid": reserve_guid, "rounds": rounds})
    match = lambda row: quick_slot_match(identity, row)
    await message(shared / "a-stock-local-reload-ready.json", match, timeout=14)
    visit = host.control.generation, host.zone_epoch, OBSERVATORY, character, pawn
    retained = stock_reload_rows(await engine.bridge.capture_guest_inventory(*visit))
    assert int(RELOAD_ROUNDS.search(retained[weapon_guid][2])[1]) == rounds
    assert int(RELOAD_ROUNDS.search(retained[reserve_guid][2])[1]) == 9
    prefix = f"{identity['session']}@{identity['visit']}@"
    with (stale_first_queue_snapshot(host, character, native_resident_combat.RELOAD,
                                     lambda target: target.startswith(prefix)
                                     and target.split("@", 3)[-1].startswith(f"{weapon_guid}|")) as attempts,
          lose_stock_combat_reply(engine.bridge, native_resident_combat.RELOAD,
                                  lambda body: body.startswith(f"{weapon_guid}|"))):
        runtime.write_json(shared / "b-stock-local-reload-before-relay.json",
                           {**identity, "host_loaded": rounds, "host_reserve": 9})
        evidence = await message(shared / "a-stock-reload-applied.json", match, timeout=14)
    retry_operation = retry_after_stale_snapshot(attempts)
    assert evidence["guest_reloaded_before_send"] is True
    assert evidence["result"]["proof"]["operation_id"] == retry_operation
    body = await engine.bridge.capture_guest_inventory(
        host.control.generation, host.zone_epoch, OBSERVATORY, character, pawn)
    rows = [row.split(b"\t", 5) for row in body.splitlines() if row.startswith(b"item\t")]
    sidearm, = [row for row in rows if row[3] == weapon_guid.encode("ascii")]
    stack, = [row for row in rows if row[3] == reserve_guid.encode("ascii")]
    assert sidearm[1:3] == [b"equipment", b"1"] and sidearm[4] == QUICK_SLOT_PISTOL, sidearm
    assert stack[1] == b"backpack" and stack[4].endswith(b".Ammo_Pistol_BP_C"), stack
    ammo_field = b"Ammo_6_4B455DAC4579E0B5AA2B1794FFE3E788="
    assert ammo_field + b"8" in sidearm[5] and ammo_field + str(reserve_after).encode("ascii") in stack[5], (sidearm, stack)
    cycle = await wait_for(lambda: next((row for row in worker_events(host.control, since=baseline)
                                         if row.get("event") == "native_avatar_cycle_played"
                                         and host.zone_epoch == identity["visit"]
                                         and (row.get("player_id"), row.get("weapon"))
                                         == (player, QUICK_SLOT_PISTOL.decode())
                                         and "reload" in row.get("clip", "").lower()), None),
                           "the host's stock observer reload pose", timeout=5)
    assert checkpoint(engine)["revision"] == revision and package_save_fingerprint(engine) == initial
    runtime.write_json(shared / "b-stock-reload-proof.json",
                       {**evidence, "verified": True, "checkpoint_unchanged": True, "observer_cycle": cycle,
                        "retried_snapshot_refusal": retry_operation, "read_only_recovery": True})


RELOAD_ROUNDS = re.compile(r"\bAmmo_6_4B455DAC4579E0B5AA2B1794FFE3E788=([0-9]+)\b")
RELOAD_ALTERNATES = ((NINE_MM_AP, NINE_MM_BALL), (NINE_MM_BALL, NINE_MM_AP))


def reload_switch_rows(reports, guid, selected, previous):
    switches = tuple(native_resident_combat.parse_body(native_resident_combat.RELOAD, body, index)
                     for index, body in enumerate(reports, 1))
    switch, *reload = switches
    assert switch[:3] == (guid, selected.item_path, 0) and switch[7:9] == (previous.item_path, "8"), switches
    assert (len(reload) == 1 and switch[3] == 0) or (not reload and switch[3] == 8), switches
    fill = reload[0] if reload else switch
    assert fill[:4] == (guid, selected.item_path, 0, 8), switches
    changes = {}
    for delta in fill[6].split(";"):
        stack, before, after = delta.split(",")
        changes[stack] = selected.item_path, int(before), int(after), None
    for delta in switch[9].split(";"):
        stack, before, after, exact = delta.split(",", 3)
        assert stack not in changes
        changes[stack] = previous.item_path, int(before), int(after), (
            None if exact == "-" else bytes.fromhex(exact).decode("utf-8"))
    return changes


def stock_reload_rows(body):
    rows = {}
    for line in body.decode("utf-8").splitlines():
        if line.startswith("item\t"):
            _, source, _, guid, item, row = line.split("\t", 5)
            assert guid not in rows, guid
            rows[guid] = source, item, row
    return rows


async def guest_reload_row(fixture, guid):
    raw = await fixture.action(133, guid)
    assert raw.startswith(b"stock-reload-row\t"), raw
    tag, actual, item, row = raw.decode("utf-8").split("\t", 3)
    assert (tag, actual) == ("stock-reload-row", guid), raw
    return item, row


async def prove_guest_reload_switch(shared, fixture, client, identity):
    initial = fingerprint(client.bridge.process.profile)
    match = lambda row: quick_slot_match(identity, row)
    seed = await message(shared / "b-stock-reload-switch-seed.json", match, timeout=11)
    if reserve := seed["seed_ap"]:
        assert await fixture.action(131, reserve) == b"stock_reload_alternate_reserve_seeded"
    guid = seed["weapon_guid"]
    for step, (selected, previous) in enumerate(RELOAD_ALTERNATES):
        start = time.time()
        last_sequence = client.last_reload_intent
        reports = {}
        sent, release = asyncio.Event(), asyncio.Event()
        request = client.transport.request

        async def hold_switch(report, *args, **kwargs):
            if report.get("action") == native_resident_combat.RELOAD:
                reports[report["operation_id"]] = report["target"]
                sent.set()
                await release.wait()
            return await request(report, *args, **kwargs)

        def unpack(target):
            session, visit, sequence, body = target.split("@", 3)
            assert (session, visit) == (identity["session"], identity["visit"]), target
            return int(sequence), body

        try:
            with patch.object(client.transport, "request", hold_switch):
                stock = await fixture.action(132, f"{guid}|{selected.item_path}")
                assert stock.decode("ascii").split("\t") == ["stock-reload-ammo-choice", guid, selected.item_path, "8"], stock
                await asyncio.wait_for(sent.wait(), timeout=6)
                first = next(iter(reports.values()))
                sequence, body = unpack(first)
                switched = native_resident_combat.parse_body(native_resident_combat.RELOAD, body, sequence)
                assert switched[:3] == (guid, selected.item_path, 0) and switched[7:9] == (previous.item_path, "8"), body

                async with asyncio.timeout(6):
                    while True:
                        item, weapon = await guest_reload_row(fixture, guid)
                        if selected.row in weapon and (loaded := RELOAD_ROUNDS.search(weapon)) and int(loaded[1]) == 8:
                            break
                        await asyncio.sleep(.08)
                assert item.encode("ascii") == QUICK_SLOT_PISTOL
                runtime.write_json(shared / f"a-stock-reload-switch-ready-{step}.json",
                                   {**identity, "report": body, "local_weapon": weapon})
                await message(shared / f"b-stock-reload-switch-before-{step}.json", match, timeout=8)
                release.set()
                expected_reports = 1 if switched[3] else 2
                await wait_for(lambda: len(reports) == expected_reports, "stock switch and refill reports", timeout=8)
                for operation in reports:
                    receipt = await wait_for(lambda: next((row for row in worker_events(client.control, since=start)
                        if row.get("operation_id") == operation and
                        row.get("event", "").startswith("native_weapon_reload_result_")), None),
                        "stock ammunition switch settlement", timeout=8)
                    assert receipt["event"] == "native_weapon_reload_result_relayed", receipt
        finally:
            release.set()

        assert client.last_reload_intent == last_sequence
        ordered = [unpack(target) for target in reports.values()]
        assert [number for number, _ in ordered] == sorted({number for number, _ in ordered}), reports
        changes = reload_switch_rows([body for _, body in ordered], guid, selected, previous)
        rows, replays = {}, []
        for stack, (kind, _, count, exact) in changes.items():
            if count:
                item, row = await guest_reload_row(fixture, stack)
                assert item == kind and int(RELOAD_ROUNDS.search(row)[1]) == count and (exact is None or exact == row), row
                rows[stack] = row
            else:
                assert await fixture.action(133, stack) == b"stock_reload_fixture_row_missing"
        for operation, target in reports.items():
            replay = await client.gameplay_action(native_resident_combat.RELOAD, operation, target)
            proof = replay[native_resident_combat.ReloadInput.result_key]
            assert (proof["sequence"], proof["reload"]) == unpack(target), proof
            replays.append(proof)
        assert fingerprint(client.bridge.process.profile) == initial
        runtime.write_json(shared / f"a-stock-reload-switch-{step}.json",
                           {**identity, "reports": replays, "rows": rows, "guest_save_unchanged": True})
        await message(shared / f"b-stock-reload-switch-{step}.json", match, timeout=12)


async def prove_host_reload_switch(shared, fixture, engine, host, identity, character, pawn, checkpoint):
    initial = fingerprint(engine.profile, engine.session_directory)
    committed = checkpoint(engine)
    scope = host.control.generation, host.zone_epoch, OBSERVATORY, character, pawn
    match = lambda row: quick_slot_match(identity, row)
    checked = await message(shared / "b-stock-reload-proof.json", match, timeout=5)
    guid = checked["result"]["guid"]

    async def capture():
        return stock_reload_rows(await engine.bridge.capture_guest_inventory(*scope))

    before = await capture()
    ap = next((guid for guid, row in before.items() if row[:2] == ("backpack", NINE_MM_AP.item_path)), None)
    if not ap:
        ap = uuid.uuid4().hex.upper()
        assert await fixture.action(131, quick_slot_arguments(host, character, pawn, ap)) == b"stock_reload_alternate_reserve_seeded"
        seed = ap
        before = await capture()
    else:
        seed = None
    source, item, reserve = before[ap]
    assert (source, item) == ("backpack", NINE_MM_AP.item_path) and int(RELOAD_ROUNDS.search(reserve)[1]) >= 8, reserve
    runtime.write_json(shared / "b-stock-reload-switch-seed.json", {**identity, "weapon_guid": guid, "seed_ap": seed})

    proofs = []
    for step, (selected, previous) in enumerate(RELOAD_ALTERNATES):
        held = await message(shared / f"a-stock-reload-switch-ready-{step}.json", match, timeout=17)
        assert selected.row in held["local_weapon"] and await capture() == before
        runtime.write_json(shared / f"b-stock-reload-switch-before-{step}.json", {**identity, "verified": True})
        guest = await message(shared / f"a-stock-reload-switch-{step}.json", match, timeout=19)
        assert guest["guest_save_unchanged"] is True
        changes = reload_switch_rows([proof["reload"] for proof in guest["reports"]], guid, selected, previous)
        after = await capture()
        source, item, weapon = after[guid]
        assert (source, item.encode("ascii")) == ("equipment", QUICK_SLOT_PISTOL) and selected.row in weapon
        assert int(RELOAD_ROUNDS.search(weapon)[1]) == 8, weapon
        expected = set(before)
        for stack, (kind, original, remaining, exact) in changes.items():
            if original:
                source, item, reserve = before[stack]
                assert (source, item) == ("backpack", kind) and int(RELOAD_ROUNDS.search(reserve)[1]) == original
            else:
                assert stack not in before and remaining > 0
                expected.add(stack)
            if remaining:
                assert after[stack] == ("backpack", kind, guest["rows"][stack]), stack
                assert exact is None or after[stack][2] == exact
            else:
                expected.remove(stack)
        assert after.keys() == expected
        assert all(after.get(item) == value for item, value in before.items() if item != guid and item not in changes)
        assert checkpoint(engine) == committed
        assert_checkpoint_unchanged(engine, checkpoint, committed["revision"], initial)
        evidence = {**guest, "host_save_unchanged": True, "checkpoint_unchanged": True}
        runtime.write_json(shared / f"b-stock-reload-switch-{step}.json", evidence)
        proofs.append(evidence)
        before = after
    runtime.write_json(shared / "b-stock-reload-switch-proof.json", {**identity, "verified": True, "switches": proofs})


async def prove_guest_shot(shared, fixture, client, identity):
    initial = fingerprint(client.bridge.process.profile)
    reload = await message(shared / "b-stock-reload-proof.json", lambda row: quick_slot_match(identity, row), timeout=15)
    guid = reload["result"]["guid"]
    stock = await fixture.action(29, guid)
    actual = stock.split(b"\t")
    assert actual[:4] == [b"stock-resident-shot", guid.encode("ascii"), b"8", b"7"] and len(actual) == 5, stock
    sequence = int(actual[4])
    shot = await wait_for(lambda: next((row for row in worker_events(client.control)
                                       if row.get("event", "").startswith("native_weapon_shot_")
                                       and row.get("sequence") == sequence), None),
                          "the stock shot's native magazine receipt", timeout=12)
    assert shot["event"] == "native_weapon_shot_relayed", shot
    target = f"{identity['session']}@{identity['visit']}@{sequence}@{guid}|8|7"
    replay = await client.gameplay_action(native_resident_combat.SHOT, shot["operation_id"], target)
    proof = replay[native_resident_combat.ShotInput.result_key]
    assert proof["shot"] == f"{guid}|8|7" and proof["operation_id"] == shot["operation_id"], proof
    assert fingerprint(client.bridge.process.profile) == initial
    runtime.write_json(shared / "a-stock-shot-applied.json", {**identity, "shot": proof, "guid": guid})


async def prove_host_shot(shared, engine, host, identity, character, pawn, checkpoint):
    initial = fingerprint(engine.profile, engine.session_directory)
    revision = checkpoint(engine)["revision"]
    guest = await message(shared / "a-stock-shot-applied.json", lambda row: quick_slot_match(identity, row), timeout=22)
    body = await engine.bridge.capture_guest_inventory(
        host.control.generation, host.zone_epoch, OBSERVATORY, character, pawn)
    rows = [row.split(b"\t", 5) for row in body.splitlines() if row.startswith(b"item\t")]
    weapon, = [row for row in rows if row[3] == guest["guid"].encode("ascii")]
    assert weapon[1:3] == [b"equipment", b"1"] and weapon[4] == QUICK_SLOT_PISTOL, weapon
    assert b"Ammo_6_4B455DAC4579E0B5AA2B1794FFE3E788=7" in weapon[5], weapon
    recoil = await wait_for(lambda: next((row for row in worker_events(host.control)
                                         if row.get("event") == "native_weapon_shot_played"
                                         and row.get("weapon") == QUICK_SLOT_PISTOL.decode("ascii")
                                         and row.get("recoil")), None),
                            "the host's observer recoil for the stock Rusty Pistol", timeout=4)
    assert fingerprint(engine.profile, engine.session_directory) == initial and checkpoint(engine)["revision"] == revision
    runtime.write_json(shared / "b-stock-shot-proof.json", {
        **guest, "verified": True, "checkpoint_unchanged": True, "rounds_before": 8, "rounds_after": 7,
        "observer_recoil": recoil,
    })


async def stock_contact_health(fixture):
    result = await fixture.action(35)
    fields = result.decode("ascii").split("\t")
    assert len(fields) == 4 and fields[0] == "stock-resident-shot-npc" and fields[3] in ("0", "1"), result
    return fields[1], float(fields[2]), fields[3] == "1"


async def prove_guest_shot_contact(shared, fixture, client, identity):
    initial = fingerprint(client.bridge.process.profile)
    match = lambda row: quick_slot_match(identity, row)
    baseline = await message(shared / "b-stock-shot-contact-baseline.json", match, timeout=8)
    guid = baseline["guid"]
    stock = await fixture.action(34, guid)
    actual = stock.split(b"\t")
    assert actual[:4] == [b"stock-resident-shot", guid.encode("ascii"), b"7", b"6"] and len(actual) == 5, stock
    sequence = int(actual[4])
    runtime.write_json(shared / "a-stock-shot-contact-fired.json", {**identity, "shot_sequence": sequence})
    outcome = await message(shared / "b-stock-shot-contact-applied.json", match, timeout=12)
    proof = outcome["contact"]
    firing, item, target, *_ = native_resident_combat.parse_body(native_resident_combat.CONTACT, proof["contact"],
                                                                proof["sequence"])
    assert (firing, item, target) == (sequence, guid, baseline["target"]), outcome
    # The event tail can rotate while the shot is in flight, so match the operation instead of its list position.
    await wait_for(lambda: next((row for row in worker_events(client.control)
                                if (row.get("event"), row.get("sequence"), row.get("operation_id"))
                                == ("native_weapon_contact_relayed", proof["sequence"], proof["operation_id"])), None),
                   "the contact of the actual stock projectile", timeout=8)
    requested = f"{identity['session']}@{identity['visit']}@{proof['sequence']}@{proof['contact']}"
    replay = await client.gameplay_action(native_resident_combat.CONTACT, proof["operation_id"], requested)
    assert replay[native_resident_combat.ContactInput.result_key] == proof, replay
    assert fingerprint(client.bridge.process.profile) == initial
    runtime.write_json(shared / "a-stock-shot-contact-replayed.json", {**identity, "contact": proof})


async def prove_host_shot_contact(shared, fixture, engine, host, identity, character, pawn, checkpoint):
    initial = fingerprint(engine.profile, engine.session_directory)
    revision = checkpoint(engine)["revision"]
    match = lambda row: quick_slot_match(identity, row)
    shot = await message(shared / "b-stock-shot-proof.json", match, timeout=5)
    target, before, alive = await stock_contact_health(fixture)
    assert alive and before > 0, (target, before, alive)
    sequence = None

    def outcome():
        (visit, _, _), receipts = host.resident_combat.completed.get(character, ((None, None, None), {}))
        if visit is None or (visit.session, visit.epoch, visit.area, visit.pawn) != (
                identity["session"], identity["visit"], OBSERVATORY, pawn):
            return None
        for _, result in receipts.values():
            proof = result.get(native_resident_combat.ContactInput.result_key)
            if proof and proof["contact"].startswith(f"{sequence}|{shot['guid']}|{target}|"):
                return proof
        return None

    with lose_stock_combat_reply(engine.bridge, native_resident_combat.CONTACT,
                                 lambda body: f"|{shot['guid']}|{target}|" in body):
        runtime.write_json(shared / "b-stock-shot-contact-baseline.json", {
            **identity, "target": target, "guid": shot["guid"], "health": before,
        })
        guest = await message(shared / "a-stock-shot-contact-fired.json", match, timeout=18)
        sequence = guest["shot_sequence"]
        contact = await wait_for(outcome, "the host's contact receipt for the exact stock shot", timeout=15)
    actual, after, still_alive = await stock_contact_health(fixture)
    assert actual == target and after < before and contact["effect"] == ("damaged" if still_alive else "defeated")
    runtime.write_json(shared / "b-stock-shot-contact-applied.json", {**identity, "contact": contact})
    replay = await message(shared / "a-stock-shot-contact-replayed.json", match, timeout=10)
    assert replay["contact"] == contact and (await stock_contact_health(fixture)) == (target, after, still_alive)
    body = await engine.bridge.capture_guest_inventory(
        host.control.generation, host.zone_epoch, OBSERVATORY, character, pawn)
    weapon, = [parts for raw in body.splitlines()
               if (parts := raw.split(b"\t", 5))[0] == b"item" and parts[3] == shot["guid"].encode("ascii")]
    assert weapon[1:3] == [b"equipment", b"1"] and weapon[4] == QUICK_SLOT_PISTOL, weapon
    assert b"Ammo_6_4B455DAC4579E0B5AA2B1794FFE3E788=6" in weapon[5], weapon
    assert fingerprint(engine.profile, engine.session_directory) == initial and checkpoint(engine)["revision"] == revision
    runtime.write_json(shared / "b-stock-shot-contact-proof.json", {
        **replay, "verified": True, "checkpoint_unchanged": True, "target": target,
        "health_before": before, "health_after": after, "rounds_after": 6, "read_only_recovery": True,
    })


async def await_stock_power(fixture, name, desired, client=None):
    raw = None
    try:
        async with asyncio.timeout(10):
            while True:
                raw = await fixture.action(28, name)
                if raw.split(b"\t")[:2] == [b"power", str(int(desired)).encode("ascii")]:
                    return raw
                await asyncio.sleep(.08)
    except TimeoutError as error:
        expected = client.gameplay.get(native_stock_switch.KEY, {}).get("switches", {}).get(name) if client else None
        cached = client.last_game.get(native_stock_switch.KEY, {}).get(name) if client else None
        raise TimeoutError(f"{name} did not reach {desired}. Last stock read {raw!r}, "
                           f"received host state {expected!r}, last projected state {cached!r}") from error


async def await_stock_media(fixture, actor, expected=None):
    async def selected():
        raw = await fixture.action(28, "sample-media@" + actor)
        status, _, filename = raw.decode("utf8").partition("\t")
        if status == "stock-media-file" and (filename == expected if expected is not None else filename):
            return filename
        return None

    # The stock media player opens the local file asynchronously.
    async with asyncio.timeout(12):
        while not (filename := await selected()):
            await asyncio.sleep(.1)
    return filename


WAREHOUSE_LATCH = f"DoorLatch_BP_C {CROSSROADS}.CrossRoads_P:PersistentLevel.DoorLatch_BP_C_2"


async def prove_guest_power(shared, fixture, client, identity, *, label="power"):
    initial = fingerprint(client.bridge.process.profile)
    test = await message(shared / f"b-stock-{label}-placed.json", lambda row: quick_slot_match(identity, row), timeout=18)
    actor = test["actor"]
    stock = await await_stock_power(fixture, actor, test["state"], client)
    assert stock.endswith(b"\tnone"), stock
    updated = not test["state"]
    request = client.transport.request
    attempts = []
    recovered = asyncio.Event()

    async def discard_two_report_replies(body, **options):
        matches = (body.get("action"), body.get("target")) == (
            native_stock_switch.REPORT, f"{identity['visit']}@{actor}@{int(updated)}")
        if matches:
            attempts.append(body["operation_id"])
        result = await request(body, **options)
        if matches and result.get("ok") is True:
            if len(attempts) <= 2:
                raise link.ActionTimeout("Private test lost the switch reply after host settlement")
            recovered.set()
        return result

    with patch.object(client.transport, "request", discard_two_report_replies) if label == "power" else nullcontext():
        press = await fixture.action(27, actor)
        assert press == b"stock_interact_pressed", press
        if label == "power":
            await asyncio.wait_for(recovered.wait(), timeout=10)
            assert len(attempts) == 3 and len(set(attempts)) == 1, attempts
    await await_stock_power(fixture, actor, updated, client)
    published = client.last_game.get(native_stock_switch.KEY, {}).get(actor)
    host_state = client.gameplay.get(native_stock_switch.KEY, {}).get("switches", {}).get(actor)
    runtime.write_json(shared / f"a-stock-{label}-pressed.json", {
        **identity, "actor": actor, "state": updated, "native_guest_state": published, "host_state": host_state,
        "reply_recovered": recovered.is_set(), "report_attempts": attempts,
    })
    if test.get("verify_media") and updated:
        selection = await message(shared / f"b-stock-{label}-media-selected.json",
                                  lambda row: quick_slot_match(identity, row), timeout=16)
        matched = await await_stock_media(fixture, actor, selection["media"])
        runtime.write_json(shared / f"a-stock-{label}-media-matched.json", {**identity, "media": matched})
    await message(shared / f"b-stock-{label}-restored.json", lambda row: quick_slot_match(identity, row), timeout=16)
    await await_stock_power(fixture, actor, test["state"], client)
    if test.get("verify_media") and test["state"]:
        selection = await message(shared / f"b-stock-{label}-media-selected.json",
                                  lambda row: quick_slot_match(identity, row), timeout=16)
        matched = await await_stock_media(fixture, actor, selection["media"])
        runtime.write_json(shared / f"a-stock-{label}-media-matched.json", {**identity, "media": matched})
    assert fingerprint(client.bridge.process.profile) == initial
    runtime.write_json(shared / f"a-stock-{label}-applied.json", {**identity, "actor": actor})


async def prove_host_power(shared, fixture, engine, host, identity, checkpoint, *, label="power", actor=None):
    initial = fingerprint(engine.profile, engine.session_directory)
    revision = checkpoint(engine)["revision"]
    if actor is None:
        actor = (await fixture.action(26)).decode("ascii")
    assert native_stock_switch.actor_package(actor) == identity["map"], actor
    stock = await fixture.action(28, actor)
    assert stock in (b"power\t0\tnone", b"power\t1\tnone"), stock
    state = stock.split(b"\t")[1] == b"1"
    verify_media = label in ("power", "warehouse-radio")
    runtime.write_json(shared / f"b-stock-{label}-placed.json",
                       {**identity, "actor": actor, "state": state, "verify_media": verify_media})
    changed = await message(shared / f"a-stock-{label}-pressed.json", lambda row: quick_slot_match(identity, row), timeout=20)
    assert changed["actor"] == actor and changed["state"] is not state, changed
    if label == "power":
        assert changed["reply_recovered"] and len(changed["report_attempts"]) == 3, changed
    await await_stock_power(fixture, actor, changed["state"])
    if verify_media and changed["state"]:
        selection = await await_stock_media(fixture, actor)
        runtime.write_json(shared / f"b-stock-{label}-media-selected.json", {**identity, "media": selection})
        matched = await message(shared / f"a-stock-{label}-media-matched.json",
                                lambda row: quick_slot_match(identity, row), timeout=18)
        assert matched["media"] == selection, matched
    press = await fixture.action(27, actor)
    assert press == b"stock_interact_pressed", press
    await await_stock_power(fixture, actor, state)
    runtime.write_json(shared / f"b-stock-{label}-restored.json", {**identity, "actor": actor})
    if verify_media and state:
        selection = await await_stock_media(fixture, actor)
        runtime.write_json(shared / f"b-stock-{label}-media-selected.json", {**identity, "media": selection})
        matched = await message(shared / f"a-stock-{label}-media-matched.json",
                                lambda row: quick_slot_match(identity, row), timeout=18)
        assert matched["media"] == selection, matched
    applied = await message(shared / f"a-stock-{label}-applied.json", lambda row: quick_slot_match(identity, row), timeout=12)
    assert applied["actor"] == actor
    assert fingerprint(engine.profile, engine.session_directory) == initial and checkpoint(engine)["revision"] == revision
    runtime.write_json(shared / f"b-stock-{label}-proof.json", {
        **applied, "verified": True, "checkpoint_unchanged": True, "initially_powered": state,
    })


async def read_gas_lamps(fixture, expected=None):
    latest = {}

    async def settled():
        for actor in OBSERVATORY_GAS_LAMPS:
            latest[actor] = (await fixture.action(28, actor)).decode("ascii")
        states = tuple(latest[actor] for actor in OBSERVATORY_GAS_LAMPS)
        valid = {f"power\t{state}\tintact\tlight\t{state}" for state in (0, 1)}
        if set(states) <= valid:
            lights = tuple(state.endswith("\t1") for state in states)
            if expected is None or lights == expected:
                return lights
        return None

    try:
        async with asyncio.timeout(7):
            while (lights := await settled()) is None:
                await asyncio.sleep(.08)
            return lights
    except TimeoutError as error:
        raise AssertionError(f"Expected both gas lamp power and light states {expected}. Last exact reads {latest}") from error


async def read_gas_lamp_glass(fixture):
    rows = [await fixture.action(28, f"glass-layout@{actor}") for actor in OBSERVATORY_GAS_LAMPS]
    assert all(row.startswith(b"stock-gas-glass|") for row in rows), rows
    return rows


async def prove_host_gas_lamps(shared, fixture, engine, identity, checkpoint):
    initial = fingerprint(engine.profile, engine.session_directory)
    revision = checkpoint(engine)["revision"]
    baseline = expected = await read_gas_lamps(fixture)
    runtime.write_json(shared / "b-gas-lamps-0.json", {**identity, "lights": expected})

    for index in range(1, 5):
        last = await message(shared / f"a-gas-lamps-{index - 1}.json",
                             lambda row: quick_slot_match(identity, row), timeout=10)
        assert tuple(last["lights"]) == expected, last
        target = (index - 1) // 2
        actor = OBSERVATORY_GAS_LAMPS[target]
        result = await fixture.action(STOCK_GAS_LAMP_ACTION, actor)
        assert result == b"stock_gas_lamp_interaction_invoked", (actor, result)
        expected = tuple(not state if index % 2 and lamp == target else state for lamp, state in enumerate(baseline))
        assert await read_gas_lamps(fixture, expected) == expected
        runtime.write_json(shared / f"b-gas-lamps-{index}.json", {**identity, "actor": actor, "lights": expected})

    last = await message(shared / "a-gas-lamps-4.json", lambda row: quick_slot_match(identity, row), timeout=10)
    assert tuple(last["lights"]) == baseline
    restored = (False, False)
    for actor, powered in zip(OBSERVATORY_GAS_LAMPS, baseline, strict=True):
        if powered:
            assert await fixture.action(STOCK_GAS_LAMP_ACTION, actor) == b"stock_gas_lamp_interaction_invoked"
    assert await read_gas_lamps(fixture, restored) == restored
    runtime.write_json(shared / "b-gas-lamps-unlit.json", identity)
    await message(shared / "a-gas-lamps-unlit.json", lambda row: quick_slot_match(identity, row), timeout=12)
    original_glass = await read_gas_lamp_glass(fixture)
    for actor in OBSERVATORY_GAS_LAMPS:
        assert await fixture.action(STOCK_GAS_LAMP_ACTION, f"remember-glass@{actor}") == b"stock_gas_glass_remembered"
        assert await fixture.action(STOCK_GAS_LAMP_ACTION, f"break@{actor}") == b"stock_gas_lamp_break_invoked"
    await prove_broken_gas_lamps(fixture)
    runtime.write_json(shared / "b-gas-lamps-break.json", identity)
    await message(shared / "a-gas-lamps-break.json", lambda row: quick_slot_match(identity, row), timeout=12)
    for actor in OBSERVATORY_GAS_LAMPS:
        assert await fixture.action(STOCK_GAS_LAMP_ACTION, f"restore-glass@{actor}") == b"stock_gas_glass_restored"
    assert await read_gas_lamps(fixture, restored) == restored
    current_glass = await read_gas_lamp_glass(fixture)
    # The fixture reuses the host actor after its stock break. A reloaded actor
    # would own a new collision body, so compare the simulated host's material.
    assert [row.rsplit(b"|", 3)[0] for row in current_glass] == [
        row.rsplit(b"|", 3)[0] for row in original_glass
    ], (original_glass, current_glass)
    runtime.write_json(shared / "b-gas-lamps-restored.json", {**identity, "lights": restored})
    await message(shared / "a-gas-lamps-restored.json", lambda row: quick_slot_match(identity, row), timeout=16)
    assert fingerprint(engine.profile, engine.session_directory) == initial and checkpoint(engine)["revision"] == revision


async def prove_guest_gas_lamps(shared, fixture, client, identity):
    initial = fingerprint(client.bridge.process.profile)
    for index in range(5):
        step = await message(shared / f"b-gas-lamps-{index}.json",
                             lambda row: quick_slot_match(identity, row), timeout=12)
        lights = await read_gas_lamps(fixture, tuple(step["lights"]))
        if index == 4:
            assert fingerprint(client.bridge.process.profile) == initial
        runtime.write_json(shared / f"a-gas-lamps-{index}.json", {**identity, "lights": lights})
    await message(shared / "b-gas-lamps-unlit.json", lambda row: quick_slot_match(identity, row), timeout=12)
    await read_gas_lamps(fixture, (False, False))
    original_glass = await read_gas_lamp_glass(fixture)
    runtime.write_json(shared / "a-gas-lamps-unlit.json", identity)
    await message(shared / "b-gas-lamps-break.json", lambda row: quick_slot_match(identity, row), timeout=12)
    await prove_broken_gas_lamps(fixture)
    assert fingerprint(client.bridge.process.profile) == initial
    runtime.write_json(shared / "a-gas-lamps-break.json", identity)
    restored = await message(shared / "b-gas-lamps-restored.json",
                             lambda row: quick_slot_match(identity, row), timeout=12)
    lights = await read_gas_lamps(fixture, tuple(restored["lights"]))
    current_glass = await read_gas_lamp_glass(fixture)
    assert current_glass == original_glass, (original_glass, current_glass)
    assert fingerprint(client.bridge.process.profile) == initial
    runtime.write_json(shared / "a-gas-lamps-restored.json", {**identity, "lights": lights, "verified": True})


async def streamed_lamp_command(fixture, action, expected):
    async with asyncio.timeout(24):
        while (result := await fixture.action(212, f"streamed-lamp-{action}")) == b"stock-streamed-lamp-waiting":
            await asyncio.sleep(.1)
    assert result.startswith(f"stock-streamed-lamp-{expected}".encode("ascii")), result
    return result


async def streamed_lamp_actors(fixture):
    ready = await streamed_lamp_command(fixture, "ready", "ready\t")
    _, level = ready.decode("ascii").split("\t")
    return [f"Prop_GassLight_{kind}_C {level}.Prop_GassLight_{kind}_C_1" for kind in ("01", "02")]


async def observe_streamed_lamp(fixture, actor, powered):
    raw = await await_stock_power(fixture, actor, powered)
    assert raw == f"power\t{int(powered)}\tintact\tlight\t{int(powered)}".encode("ascii"), raw


async def prove_host_streamed_lamp_reports(shared, fixture, engine, host, identity, checkpoint):
    match = lambda row: quick_slot_match(identity, row)
    baseline = fingerprint(engine.profile, engine.session_directory), checkpoint(engine)["revision"]
    await streamed_lamp_command(fixture, "load", "loading")
    try:
        lamps = await streamed_lamp_actors(fixture)
        initial = dict(zip(lamps, (True, False), strict=True))
        for actor, powered in initial.items():
            state = await fixture.action(28, actor)
            if not state.startswith(f"power\t{int(powered)}\t".encode("ascii")):
                assert await fixture.action(STOCK_GAS_LAMP_ACTION, actor) == b"stock_gas_lamp_interaction_invoked"
            await observe_streamed_lamp(fixture, actor, powered)

        def observed(key, expected):
            rows = host.last_game.get(key, {})
            if all(rows.get(actor, {}).get("powered") is power and rows[actor].get("lamp") == "intact"
                   for actor, power in expected.items()):
                return {actor: rows[actor] for actor in lamps}

        original = await wait_for(lambda: observed(native_stock_switch.KEY, initial), "original lamps", timeout=14)
        await streamed_lamp_command(fixture, "sleep", "sleeping")
        await streamed_lamp_command(fixture, "asleep", "asleep")
        saved = await wait_for(lambda: observed(native_stock_switch.RETAINED, initial), "retained lamps", timeout=14)
        assert saved == original
        runtime.write_json(shared / "b-lamp-reports-asleep.json", {**identity, "rows": saved})
        desired = {actor: not powered for actor, powered in initial.items()}
        reports = await message(shared / "a-lamp-reports-sent.json", match, timeout=55)
        retained = await wait_for(lambda: observed(native_stock_switch.RETAINED, desired), "guest lamp reports", timeout=14)
        assert reports["rows"] == retained and all(actor not in host.last_game.get(native_stock_switch.KEY, {}) for actor in lamps)
        await streamed_lamp_command(fixture, "asleep", "asleep")
        await streamed_lamp_command(fixture, "wake", "waking")
        assert await streamed_lamp_actors(fixture) == lamps
        for actor, powered in desired.items():
            await observe_streamed_lamp(fixture, actor, powered)
        restored = await wait_for(lambda: observed(native_stock_switch.KEY, desired), "stock restored lamps", timeout=14)
        assert all(restored[actor][native_stock_switch.OBSERVED] >= retained[actor][native_stock_switch.OBSERVED]
                   > original[actor][native_stock_switch.OBSERVED] for actor in lamps)
        runtime.write_json(shared / "b-lamp-reports-restored.json", {**identity, "rows": restored})
        await message(shared / "a-lamp-reports-restored.json", match, timeout=20)
        assert baseline == (fingerprint(engine.profile, engine.session_directory), checkpoint(engine)["revision"])
        runtime.write_json(shared / "b-lamp-reports-proof.json", {
            **identity, "original": original, "retained_guest_outcomes": retained, "restored": restored,
            "checkpoint_unchanged": True, "verified": True,
        })
    finally:
        await streamed_lamp_command(fixture, "unload", "unloading")


async def prove_guest_streamed_lamp_reports(shared, fixture, client, identity):
    match = lambda row: quick_slot_match(identity, row)
    baseline = fingerprint(client.bridge.process.profile)
    original = (await message(shared / "b-lamp-reports-asleep.json", match, timeout=56))["rows"]
    await streamed_lamp_command(fixture, "load", "loading")
    try:
        assert set(await streamed_lamp_actors(fixture)) == original.keys()
        for actor, row in original.items():
            await observe_streamed_lamp(fixture, actor, row["powered"])
        desired = {actor: not row["powered"] for actor, row in original.items()}
        for actor, powered in desired.items():
            pressed = await fixture.action(27, actor)
            assert pressed == b"stock_interact_pressed", (actor, pressed)
            await observe_streamed_lamp(fixture, actor, powered)

        def received():
            rows = client.gameplay.get(native_stock_switch.KEY, {}).get("switches", {})
            if all(rows.get(actor, {}).get("powered") is power and rows[actor][native_stock_switch.OBSERVED]
                   > original[actor][native_stock_switch.OBSERVED] for actor, power in desired.items()):
                return {actor: rows[actor] for actor in original}

        rows = await wait_for(received, "confirmed guest lamp outcomes", timeout=14)
        runtime.write_json(shared / "a-lamp-reports-sent.json", {**identity, "rows": rows})
        restored = (await message(shared / "b-lamp-reports-restored.json", match, timeout=42))["rows"]
        assert all(restored[actor]["powered"] is power for actor, power in desired.items())
        for actor, powered in desired.items():
            await observe_streamed_lamp(fixture, actor, powered)
        assert baseline == fingerprint(client.bridge.process.profile)
        runtime.write_json(shared / "a-lamp-reports-restored.json", {**identity, "rows": restored})
    finally:
        await streamed_lamp_command(fixture, "unload", "unloading")


async def prove_host_lamp_retirement(shared, fixture, engine, host, identity, checkpoint):
    before = fingerprint(engine.profile, engine.session_directory)
    revision = checkpoint(engine)["revision"]
    control, lamp = OBSERVATORY_GAS_LAMPS
    matches = lambda row: quick_slot_match(identity, row)
    baseline = await fixture.action(28, control)
    assert baseline.startswith(b"power\t") and b"\tintact\t" in baseline, baseline
    await message(shared / "a-lamp-render-ready.json", matches, timeout=16)
    assert await fixture.action(STOCK_GAS_LAMP_ACTION, f"remove@{lamp}") == b"stock_gas_lamp_removal_invoked"
    await wait_for(lambda: host.last_game.get(native_stock_switch.KEY, {}).get(lamp, {}).get("lamp") == "removed",
                   "the host's removed lamp observation", timeout=8)
    runtime.write_json(shared / "b-lamp-removed.json", {**identity, "control": baseline.decode("ascii")})
    guest = await message(shared / "a-lamp-retirement.json", matches, timeout=14)
    assert guest["readback"] in ("stock-lamp-absent", "stock-lamp-render\tfalse\tfalse\ttrue",
                                  "stock-lamp-render\tfalse\tfalse\tfalse"), guest
    assert await fixture.action(28, control) == baseline
    assert fingerprint(engine.profile, engine.session_directory) == before and checkpoint(engine)["revision"] == revision


async def prove_guest_lamp_retirement(shared, fixture, client, identity):
    before = fingerprint(client.bridge.process.profile)
    control, lamp = OBSERVATORY_GAS_LAMPS
    assert await fixture.action(28, f"frame-lamp@{lamp}") == b"stock-lamp-framed"

    async def read_until(accepted, timeout):
        readback = None
        try:
            async with asyncio.timeout(timeout):
                while True:
                    readback = await fixture.action(28, f"sample-lamp@{lamp}")
                    if any(readback.startswith(prefix) for prefix in accepted):
                        return readback
                    await asyncio.sleep(.12)
        except TimeoutError as error:
            host = client.gameplay.get(native_stock_switch.KEY, {}).get("switches", {}).get(lamp)
            applied = client.last_game.get(native_stock_switch.KEY, {}).get(lamp)
            raise AssertionError(f"Expected {accepted!r}; lamp readback {readback!r}; host {host!r}; applied {applied!r}") from error

    baseline = await read_until((b"stock-lamp-render\ttrue\ttrue\tfalse",
                                 b"stock-lamp-render\ttrue\tfalse\tfalse"), 6)
    runtime.write_json(shared / "a-lamp-render-ready.json", {**identity, "readback": baseline.decode("ascii")})
    report = await message(shared / "b-lamp-removed.json", lambda row: quick_slot_match(identity, row), timeout=10)
    readback = await read_until((b"stock-lamp-absent", b"stock-lamp-render\tfalse\tfalse\t"), 9)
    assert await fixture.action(28, control) == report["control"].encode("ascii")
    assert fingerprint(client.bridge.process.profile) == before
    runtime.write_json(shared / "a-lamp-retirement.json", {**identity, "readback": readback.decode("ascii")})


async def prove_broken_gas_lamps(fixture):
    expected = b"power\t0\tbroken\tglass\t0"
    async with asyncio.timeout(8):
        while True:
            states = [await fixture.action(28, actor) for actor in OBSERVATORY_GAS_LAMPS]
            if states == [expected] * len(OBSERVATORY_GAS_LAMPS):
                return
            await asyncio.sleep(.08)


async def prove_remote_avatar(shared, fixture, worker, identity, side, pid):
    def local():
        row = resident_avatar.local_row(worker.last_game)
        return resident_avatar.decode_row(row) if row else None

    own, _ = await wait_for(local, f"the {side} stock appearance and PlayerState ID", timeout=8)
    runtime.write_json(shared / f"{side}-avatar-owner.json", {**identity, "owner": own, "observer_pid": pid})
    other = "b" if side == "a" else "a"
    advertised = await message(shared / f"{other}-avatar-owner.json", lambda row: quick_slot_match(identity, row))
    target = advertised["owner"]
    assert own != target and advertised["observer_pid"] != pid, advertised
    latest = ""
    detached = ""
    previous = ""
    revealed = False
    try:
        async with asyncio.timeout(9):
            while True:
                latest = (await fixture.action(STOCK_AVATAR_READ_ACTION, str(target))).decode("ascii")
                if latest.startswith("avatar\t"):
                    (_, player, pawn, pawn_visible, body_visible, owns_body, head_visible, attached,
                     neck_distance, head_radius, tail, stock_visible) = latest.split("\t")
                    assert player == str(target) and named_actor(OBSERVATORY, pawn, "Player_FP_C"), latest
                    aligned = (head_visible == attached == "true" and 1 <= float(head_radius) <= 75
                               and 0 <= float(neck_distance) <= float(head_radius) + 25)
                    if pawn_visible == body_visible == owns_body == "true" and aligned and stock_visible == "false":
                        if not revealed:
                            outcome = await fixture.action(STOCK_AVATAR_READ_ACTION, f"show-stock@{target}")
                            assert outcome == b"stock-avatar-replica-revealed", outcome
                            revealed = True
                            continue
                        if detached:
                            assert previous.split("\t")[2] == pawn, latest
                            if detached == "stock-avatar-head-detached" or tail == "true":
                                await prove_avatar_roster_sample(shared, worker, identity, side, own, target)
                                return
                        else:
                            previous = latest
                            detached = (await fixture.action(STOCK_AVATAR_READ_ACTION, f"detach@{target}")).decode("ascii")
                            assert detached == ("stock-avatar-head-and-tail-detached" if tail == "true"
                                                else "stock-avatar-head-detached"), detached
                await asyncio.sleep(.05)
    except TimeoutError as error:
        raise AssertionError(f"The {side} observer never saw the exact visible remote avatar. Last read {latest}") from error
    finally:
        runtime.write_json(shared / f"{side}-avatar-view.json", {
            **identity, "owner": target, "observer_pid": pid, "native_view": latest,
            "detached": detached, "initial_view": previous,
        })


async def prove_avatar_roster_sample(shared, worker, identity, side, own, target):
    matches = lambda row: quick_slot_match(identity, row)
    if side == "a":
        partial = await message(shared / "b-avatar-partial-roster.json", matches, timeout=8)
        sent = worker.last_avatar_sent
        assert sent and resident_avatar.decode_row(sent[1])[0] == own, sent
        reply = await worker.transport.request({"action": "snapshot", "zone_epoch": identity["visit"]}, timeout=4)
        rows = resident_avatar.guest_rows(reply["gameplay"].get(resident_avatar.FRAME),
                                          identity["map"], identity["visit"])
        assert reply["ok"] and rows == (partial["host_look"],) and worker.last_avatar_sent == sent, reply.keys()
        assert resident_avatar.decode_row(rows[0])[0] == target, rows
        runtime.write_json(shared / "a-avatar-partial-roster.json", {**identity, "host_look": rows[0]})
        return

    character = identity["character"]
    source_rows = worker.avatar_looks.source_rows

    def current_looks():
        rows = source_rows(worker)
        return rows if None in rows and character in rows else None

    baseline = await wait_for(current_looks, "both acknowledged stock appearances", timeout=5)

    def partial_sample(host, *, recipients=None):
        members = dict(host.native_recipients() if recipients is None else recipients)
        members.pop(character, None)
        game = {key: value for key, value in host.last_game.items() if key != resident_avatar.LOCAL}
        with patch.object(host, "last_game", game):
            return source_rows(host, recipients=members)

    with patch.object(worker.avatar_looks, "source_rows", partial_sample):
        runtime.write_json(shared / "b-avatar-partial-roster.json", {**identity, "host_look": baseline[None]})
        proof = await message(shared / "a-avatar-partial-roster.json", matches, timeout=8)
        assert proof["host_look"] == baseline[None], proof
    restored = source_rows(worker)
    assert restored[character] == baseline[character], restored
    runtime.write_json(shared / "b-avatar-roster-restored.json", {**identity, "guest_look": restored[character]})


async def prove_personal_time_shift(fixture):
    result = await fixture.action(174)
    fields = result.split(b"\t")
    assert len(fields) == 6 and fields[0] == b"stock-time-shift", result
    during, after, normal, boosted, reset = map(float, fields[1:])
    assert abs(during - 1) < .001 and abs(after - 1) < .001 and boosted > normal > 0 and abs(reset - 4000) < .01, result
    return {"dilation_during": during, "dilation_after": after, "acceleration_before": normal,
            "acceleration_during": boosted, "acceleration_after": reset}


async def prove_guest_personal_use(shared, fixture, client, identity):
    before = fingerprint(client.bridge.process.profile)
    seed = await message(shared / "b-stock-use-seed.json", lambda row: quick_slot_match(identity, row), timeout=12)
    guid = seed["guid"]
    blueprint = seed["blueprint"]
    seeded = await fixture.action(23, guid)
    assert seeded == b"stock_personal_use_seeded", seeded
    assert await fixture.action(30, blueprint) == b"stock_blueprint_read_seeded"
    assert await fixture.action(18) == b"stock_inventory_tab_invoked"
    await wait_for(lambda: bool(client.last_game.get("native_inventory_view")), "stock backpack cards", timeout=6)
    recipe = await fixture.action(31, blueprint)
    recipe_fields = recipe.split(b"\t")
    assert len(recipe_fields) == 3 and recipe_fields[:2] == [b"stock-blueprint-read", blueprint.encode("ascii")], recipe
    recipe_index = int(recipe_fields[2])
    assert recipe_index >= 0, recipe
    baseline = time.time()
    stock = await fixture.action(24, guid)
    fields = stock.split(b"\t")
    assert fields[:2] == [b"stock-personal-use", guid.encode("ascii")], stock
    _, _, start, finish, remaining = fields
    assert float(finish) - float(start) > 1 and int(remaining) == 0, stock
    outcome = await wait_for(lambda: next((row for row in worker_events(client.control, since=baseline)
                                            if row.get("event", "").startswith("native_personal_consumable_")), None),
                             "personal use settlement from the native guest worker", timeout=10)
    assert outcome["event"] == "native_personal_consumable_relayed", outcome
    menu = await fixture.action(20)
    if menu.startswith(b"stock-inventory\topen\t"):
        assert await fixture.action(19) == b"stock_inventory_tab_invoked"
    else:
        assert menu == b"stock-inventory\tclosed\t0", menu
    time_shift = await prove_personal_time_shift(fixture)
    assert fingerprint(client.bridge.process.profile) == before
    runtime.write_json(shared / "a-stock-use-applied.json", {
        **identity, "guid": guid, "food_before": float(start), "food_after": float(finish),
        "entry": "avatar-drag",
        "operation_id": outcome["operation_id"], "blueprint": blueprint, "recipe": recipe_index,
        "blueprint_entry": "avatar-drag",
        "guest_time_shift": time_shift,
    })


async def prove_host_personal_use(shared, fixture, engine, host, identity, character, pawn, checkpoint):
    before = fingerprint(engine.profile, engine.session_directory)
    revision = checkpoint(engine)["revision"]
    guid = uuid.uuid4().hex.upper()
    blueprint = uuid.uuid4().hex.upper()
    witness = quick_slot_arguments(host, character, pawn, guid)
    seeded = await fixture.action(23, witness)
    assert seeded == b"stock_personal_use_seeded", seeded
    blueprint_witness = quick_slot_arguments(host, character, pawn, blueprint)
    assert await fixture.action(30, blueprint_witness) == b"stock_blueprint_read_seeded"
    runtime.write_json(shared / "b-stock-use-seed.json", {**identity, "guid": guid, "blueprint": blueprint})
    guest = await message(shared / "a-stock-use-applied.json", lambda row: quick_slot_match(identity, row), timeout=27)
    assert guest["guid"] == guid and guest["blueprint"] == blueprint and guest["entry"] == "avatar-drag"
    assert guest["blueprint_entry"] == "avatar-drag"
    body = await engine.bridge.capture_guest_inventory(
        host.control.generation, host.zone_epoch, OBSERVATORY, character, pawn)
    rows = {parts[3]: parts for line in body.splitlines() if (parts := line.split(b"\t", 5))[0] == b"item"}
    assert guid.encode("ascii") not in rows
    retained = rows.get(blueprint.encode("ascii"))
    assert retained and retained[1] == b"backpack" and retained[4].endswith(b".BluePrint_HomeBrewMed_C"), retained
    vitals = await fixture.action(25, witness)
    tag, sep, value = vitals.partition(b"\t")
    assert tag == b"stock-personal-vitals" and sep and float(value) > 61.0, vitals
    time_shift = await prove_personal_time_shift(fixture)
    assert checkpoint(engine)["revision"] == revision and fingerprint(engine.profile, engine.session_directory) == before
    runtime.write_json(shared / "b-stock-use-proof.json", {
        **guest, "host_food_after": float(value), "host_time_shift": time_shift,
        "verified": True, "checkpoint_unchanged": True,
    })


async def prove_guest_lab_terminal(shared, fixture, identity):
    result = await fixture.action(240)
    assert result == b"stock_lab_terminal_fixture_command_acknowledged", result
    power = await fixture.action(241)
    assert power == b"stock-lab-terminal-power\t0", power
    await message(shared / "b-stock-lab-terminal-off.json",
                  lambda row: quick_slot_match(identity, row) and row["powered"] is False, timeout=14)
    result = await fixture.action(242)
    assert result == b"stock_lab_terminal_fixture_command_acknowledged", result
    power = await fixture.action(241)
    assert power == b"stock-lab-terminal-power\t1", power
    runtime.write_json(shared / "a-stock-lab-terminal-proof.json", {
        **identity, "actor": LAB_TERMINAL_ACTOR, "powered": True, "same_tick_commands": 2,
        "stale_power_refused": True,
    })


async def prove_host_lab_terminal(shared, fixture, host, engine, identity, checkpoint):
    def power_matches(expected):
        actual = host.last_game.get(native_stock_switch.KEY, {}).get(LAB_TERMINAL_ACTOR, {}).get("powered")
        return actual is expected

    revision = checkpoint(engine)["revision"]
    await wait_for(lambda: power_matches(False), "the guest's initial terminal power off", timeout=12)
    power = await fixture.action(241)
    assert power == b"stock-lab-terminal-power\t0", power
    runtime.write_json(shared / "b-stock-lab-terminal-off.json", {**identity, "powered": False})
    await message(shared / "a-stock-lab-terminal-proof.json",
                  lambda row: quick_slot_match(identity, row), timeout=17)
    await wait_for(lambda: power_matches(True), "the guest's latest terminal command on the host", timeout=10)
    power = await fixture.action(241)
    assert power == b"stock-lab-terminal-power\t1", power
    assert checkpoint(engine)["revision"] == revision
    runtime.write_json(shared / "b-stock-lab-terminal-proof.json", {
        **identity, "actor": LAB_TERMINAL_ACTOR, "powered": True, "previous_power": False, "checkpoint_unchanged": True,
    })


async def read_bandage_vitals(fixture, target):
    raw = await fixture.action(203, target)
    tag, health, regen = raw.split(b"\t")
    assert tag == b"stock-bandage-vitals", raw
    return float(health), float(regen)


async def reopen_stock_inventory(fixture, item):
    for _ in range(8):
        menu = await fixture.action(20)
        if menu.startswith(b"stock-inventory\topen\t"):
            return
        if menu == b"stock-inventory\tclosed\t0":
            assert await fixture.action(18) == b"stock_inventory_tab_invoked"
        # Stock item use can consume Tab while its inventory is still closing.
        await asyncio.sleep(.6)
    raise AssertionError(f"The stock inventory did not reopen for {item}: {menu!r}")


async def prove_guest_bandage(shared, fixture, client, identity):
    before = fingerprint(client.bridge.process.profile)
    match = lambda row: quick_slot_match(identity, row)
    seed = await message(shared / "b-stock-bandage-seed.json", match, timeout=12)
    guid = seed["guid"]
    assert await fixture.action(201, guid) == b"stock_bandage_seeded"
    await reopen_stock_inventory(fixture, "the Bandage")
    baseline = time.time()
    raw = await fixture.action(202, guid)
    tag, item, start, finish, remaining = raw.split(b"\t")
    assert (tag, item, remaining) == (b"stock-bandage-use", guid.encode("ascii"), b"0"), raw
    assert float(finish) > float(start), ("Stock Bandage consumed without immediate regeneration", raw)
    receipt = await wait_for(lambda: next((row for row in worker_events(client.control, since=baseline)
                                          if row.get("event", "").startswith("native_personal_consumable_")), None),
                             "the stock Bandage receipt", timeout=10)
    assert receipt["event"] == "native_personal_consumable_relayed", receipt
    runtime.write_json(shared / "a-stock-bandage-used.json", {
        **identity, "guid": guid, "regen_before": float(start), "regen_after": float(finish)})
    await message(shared / "b-stock-bandage-confirmed.json", match, timeout=12)
    health, regen = await read_bandage_vitals(fixture, guid)
    assert regen > float(start) and health >= seed["health"], (health, regen, seed)
    if (await fixture.action(20)).startswith(b"stock-inventory\topen\t"):
        assert await fixture.action(19) == b"stock_inventory_tab_invoked"
    async with asyncio.timeout(12):
        while health < seed["health"] + 1.0:
            await asyncio.sleep(.2)
            health, regen = await read_bandage_vitals(fixture, guid)
            assert regen > float(start), ("Guest regeneration buffer was reset", health, regen)
    assert fingerprint(client.bridge.process.profile) == before
    runtime.write_json(shared / "a-stock-bandage-proof.json", {**identity, "health": health, "regen": regen})


async def prove_host_bandage(shared, fixture, engine, host, identity, character, pawn, checkpoint):
    initial = fingerprint(engine.profile, engine.session_directory)
    revision = checkpoint(engine)["revision"]
    match = lambda row: quick_slot_match(identity, row)
    guid = uuid.uuid4().hex.upper()
    target = quick_slot_arguments(host, character, pawn, guid)
    assert await fixture.action(201, target) == b"stock_bandage_seeded"
    health, regen = await read_bandage_vitals(fixture, target)
    original = engine.bridge.command
    settled = recovered = None
    request = None

    async def lose_reply(action, *args, **options):
        nonlocal request, settled, recovered
        if action not in native_resident_consumable.LOCAL_COMMANDS or not args[2].startswith(guid + "|"):
            return await original(action, *args, **options)
        if action == native_resident_consumable.ACTION:
            assert request is None, "The Bandage command was submitted again"
            request = (args, options["command_id"])
            missing = await original(native_resident_consumable.RECOVER, *args, timeout=2, update_status=False)
            assert missing["status"] == "native_personal_consumable_reply_unavailable", missing
            settled = await original(action, *args, **options)
            assert settled["status"] == "applied", settled
            raise LocalCommandReplyUnavailable("private lost reply after the stock Bandage settlement")
        assert request == (args, options["command_id"])
        recovered = await original(action, *args, **options)
        return recovered

    with patch.object(engine.bridge, "command", new=lose_reply):
        runtime.write_json(shared / "b-stock-bandage-seed.json", {**identity, "guid": guid, "health": health})
        used = await message(shared / "a-stock-bandage-used.json", match, timeout=20)
    assert settled and request and recovered == settled, (settled, recovered)
    owner_pawn, owner, body, operation = request[0]
    wrong_body = await original(native_resident_consumable.RECOVER, owner_pawn, owner, body + "0", operation,
                                timeout=2, update_status=False)
    assert wrong_body["status"] == "native_personal_consumable_operation_conflict", wrong_body
    assert used["guid"] == guid and used["regen_after"] > used["regen_before"], used
    after_health, after_regen = await read_bandage_vitals(fixture, target)
    assert after_regen > regen and after_health >= health, (used, after_health, after_regen)
    body = await engine.bridge.capture_guest_inventory(host.control.generation, host.zone_epoch, OBSERVATORY, character, pawn)
    assert all(row.split(b"\t", 5)[3] != guid.encode("ascii") for row in body.splitlines() if row.startswith(b"item\t"))
    runtime.write_json(shared / "b-stock-bandage-confirmed.json", identity)
    guest = await message(shared / "a-stock-bandage-proof.json", match, timeout=16)
    healed, settled_regen = await read_bandage_vitals(fixture, target)
    async with asyncio.timeout(5):
        while healed < health + 1.0:
            await asyncio.sleep(.2)
            healed, settled_regen = await read_bandage_vitals(fixture, target)
    assert settled_regen > regen, (health, healed, regen, settled_regen)
    assert checkpoint(engine)["revision"] == revision and fingerprint(engine.profile, engine.session_directory) == initial
    runtime.write_json(shared / "b-stock-bandage-proof.json", {
        **identity, "before": used["regen_before"], "health_before": health, "host_health": healed,
        "guest_health": guest["health"], "host_regen": settled_regen, "guest_regen": guest["regen"],
        "verified": True, "checkpoint_unchanged": True})


async def prove_guest_ammo_kit(shared, fixture, client, identity):
    before = fingerprint(client.bridge.process.profile)
    seed = await message(shared / "b-stock-ammo-kit-seed.json", lambda row: quick_slot_match(identity, row), timeout=12)
    kit, ball = seed["kit"], seed["ball"]
    if seed["seed_ball"]:
        assert await fixture.action(22, ball) == b"stock_reload_reserve_seeded"
    assert await fixture.action(32, kit) == b"stock_ammo_kit_seeded"
    await reopen_stock_inventory(fixture, "the ammunition kit")
    baseline = time.time()
    stock = await fixture.action(33, kit)
    assert stock == b"stock-ammo-kit-use\t" + kit.encode("ascii"), stock
    outcome = await wait_for(lambda: next((row for row in worker_events(client.control, since=baseline)
                                            if row.get("event", "").startswith("native_container_item_use_")), None),
                             "native ammunition kit settlement", timeout=16)
    assert outcome["event"] == "native_container_item_use_relayed", outcome
    if (await fixture.action(20)).startswith(b"stock-inventory\topen\t"):
        assert await fixture.action(19) == b"stock_inventory_tab_invoked"
    assert fingerprint(client.bridge.process.profile) == before
    runtime.write_json(shared / "a-stock-ammo-kit-applied.json", {**identity, "kit": kit, "ball": ball, "outcome": outcome})


def assert_same_package_inventory(before, after):
    # A bootstrap capture also includes character vitals and the current game
    # clock. Compare the exact stored items, slot layout, stash, and XP rows.
    inventory = (b"inventory-layout\t", b"item\t", b"stash-layout\t", b"stash\t", b"stash-item\t", b"quest-xp\t")
    expected = tuple(row for row in before.splitlines() if row.startswith(inventory))
    current = tuple(row for row in after.splitlines() if row.startswith(inventory))
    assert expected and expected[0].startswith(b"inventory-layout\t") and current == expected, (
        "A package retry or refusal changed the exact inventory layout, items, stash, or XP")
    before_clock, = (int(row.split(b"\t", 3)[2]) for row in before.splitlines() if row.startswith(b"timed-effects\t2\t"))
    after_clock, = (int(row.split(b"\t", 3)[2]) for row in after.splitlines() if row.startswith(b"timed-effects\t2\t"))
    assert after_clock >= before_clock, "The host world clock moved backwards during a package check"
    return after_clock > before_clock


async def prove_host_ammo_kit(shared, fixture, engine, host, identity, character, pawn, checkpoint):
    before = fingerprint(engine.profile, engine.session_directory)
    revision = checkpoint(engine)["revision"]
    read = engine.bridge.capture_guest_inventory
    scope = host.control.generation, host.zone_epoch, OBSERVATORY, character, pawn
    ammo = b"Ammo_6_4B455DAC4579E0B5AA2B1794FFE3E788="
    existing = [parts for line in (await read(*scope)).splitlines()
                if (parts := line.split(b"\t", 5))[:2] == [b"item", b"backpack"]
                and parts[4] == NINE_MM_BALL.item_path.encode("ascii")]
    kit = uuid.uuid4().hex.upper()
    if existing:
        ball_row, = existing
        ball = ball_row[3].decode("ascii")
        ball_before = int(re.search(ammo + rb"([0-9]+)", ball_row[5])[1])
    else:
        ball, ball_before = uuid.uuid4().hex.upper(), 9
        assert await fixture.action(22, quick_slot_arguments(host, character, pawn, ball)) == b"stock_reload_reserve_seeded"
    assert await fixture.action(32, quick_slot_arguments(host, character, pawn, kit)) == b"stock_ammo_kit_seeded"
    runtime.write_json(shared / "b-stock-ammo-kit-seed.json", {**identity, "kit": kit, "ball": ball, "seed_ball": not existing})
    guest = await message(shared / "a-stock-ammo-kit-applied.json", lambda row: quick_slot_match(identity, row), timeout=24)
    assert (guest["kit"], guest["ball"]) == (kit, ball)
    sequence, operation = (guest["outcome"][key] for key in ("sequence", "operation_id"))
    _, receipts = host.guest_personal_consumables.completed[character]
    (recorded_operation, report), proof = receipts[sequence]
    assert operation == recorded_operation
    source, _, _, merged = native_resident_consumable.parse_container(report)
    assert source == kit and ball in merged, report
    received = await read(*scope)
    rows = {parts[3]: parts for line in received.splitlines()
            if (parts := line.split(b"\t", 5))[:2] == [b"item", b"backpack"]}
    assert kit.encode("ascii") not in rows
    ball_row = rows[ball.encode("ascii")]
    merged_ball, = (fields for row in report.split("|", 4)[4].split(";")
                    if (fields := row.split(","))[0] == ball)
    assert ball_row[5] == bytes.fromhex(merged_ball[4]), "The mirrored 9 mm stack differs from the stock result"
    ap, = [row for row in rows.values() if row[4] == NINE_MM_AP.item_path.encode("ascii")]
    assert ball_row[4] == NINE_MM_BALL.item_path.encode("ascii")
    assert int(re.search(ammo + rb"([0-9]+)", ball_row[5])[1]) == ball_before + 54, ball_row
    assert int(re.search(ammo + rb"([0-9]+)", ap[5])[1]) == 48, ap
    assert checkpoint(engine)["revision"] == revision and fingerprint(engine.profile, engine.session_directory) == before
    target = f"{identity['session']}@{identity['visit']}@{sequence}@{report}"
    member, = (member for member in host.members.members if member.character_id == character)
    replay = await host.guest_personal_consumables.apply(
        host, engine.bridge, member.guest_id, character, operation, target)
    assert replay == proof
    clock_advanced = assert_same_package_inventory(received, await read(*scope))
    assert checkpoint(engine)["revision"] == revision and fingerprint(engine.profile, engine.session_directory) == before
    runtime.write_json(shared / "b-stock-ammo-kit-proof.json", {
        **guest, "verified": True, "checkpoint_unchanged": True, "ball_before": ball_before, "ball_after": ball_before + 54,
        "new_ap_guid": ap[3].decode("ascii"), "new_ap_rounds": 48, "replay_unchanged": True,
        "clock_advanced_during_replay": clock_advanced,
    })


STOCK_PACKAGES = (
    (137, "/Game/Classes/Items/HyperRandom_GearBag_Starter.HyperRandom_GearBag_Starter_C"),
    (139, "/Game/Classes/Items/Package_Mail.Package_Mail_C"),
    (141, "/Game/Classes/Items/Package_Mail_Small.Package_Mail_Small_C"),
    (231, native_sealed_package.CLASS),
)


def stock_package_cases():
    return [row for row in STOCK_PACKAGES
            if row[0] != 231 or os.environ.get(STOCK_DIG_FLAG) != "1"]


async def guest_stock_package_use(shared, fixture, client, identity, seed_action, *, seeded=True):
    seed = await message(shared / f"b-stock-package-{seed_action}.json",
                         lambda row: quick_slot_match(identity, row), timeout=14)
    guid = seed["guid"]
    if seeded:
        assert await fixture.action(seed_action, guid) == b"stock_package_seeded"
    await reopen_stock_inventory(fixture, guid)
    seen = {row.get("operation_id") for row in worker_events(client.control)}
    assert await fixture.action(seed_action + 1, guid) == b"stock-package-use\t" + guid.encode("ascii")
    event = "native_sealed_package" if seed_action == 231 else "native_container_item_use"
    outcome = await wait_for(lambda: next((row for row in worker_events(client.control)
                                            if row.get("event") in (f"{event}_relayed", f"{event}_rejected")
                                            and row.get("operation_id") not in seen), None),
                             "the stock package settlement", timeout=13)
    assert outcome["event"] == f"{event}_relayed", outcome
    if (await fixture.action(20)).startswith(b"stock-inventory\topen\t"):
        assert await fixture.action(19) == b"stock_inventory_tab_invoked"
        async with asyncio.timeout(5):
            while await fixture.action(20) != b"stock-inventory\tclosed\t0":
                await asyncio.sleep(.1)
    runtime.write_json(shared / f"a-stock-package-{seed_action}.json", {**identity, "guid": guid, "outcome": outcome})
    return outcome


async def prove_guest_packages(shared, fixture, client, identity):
    before = fingerprint(client.bridge.process.profile)
    for seed_action, _ in stock_package_cases():
        await guest_stock_package_use(shared, fixture, client, identity, seed_action)
        assert fingerprint(client.bridge.process.profile) == before


def package_save_fingerprint(engine):
    # The installed headless host also mirrors earlier checkpoints to Steam Cloud.
    cloud = f"{engine.profile / 'Saved' / 'SaveGames' / steam_cloud.FOLDER}{os.sep}"
    return {path: state for path, state in fingerprint(engine.profile, engine.session_directory).items()
            if not path.startswith(cloud)}


async def prove_sealed_package_receipt(shared, engine, host, identity, member, character, pawn, scope, guid, seed_action):
    save = host.last_game["save_scope"]
    read = engine.bridge.capture_guest_inventory
    before = await read(*scope)
    missing = await engine.bridge.command(native_sealed_package.RECOVER, save, identity["map"], pawn, character,
        uuid.uuid4().hex, guid, "1", "0", timeout=4, update_status=False)
    assert missing["status"] == "guest_missing_contact_package_refused_receipt_unavailable", missing
    assert_same_package_inventory(before, await read(*scope))
    xp = {seat: state.get("quest_xp", 0) for seat, state in host.party["players"].items()}
    recipients = set(host.roles().values()) & xp.keys()
    assert {"host", character} <= recipients
    expected_xp = {seat: old + (seat in recipients) for seat, old in xp.items()}
    original = engine.bridge.command
    applied, recovered, requests = [], [], []
    missed_reads = 0

    async def lose_reply(action, *args, **options):
        nonlocal missed_reads
        if action == native_sealed_package.RECOVER and args[5] == guid:
            assert requests == [(args, options["command_id"])]
            if missed_reads < 2:
                missed_reads += 1
                raise LocalCommandReplyUnavailable("private withheld immediate package receipt")
            assert host.resident_sealed_packages.pending
        outcome = await original(action, *args, **options)
        if action == native_sealed_package.ACTION and args[5] == guid:
            assert not applied and outcome["status"] == "used", outcome
            requests.append((args, options["command_id"]))
            applied.append(outcome)
            raise LocalCommandReplyUnavailable("private lost reply after the farmhouse package opened")
        if action == native_sealed_package.RECOVER and args[5] == guid:
            recovered.append(outcome)
        return outcome

    with patch.object(engine.bridge, "command", new=lose_reply):
        runtime.write_json(shared / f"b-stock-package-{seed_action}.json", {**identity, "guid": guid})
        guest = await message(shared / f"a-stock-package-{seed_action}.json",
                              lambda row: quick_slot_match(identity, row), timeout=28)
    assert missed_reads == 2 and len(applied) == len(recovered) == 1, (missed_reads, applied, recovered)
    recovered_wallet = recovered[0].get("current_wallet", applied[0]["wallet"])
    assert {key: value for key, value in recovered[0].items() if key != "current_wallet"} == applied[0], (
        applied, recovered)
    assert host.party["economy"]["wallet"] == recovered_wallet
    _, _, _, _, operation, _, count, confirmed = requests[0][0]
    assert guest["guid"] == guid and guest["outcome"]["operation_id"] == operation
    quest = host.party["native_quests"][native_sealed_package.QUEST]
    assert confirmed == "0" and quest["step"] == -7
    assert set(quest["recipients"]) == recipients
    assert {seat: host.party["players"][seat].get("quest_xp", 0) for seat in xp} == expected_xp
    payload = await read(*scope)
    rows = {parts[3].decode("ascii"): parts[4].decode("ascii") for line in payload.splitlines()
            if (parts := line.split(b"\t", 5))[:2] == [b"item", b"backpack"]}
    assert guid not in rows and {item["class_path"].split(".")[-1] for item in applied[0]["awards"]} == {
        "Art_BrusselsSprout_C", "Art_DreamDust_C",
    }
    for item in applied[0]["awards"]:
        assert rows[item["guid"]] == item["class_path"]
    sequence = guest["outcome"]["sequence"]
    target = f"{identity['session']}@{identity['visit']}@{sequence}@{guid}|{count}|{confirmed}"
    replay = await host.resident_sealed_packages.guest(host, engine.bridge, member.guest_id, character, operation, target)
    assert replay[native_sealed_package.RESULT]["awards"] == applied[0]["awards"]
    assert {seat: host.party["players"][seat].get("quest_xp", 0) for seat in xp} == expected_xp
    clock_advanced = assert_same_package_inventory(payload, await read(*scope))
    return {"debit": guid, "operation_id": operation, "replay_unchanged": True, "read_only_recovery": True,
            "awards": applied[0]["awards"], "clock_advanced_during_replay": clock_advanced}


async def prove_host_packages(shared, fixture, engine, host, identity, character, pawn, checkpoint):
    before = package_save_fingerprint(engine)
    revision = checkpoint(engine)["revision"]
    scope = host.control.generation, host.zone_epoch, OBSERVATORY, character, pawn
    read = engine.bridge.capture_guest_inventory
    member, = (member for member in host.members.members if member.character_id == character)
    evidence = {}
    for seed_action, item_class in stock_package_cases():
        guid = uuid.uuid4().hex.upper()
        assert await fixture.action(seed_action, quick_slot_arguments(host, character, pawn, guid)) == b"stock_package_seeded"
        if item_class == native_sealed_package.CLASS:
            evidence[item_class] = await prove_sealed_package_receipt(
                shared, engine, host, identity, member, character, pawn, scope, guid, seed_action)
            assert checkpoint(engine)["revision"] == revision and package_save_fingerprint(engine) == before
            continue
        if seed_action == 137:
            original = await read(*scope)
            refused = await engine.bridge.command(native_resident_consumable.ACTION, pawn, character,
                f"mail|{guid}|{item_class}|0|-", f"op:{uuid.uuid4().hex}", timeout=4, update_status=False)
            assert refused["status"] == "native_personal_consumable_guest_mail_package_refused_exact_bag", refused
            assert_same_package_inventory(original, await read(*scope))
        runtime.write_json(shared / f"b-stock-package-{seed_action}.json", {**identity, "guid": guid})
        guest = await message(shared / f"a-stock-package-{seed_action}.json",
                              lambda row: quick_slot_match(identity, row), timeout=28)
        assert guest["guid"] == guid
        sequence, operation = (guest["outcome"][key] for key in ("sequence", "operation_id"))
        _, receipts = host.guest_personal_consumables.completed[character]
        (recorded_operation, report), proof = receipts[sequence]
        assert operation == recorded_operation
        source, reported_class, _, merged = native_resident_consumable.parse_container(report)
        assert (source, reported_class) == (guid, item_class)
        payload = await read(*scope)
        rows = {parts[3]: parts for line in payload.splitlines()
                if (parts := line.split(b"\t", 5))[:2] == [b"item", b"backpack"]}
        assert guid.encode("ascii") not in rows
        kind, _, _, _, output = report.split("|")
        if seed_action == 137:
            assert kind == "kit"
            for row in output.split(";"):
                result_guid, result_class, _, _, typed = row.split(",")
                retained = rows[result_guid.encode("ascii")]
                assert retained[4] == result_class.encode("ascii")
                assert retained[5] == bytes.fromhex(typed), ("Mirrored stock package row differs", result_guid)
        else:
            assert kind == "mail" and output == "-"
        target = f"{identity['session']}@{identity['visit']}@{sequence}@{report}"
        assert await host.guest_personal_consumables.apply(
            host, engine.bridge, member.guest_id, character, operation, target) == proof
        clock_advanced = assert_same_package_inventory(payload, await read(*scope))
        current_revision = checkpoint(engine)["revision"]
        assert current_revision == revision, (item_class, "checkpoint revision", revision, current_revision)
        current = package_save_fingerprint(engine)
        changed = sorted(os.path.basename(path) for path in before.keys() | current.keys()
                         if before.get(path) != current.get(path))
        assert not changed, (item_class, "changed save or campaign files", changed)
        evidence[item_class] = {"debit": guid, "operation_id": operation, "replay_unchanged": True,
                                "merged_stacks": len(merged), "clock_advanced_during_replay": clock_advanced}
        if seed_action == 137:
            evidence[item_class]["mail_action_refused"] = True
    runtime.write_json(shared / "b-stock-packages-proof.json", {**identity, "verified": True, "packages": evidence})


async def prove_guest_quick_slot(shared, fixture, client, identity):
    before = fingerprint(client.bridge.process.profile)
    expected = await message(shared / "b-stock-quick-slot-stage.json", lambda row: quick_slot_match(identity, row), timeout=12)
    guid = expected["guid"]
    quick_slot_row(await fixture.action(15, guid), guid, selected=False)
    source = "sidearm_input"
    if os.environ.get(STOCK_INVENTORY_FLAG) == "1":
        await prove_guest_inventory(shared, fixture, client, identity, guid)
        current = quick_slot_row(await fixture.action(17, guid), guid, selected=None)
        if current["selected"] == 1 and current["actor"].startswith("Wep_RustyPistol_C "):
            source = "stock_inventory_selection"
    if source == "sidearm_input":
        pressed = await fixture.action(16, guid)
        assert pressed == b"stock_sidearm_started", pressed
    local = {**await observe_guest_sidearm(fixture, client, identity, guid), "source": source}

    def settled():
        return next((entry for entry in worker_events(client.control)
                     if entry.get("event") == "native_guest_equipment_selected"
                     and entry.get("sequence") == local["selection_sequence"]), None)

    proof = await wait_for(settled, "the authenticated host quick-slot receipt", timeout=9)
    canonical = proof["native_guest_weapon"]
    assert (canonical["map"], canonical["pawn"], canonical["guid"], canonical["status"], canonical["stored_ammo"]) == (
        OBSERVATORY, expected["host_pawn"], guid, "equipped", 7), canonical
    assert fingerprint(client.bridge.process.profile) == before
    runtime.write_json(shared / "a-stock-quick-slot-applied.json", {**identity, "local": local, "host_receipt": canonical})


@contextmanager
def stale_first_queue_snapshot(host, character, action, matches_target):
    attempts = []
    put = host.native_requests.put_nowait

    def queue(entry):
        request = entry.request
        if (request["action"] == action and entry.identity[1] == character
                and matches_target(request["target"])):
            if not attempts:
                # Exercise the real queue refusal before it reaches the game thread.
                entry = replace(entry, visit=(*entry.visit[:-1], "previous host pawn"))
            if not attempts or request["operation_id"] == attempts[0].request["operation_id"]:
                attempts.append(entry)
        put(entry)

    with patch.object(host.native_requests, "put_nowait", queue):
        yield attempts


def retry_after_stale_snapshot(attempts):
    assert len(attempts) >= 2, "The original stock operation was not retried"
    first, *retries = attempts
    assert first.response.result() == {"ok": False, "error": "game_snapshot_unavailable"}
    assert any(retry.request == first.request and retry.response.done() and not retry.response.cancelled()
               and retry.response.result().get("ok") for retry in retries), retries
    return first.request["operation_id"]


async def prove_host_quick_slot(shared, fixture, engine, host, identity, character, pawn, checkpoint):
    before = fingerprint(engine.profile, engine.session_directory)
    revision = checkpoint(engine)["revision"]
    guid = uuid.uuid4().hex.upper()
    arguments = quick_slot_arguments(host, character, pawn, guid)
    quick_slot_row(await fixture.action(15, arguments), guid, selected=False)
    target = f"{identity['visit']}@{guid}"
    with stale_first_queue_snapshot(host, character, native_guest_weapon.SELECT_EQUIPMENT,
                                    lambda received: received == target) as attempts:
        runtime.write_json(shared / "b-stock-quick-slot-stage.json", {**identity, "guid": guid, "host_pawn": pawn})
        if os.environ.get(STOCK_INVENTORY_FLAG) == "1":
            await prove_host_inventory(shared, engine, host, identity, character, pawn, guid)
        result = await message(shared / "a-stock-quick-slot-applied.json", lambda row: quick_slot_match(identity, row),
                               timeout=23)
    retry_operation = retry_after_stale_snapshot(attempts)
    canonical = quick_slot_row(await fixture.action(17, arguments), guid)
    canonical["payload_sha256"] = await quick_slot_canonical(engine, host, character, pawn, guid, OBSERVATORY)
    assert canonical["guid"] == result["local"]["guid"]
    assert fingerprint(engine.profile, engine.session_directory) == before and checkpoint(engine)["revision"] == revision
    runtime.write_json(shared / QUICK_SLOT_RECEIPT, {**identity, "verified": True, "pid": engine.pid,
        "guest": result["local"], "host": canonical, "no_save_writes": True,
        "retried_snapshot_refusal": retry_operation})


def rounds_after_crossroads(shared):
    observed = shared / "b-stock-flayer-weapon-after.json"
    if observed.is_file():
        return runtime.read_json(observed)["rounds"]
    settled = shared / "crossroads-flayer" / "b-stock-npc-ballistic-proof.json"
    if settled.is_file():
        return runtime.read_json(settled)["rounds_after"]
    jammer = shared / "b-stock-jammer-proof.json"
    return runtime.read_json(jammer).get("rounds", 7) if jammer.is_file() else 7


def quick_slot_proof(shared):
    try:
        return runtime.read_json(shared / QUICK_SLOT_RECEIPT)
    except FileNotFoundError:
        return None


async def prove_guest_weather(shared, fixture, client, identity):
    before = fingerprint(client.bridge.process.profile)
    requested = await message(shared / "b-stock-weather-target.json", lambda row: quick_slot_match(identity, row), timeout=12)

    def projected():
        proof = client.last_game.get("native_world_view", {})
        if ((proof.get("mode"), proof.get("map"), proof.get("epoch")) ==
                ("applied", CROSSROADS, identity["visit"])
                and proof.get("save_unchanged") is True and proof.get("sun_intensity") == requested["intensity"]):
            return proof
        return None

    view = await wait_for(projected, "the changed stock Crossroads light in the guest's current visit", timeout=10)
    observed = (await fixture.action(36)).split(b"\t")
    assert len(observed) == 4 and observed[0] == b"stock-world-sample", observed
    assert float(observed[1]) == requested["intensity"], (observed, view)
    assert fingerprint(client.bridge.process.profile) == before
    runtime.write_json(shared / "a-stock-weather-applied.json", {**identity, "view": view, "light": float(observed[1])})


def assert_checkpoint_unchanged(engine, checkpoint, revision, before):
    current = checkpoint(engine)
    assert current["revision"] == revision, (revision, current["revision"])
    after = fingerprint(engine.profile, engine.session_directory)
    changed = {path for path in before.keys() | after.keys() if before.get(path) != after.get(path)}
    if not changed:
        return
    campaign = current["campaign_id"].replace("-", "")
    mirror = engine.profile / "Saved" / "SaveGames" / steam_cloud.FOLDER / f"SFCoopBackup-{campaign}.sav"
    # The worker can finish mirroring the already committed travel during a weather check.
    assert changed == {str(mirror)}, sorted(changed)
    with steam_cloud._open_backup(mirror) as archive:
        exported, slots, _ = steam_cloud._read_archive(archive, mirror, engine.profile)
        assert exported == current and all(steam_cloud._verified(archive.read(name), record)
                                           for name, record in slots.items()), revision
    return {"archive": mirror.name, "revision": revision, "verified_slots": len(slots)}


async def prove_host_weather(shared, fixture, engine, host, identity, checkpoint):
    before = fingerprint(engine.profile, engine.session_directory)
    revision = checkpoint(engine)["revision"]
    changed = (await fixture.action(37)).split(b"\t")
    assert len(changed) == 2 and changed[0] == b"stock-weather-changed", changed
    intensity = float(changed[1])
    try:
        runtime.write_json(shared / "b-stock-weather-target.json", {**identity, "intensity": intensity})
        guest = await message(shared / "a-stock-weather-applied.json", lambda row: quick_slot_match(identity, row), timeout=12)
        view = host.last_game.get("native_world_view", {})
        assert (view.get("mode"), view.get("map"), view.get("sun_intensity")) == ("sample", CROSSROADS, intensity), view
        assert guest["light"] == intensity
    finally:
        assert await fixture.action(38) == b"stock-weather-restored"
    assert_checkpoint_unchanged(engine, checkpoint, revision, before)
    runtime.write_json(shared / "b-stock-weather-proof.json", {
        **guest, "verified": True, "host_view": view, "checkpoint_unchanged": True,
    })


def weather_view(worker, identity):
    view = worker.last_game.get("native_world_view", {})
    return view if (view.get("mode"), view.get("map"), view.get("epoch")) == (
        "applied", CROSSROADS, identity["visit"]) and view.get("save_unchanged") is True else None


async def prove_guest_rain(shared, client, identity):
    before = fingerprint(client.bridge.process.profile)

    def observed(intensity):
        view = weather_view(client, identity)
        if (view and abs(view.get("rain_intensity", -1) - intensity) < .0001
                and (view.get("rain_verified") is True or intensity > 0 and view.get("rain_skipped_nullrhi") is True)):
            return view
        return None

    match = lambda row: quick_slot_match(identity, row)
    await message(shared / "b-stock-rain-wet.json", match, timeout=10)
    wet = await wait_for(lambda: observed(.55), "projected stock rain", timeout=10)
    runtime.write_json(shared / "a-stock-rain-wet.json", {**identity, "wet": wet})
    await message(shared / "b-stock-rain-dry.json", match, timeout=10)
    dry = await wait_for(lambda: observed(0), "clear rain projection", timeout=10)
    assert dry["sequence"] > wet["sequence"] and fingerprint(client.bridge.process.profile) == before
    runtime.write_json(shared / "a-stock-rain-applied.json", {**identity, "wet": wet, "dry": dry})


async def prove_host_rain(shared, fixture, engine, host, identity, checkpoint):
    before = fingerprint(engine.profile, engine.session_directory)
    revision = checkpoint(engine)["revision"]
    match = lambda row: quick_slot_match(identity, row)
    wet = await fixture.action(41)
    assert wet == b"stock-weather-rain-wet", wet
    try:
        runtime.write_json(shared / "b-stock-rain-wet.json", identity)
        guest = await message(shared / "a-stock-rain-wet.json", match, timeout=16)
        assert abs(guest["wet"]["rain_intensity"] - .55) < .0001
        assert abs(host.last_game["native_world_view"]["rain_intensity"] - .55) < .0001
        assert await fixture.action(42) == b"stock-weather-rain-dry"
        runtime.write_json(shared / "b-stock-rain-dry.json", identity)
        result = await message(shared / "a-stock-rain-applied.json", match, timeout=16)
        assert host.last_game["native_world_view"]["rain_intensity"] == result["dry"]["rain_intensity"] == 0
    finally:
        assert await fixture.action(43) == b"stock-weather-rain-restored"
    assert_checkpoint_unchanged(engine, checkpoint, revision, before)
    runtime.write_json(shared / "b-stock-rain-proof.json", {**result, "verified": True, "checkpoint_unchanged": True})


async def prove_guest_weather_cue(shared, client, identity, kind):
    before = fingerprint(client.bridge.process.profile)
    await wait_for(lambda: weather_view(client, identity), "an active native weather lease", timeout=10)
    match = lambda row: quick_slot_match(identity, row)
    count = 2 if kind == "lightning" else 1
    effects = []
    for index in range(count):
        baseline = time.time()
        runtime.write_json(shared / f"a-stock-{kind}-{index}-ready.json", identity)
        expected = await message(shared / f"b-stock-{kind}-{index}.json", match, timeout=10)
        effect = await wait_for(lambda: next((row for row in worker_events(client.control, since=baseline)
                                              if row.get("event") == f"native_weather_{kind}_played"
                                              and row.get("serial") == expected["serial"]), None),
                                f"stock {kind} playback", timeout=8)
        if kind == "lightning":
            assert effect["position"] == expected["position"] and effect.get("flash_registered") is True, effect
            assert not effects or effects[-1]["serial"] < effect["serial"]
            await wait_for(lambda: client.last_game.get(native_weather_view.LIGHTNING_FLASHES) ==
                           {"active": 0, "epoch": identity["visit"]}, "the guest flash to retire", timeout=7)
        else:
            assert effect["cue"] == 3 and effect["source"] == expected["source"], effect
        effects.append(effect)
        runtime.write_json(shared / f"a-stock-{kind}-{index}-applied.json", {**identity, "effect": effect})
    assert fingerprint(client.bridge.process.profile) == before


async def prove_host_weather_cue(shared, fixture, engine, host, identity, checkpoint, kind):
    before = fingerprint(engine.profile, engine.session_directory)
    revision = checkpoint(engine)["revision"]
    match = lambda row: quick_slot_match(identity, row)
    count = 2 if kind == "lightning" else 1
    results = []
    for index in range(count):
        await message(shared / f"a-stock-{kind}-{index}-ready.json", match, timeout=12)
        if kind == "lightning":
            key = native_weather_view.LIGHTNING
            seen = {row["serial"] for row in host.last_game.get(key, [])}
            requested = (await fixture.action(40)).split(b"\t")
            assert len(requested) == 4 and requested[0] == b"stock-weather-bolt", requested
            point = list(map(float, requested[1:]))

            def current():
                return next((row for row in host.last_game.get(key, []) if row["serial"] not in seen and
                             sum((left - right)**2 for left, right in zip(point, row["position"], strict=True)) <= 25), None)

        else:
            key = native_weather_view.KEY
            seen = {row[0] for row in host.last_game.get(key, [])}
            requested = (await fixture.action(39)).split(b"\t")
            assert len(requested) == 3 and requested[0] == b"stock-weather-siren" and requested[2] == b"3", requested
            source = requested[1].decode("ascii")

            def current():
                return next(({"serial": row[0], "source": row[1]} for row in host.last_game.get(key, [])
                             if row[0] not in seen and row[1] == source and row[2] == 3), None)

        cue = await wait_for(current, f"the observed host stock {kind}", timeout=8)
        runtime.write_json(shared / f"b-stock-{kind}-{index}.json", {**identity, **cue})
        guest = await message(shared / f"a-stock-{kind}-{index}-applied.json", match, timeout=15)
        assert guest["effect"]["serial"] == cue["serial"]
        results.append({"host": cue, "guest": guest["effect"]})
    assert_checkpoint_unchanged(engine, checkpoint, revision, before)
    runtime.write_json(shared / f"b-stock-{kind}-proof.json", {
        **identity, "verified": True, "cues": results, "checkpoint_unchanged": True,
    })


async def prove_guest_storm(shared, fixture, client, identity):
    before = fingerprint(client.bridge.process.profile)
    match = lambda row: quick_slot_match(identity, row)
    runtime.write_json(shared / "a-stock-storm-ready.json", identity)
    for name, phase, variant, _ in STORM_PHASES:
        timeout = STORM_IDLE_TIMEOUT + 3 if phase == "idle" else 20
        expected = (await message(shared / f"b-stock-storm-{name}.json", match, timeout=timeout))["storm"]

        def current():
            report = client.last_game.get(native_storm_ambience.GUEST, {})
            if (client.zone_epoch != identity["visit"]
                    or (report.get("epoch"), report.get("phase"), report.get("variant")) != (
                        identity["visit"], phase, variant)):
                return None
            if phase != "idle" and any(report.get(key) != expected.get(key)
                                       for key in ("level", "particle", "sound", "volume")):
                return None
            if name == "lightning" and report.get("particle_registered") is not True:
                return None
            if name == "pestilence" and (not report.get("fog_registered") or not report.get("fog")):
                return None
            return report

        observed = await wait_for(current, f"the stock storm projection for {name}", timeout=9)
        assert await fixture.action(47) == b"stock-storm-guest-clear"
        if name == "pestilence":
            assert observed["fog"]["material"] == expected["fog"]["material"]
            assert abs(observed["fog"]["density"] - expected["fog"]["density"]) < .03, (expected, observed)
        assert fingerprint(client.bridge.process.profile) == before, name
        runtime.write_json(shared / f"a-stock-storm-{name}-applied.json", {**identity, "storm": observed})


async def prove_host_storm(shared, fixture, engine, host, identity, checkpoint):
    before = fingerprint(engine.profile, engine.session_directory)
    revision = checkpoint(engine)["revision"]
    match = lambda row: quick_slot_match(identity, row)
    await message(shared / "a-stock-storm-ready.json", match)
    steps = []
    try:
        for name, phase, variant, action in STORM_PHASES:
            if action in (44, 45):
                assert await fixture.action(action) == b"stock-storm-active\t" + variant.encode("ascii")
            elif action == 46:
                assert await fixture.action(action) == b"stock-storm-fading"

            def observed():
                report = host.last_game.get(native_storm_ambience.KEY, {})
                if (report.get("phase"), report.get("variant")) != (phase, variant):
                    return None
                if phase == "active" and (report.get("level") != 1 or (report.get("blend") or 0) <= 0):
                    return None
                if name == "pestilence" and (report.get("fog", {}).get("density") or 0) <= 0:
                    return None
                return report

            timeout = STORM_IDLE_TIMEOUT if phase == "idle" else 16
            authority = await wait_for(observed, f"the host stock storm phase for {name}", timeout=timeout)
            runtime.write_json(shared / f"b-stock-storm-{name}.json", {**identity, "storm": authority})
            guest = await message(shared / f"a-stock-storm-{name}-applied.json", match, timeout=18)
            steps.append({"host": authority, "guest": guest["storm"]})
    finally:
        restored = await fixture.action(48)
    assert restored == b"stock-storm-host-restored", restored
    assert_checkpoint_unchanged(engine, checkpoint, revision, before)
    runtime.write_json(shared / "b-stock-storm-proof.json", {
        **identity, "verified": True, "steps": steps, "checkpoint_unchanged": True,
    })


def cook_state(raw):
    tag, own, detached, ready = raw.decode("ascii").split("\t")
    assert tag == "stock-cook-state", raw
    return tuple(map(float, own.split(","))), None if detached == "-" else tuple(map(float, detached.split(","))), float(ready)


async def prove_guest_cooked_meal(shared, fixture, client, identity):
    await message(shared / "b-stock-cooked-meal-staged.json", lambda row: quick_slot_match(identity, row), timeout=12)
    local, _, ready = cook_state(await fixture.action(56, "seed"))
    assert local[0] == 55 and local[1] == 50 and ready == 0, (local, ready)
    baseline = time.time()
    retry = {b"stock_cook_approach_not_arrived", b"zone_fixture_pause_lease_unavailable",
             b"stock_cook_fixture_health_view_not_ready"}
    health_identity = "|".join(identity[key] for key in ("session", "visit", "scope"))
    async with asyncio.timeout(8):
        while (ate := await fixture.action(55, health_identity)) in retry:
            await asyncio.sleep(.1)
    assert ate.startswith(b"stock-cook-eat\t"), ate
    _, before, after, remaining, guarded = ate.decode("ascii").split("\t")
    assert guarded == "older-health-refused", ate
    current = tuple(map(float, after.split(",")))
    assert current[0] - float(before.split(",")[0]) > 1 and float(remaining) == 0, ate

    def outcomes():
        return [row for row in worker_events(client.control, since=baseline)
                if row.get("event", "").startswith("native_guest_cooked_meal")]

    settled = await wait_for(lambda: (rows := outcomes()) and rows[0],
                             "the native guest cooking pot receipt", timeout=10)
    assert settled["event"] == "native_guest_cooked_meal", settled
    if abs(settled["cooked_meal"]["food"] - current[0]) >= .6:
        runtime.write_json(shared / "a-stock-cooked-meal-mismatch.json", {
            **identity, "seeded": local, "before": before, "after": after,
            "receipt": settled["cooked_meal"], "live_after_receipt": cook_state(await fixture.action(56))[0],
        })
        raise AssertionError((before, after, settled))
    _, empty_before, empty_after, remaining = (await fixture.action(55, "empty")).decode("ascii").split("\t")
    assert empty_before == empty_after and float(remaining) == 0, (empty_before, empty_after, remaining)
    await asyncio.sleep(.45)
    assert outcomes() == [settled]
    runtime.write_json(shared / "a-stock-cooked-meal-proof.json", {
        **identity, "verified": True, "before": before, "after": after, "local_pot_ready": float(remaining),
        "receipt": settled["cooked_meal"], "empty_noop": True, "older_health_refused": True,
    })


async def prove_host_cooked_meal(shared, fixture, host, identity, pawn, checkpoint, engine):
    revision = checkpoint(engine)["revision"]
    assert await fixture.action(54, pawn) == b"stock-cook-staged"
    initial, detached, ready = cook_state(await fixture.action(56, pawn))
    assert abs(detached[0] - 55) < .6 and ready == 0, (detached, ready)
    runtime.write_json(shared / "b-stock-cooked-meal-staged.json", identity)
    guest = await message(shared / "a-stock-cooked-meal-proof.json", lambda row: quick_slot_match(identity, row), timeout=23)
    current, remote, ready = cook_state(await fixture.action(56, pawn))
    assert abs(current[0] - initial[0]) < .6 and current[1:] == initial[1:] and ready == 0, (initial, current, ready)
    expected = guest["receipt"]
    assert abs(remote[0] - expected["food"]) < .6 and remote[1:] == (expected["fatigue"], expected["intox"]), (remote, expected)
    assert checkpoint(engine)["revision"] == revision
    runtime.write_json(shared / "b-stock-cooked-meal-proof.json", {
        **identity, "verified": True, "host_before": initial, "host_after": current,
        "detached_after": remote, "checkpoint_unchanged": True,
    })


def merchant_sample(raw, *, host=False):
    tag, *fields = raw.decode("ascii").split("\t")
    keys = ("rifles", "rounds", "reserve", "buyback", "buyback_rounds", "cash", "host_rifles") if host else (
        "menu", "cash", "offers", "rifles", "rounds", "reserve")
    assert tag == ("stock-shop-host" if host else "stock-shop-ready"), raw
    return dict(zip(keys, map(int, fields), strict=True))


async def merchant_guest_screen(fixture, client, guid):
    started = time.time()
    async with asyncio.timeout(10):
        while (row := await fixture.action(59, guid)) == b"stock_shop_fixture_waiting_for_exact_screen":
            problem = next((event for event in reversed(worker_events(client.control, since=started))
                            if event.get("event") == "native_shop_view_rejected"), None)
            assert problem is None, problem
            await asyncio.sleep(.1)
    return merchant_sample(row)


async def interrupt_menu_control(client):
    """Close the real private QUIC link briefly without changing the Unreal endpoint."""
    visit = client.stock_interaction_scope()
    binding = client.native_bound_visit_scope()
    assert visit and binding and binding[1:] == (visit[0], visit[1], visit[3])
    previous_retry = client.next_retry
    delayed = max(previous_retry, time.monotonic() + 3)
    client.next_retry = delayed
    try:
        await client.transport.disconnect()
        assert not client.transport.connected
        await asyncio.sleep(.2)
        assert client.stock_interaction_scope() is None and client.native_bound_visit_scope() == binding
    finally:
        if client.next_retry == delayed:
            client.next_retry = previous_retry


async def prove_guest_merchant(shared, fixture, client, identity):
    assert client.shop_view is not None, "The host did not advertise the native stock merchant view"
    seed = await message(shared / "b-stock-merchant-staged.json", lambda row: quick_slot_match(identity, row), timeout=14)
    guid = seed["guid"]
    assert await fixture.action(64, guid) == f"stock-shop-local-seed\t{guid}".encode("ascii")
    retry = {b"door_fixture_guest_not_at_knob", b"door_fixture_guest_input_not_ready",
             b"door_fixture_stock_input_not_ready", b"zone_fixture_pause_lease_unavailable"}
    async def press_counter():
        async with asyncio.timeout(8):
            while (pressed := await fixture.action(58)) in retry:
                await asyncio.sleep(.1)
        assert pressed == b"stock-shop-interact-pressed", pressed

    started = time.time()
    await press_counter()
    await wait_for(lambda: any(
        row.get("event") == "native_shop_view_rejected" and row.get("reason") == native_finite_shop.HOST_TRADING
        for row in worker_events(client.control, since=started)
    ), "busy acknowledgement while the host has the cash shop open", timeout=8)
    await wait_for(lambda: client.last_game.get("native_shop_view", {}).get("state") in (None, "closed"),
                   "the occupied guest cash shop to close", timeout=5)
    runtime.write_json(shared / "a-stock-merchant-busy.json", identity)
    await message(shared / "b-stock-merchant-released.json", lambda row: quick_slot_match(identity, row), timeout=12)

    received, release = asyncio.Event(), asyncio.Event()
    gameplay_action = client.gameplay_action

    async def hold_catalog(action, *arguments, **options):
        result = await gameplay_action(action, *arguments, **options)
        if action == native_finite_shop.ACTIONS[0] and not received.is_set():
            received.set()
            await release.wait()
        return result

    with patch.object(client, "gameplay_action", hold_catalog):
        try:
            await press_counter()
            await asyncio.wait_for(received.wait(), timeout=5)
            start = client.last_game["sequence"]
            assert client.last_game["native_shop_view"]["state"] == "pending"
            end = await wait_for(lambda: client.last_game["sequence"]
                                 if client.last_game["sequence"] > start else None,
                                 "main guest status advancing while the catalog is withheld", timeout=2)
        finally:
            release.set()
        before = await merchant_guest_screen(fixture, client, guid)
    assert (before["rifles"], before["rounds"]) == (1, 4) and before["offers"] > 0, before
    runtime.write_json(shared / "a-stock-merchant-reserved.json", identity)
    await message(shared / "b-stock-merchant-busy.json", lambda row: quick_slot_match(identity, row), timeout=12)
    first_event = time.time()

    def outcome(name):
        rows = worker_events(client.control, since=first_event)
        failure = next((row for row in rows if row.get("event") in ("native_shop_view_rejected",
                       "native_shop_view_unload_refused", "native_shop_view_trade_refused")), None)
        assert failure is None, failure
        return next((row for row in rows if row.get("event") == name), None)

    press = await fixture.action(60, guid)
    assert press == f"stock-shop-take-ammo-pressed\t{guid}".encode("ascii"), press
    take = await wait_for(lambda: outcome("native_shop_view_unloaded"), "the stock merchant Take Ammo receipt", timeout=12)
    emptied = await merchant_guest_screen(fixture, client, guid)
    assert (emptied["menu"], emptied["rifles"], emptied["rounds"], emptied["reserve"]) == (
        before["menu"], 1, 0, before["reserve"] + 4), emptied
    unload = take[native_inventory.TAKE_AMMO_KEY]
    assert unload["source_guid"] == guid and unload["remaining"] == 0, unload
    runtime.write_json(shared / "a-stock-merchant-unloaded.json", {**identity, "guid": guid, "ammo": unload["new_guid"]})
    await message(shared / "b-stock-merchant-unloaded.json", lambda row: quick_slot_match(identity, row), timeout=10)

    sale_started = time.monotonic_ns()
    press = await fixture.action(61, guid)
    assert press == f"stock-shop-sell-pressed\t{guid}".encode("ascii"), press
    sale = await wait_for(lambda: outcome("native_shop_view_sold"), "the same empty rifle sale", timeout=12)
    vendor = sale["native_finite_sale"]
    price = vendor["wallet_after"] - vendor["wallet_before"]
    assert price > 0 and vendor["offers"][0]["guid"] == guid and vendor["offers"][0]["ammo"] == 0, vendor
    sold = await merchant_guest_screen(fixture, client, guid)
    sale_ready_ms = (time.monotonic_ns() - sale_started) / 1e6
    assert (sold["menu"], sold["rifles"], sold["reserve"], sold["cash"]) == (
        before["menu"], 0, before["reserve"] + 4, before["cash"] + price), sold
    runtime.write_json(shared / "a-stock-merchant-sold.json", {**identity, "guid": guid, "price": price})
    await message(shared / "b-stock-merchant-sold.json", lambda row: quick_slot_match(identity, row), timeout=10)

    interrupt = runtime.read_json(shared / SELECTABLE_SETTINGS).get("interrupt_menu_control") is True
    attempts = []
    transport_request = client.transport.request

    async def lose_purchase_reply(payload, *args, **options):
        action, target = payload.get("action"), payload.get("target")
        if action != "native-finite-shop-buy" or not target.startswith(guid + "@"):
            return await transport_request(payload, *args, **options)
        attempts.append(payload["operation_id"])
        reply = await transport_request(payload, *args, **options)
        assert reply.get("ok") is True, reply
        if len(attempts) == 1:
            await interrupt_menu_control(client)
            raise link.ActionTimeout("private lost reply after the stock buyback")
        return reply

    purchase_started = time.monotonic_ns()
    with patch.object(client.transport, "request", lose_purchase_reply) if interrupt else nullcontext():
        press = await fixture.action(65, guid)
        assert press == f"stock-shop-buyback-pressed\t{guid}".encode("ascii"), press
        purchase = await wait_for(lambda: outcome("native_shop_view_purchased"), "the same exact rifle buying back", timeout=12)
    if interrupt:
        assert attempts == [purchase["operation_id"]] * 2, attempts
    receipt = purchase["native_finite_purchase"]
    paid = receipt["wallet_before"] - receipt["wallet_after"]
    assert paid > 0 and receipt["inventory_row"]["guid"] == guid, receipt
    replaced = await merchant_guest_screen(fixture, client, guid)
    purchase_ready_ms = (time.monotonic_ns() - purchase_started) / 1e6
    assert (replaced["menu"], replaced["rifles"], replaced["rounds"], replaced["reserve"], replaced["cash"]) == (
        before["menu"], 1, 0, before["reserve"] + 4, sold["cash"] - paid), replaced
    assert await fixture.action(63) == b"stock-shop-closed"
    runtime.write_json(shared / "a-stock-merchant-proof.json", {
        **identity, "verified": True, "guid": guid, "before": before, "emptied": emptied, "sold": sold, "price": price,
        "bought_back": replaced, "paid": paid,
        "status_during_catalog_wait": [start, end],
        "sale_ready_ms": sale_ready_ms, "purchase_ready_ms": purchase_ready_ms,
        "sale_catalog_in_reply": sale.get("catalog_in_reply", False),
        "purchase_catalog_in_reply": purchase.get("catalog_in_reply", False),
        "purchase_recovered_after_disconnect": bool(attempts),
    })


async def prove_host_merchant(shared, fixture, host, identity, character, pawn, checkpoint, engine):
    revision = checkpoint(engine)["revision"]
    staged = await fixture.action(57, pawn)
    assert staged.startswith(b"stock-shop-positioned\t"), staged
    _, guid, *_ = staged.decode("ascii").split("\t")
    before = merchant_sample(await fixture.action(62, guid), host=True)
    assert (before["rifles"], before["rounds"], before["buyback"], before["host_rifles"]) == (1, 4, 0, 0), before
    async def opened():
        return await fixture.action(58, "observe") == b"stock-shop-host-open"

    async def press_counter():
        retry = {b"door_fixture_guest_not_at_knob", b"door_fixture_stock_focus_missed_exact_knob",
                 b"door_fixture_stock_input_not_ready", b"zone_fixture_pause_lease_unavailable"}
        for _ in range(7):
            staged = await fixture.action(58, "stage")
            assert staged == b"stock-shop-host-staged", staged
            await asyncio.sleep(.12)
            pressed = await fixture.action(58, "open")
            if pressed not in retry:
                assert pressed == b"stock-shop-host-interact-pressed", pressed
                return
        raise AssertionError(f"The host never acquired stock counter focus: {pressed!r}")

    await press_counter()
    try:
        async with asyncio.timeout(5):
            while not await opened():
                await asyncio.sleep(.05)
        runtime.write_json(shared / "b-stock-merchant-staged.json", {**identity, "guid": guid})
        await message(shared / "a-stock-merchant-busy.json", lambda row: quick_slot_match(identity, row), timeout=18)
    finally:
        if await opened():
            assert await fixture.action(63) == b"stock-shop-closed"
    runtime.write_json(shared / "b-stock-merchant-released.json", identity)
    await message(shared / "a-stock-merchant-reserved.json", lambda row: quick_slot_match(identity, row), timeout=25)
    try:
        await press_counter()
        for _ in range(5):
            assert await fixture.action(58, "observe") == b"stock-shop-host-closed"
            await asyncio.sleep(.05)
    finally:
        if await opened():
            await fixture.action(63)
    runtime.write_json(shared / "b-stock-merchant-busy.json", identity)
    unload = await message(shared / "a-stock-merchant-unloaded.json", lambda row: quick_slot_match(identity, row), timeout=25)
    emptied = merchant_sample(await fixture.action(62, guid), host=True)
    assert (emptied["rifles"], emptied["rounds"], emptied["reserve"], emptied["cash"], emptied["buyback"]) == (
        1, 0, before["reserve"] + 4, before["cash"], 0), emptied
    body = await engine.bridge.capture_guest_inventory(
        host.control.generation, identity["visit"], OBSERVATORY, character, pawn)
    assert any(row.split(b"\t", 4)[3].decode("ascii") == unload["ammo"]
               for row in body.splitlines() if row.startswith(b"item\tbackpack\t")), unload
    runtime.write_json(shared / "b-stock-merchant-unloaded.json", {**identity, "guid": guid})

    sale = await message(shared / "a-stock-merchant-sold.json", lambda row: quick_slot_match(identity, row), timeout=22)
    sold = merchant_sample(await fixture.action(62, guid), host=True)
    assert (sold["rifles"], sold["reserve"], sold["buyback"], sold["buyback_rounds"], sold["cash"], sold["host_rifles"]) == (
        0, before["reserve"] + 4, 1, 0, before["cash"] + sale["price"], 0), sold
    runtime.write_json(shared / "b-stock-merchant-sold.json", {**identity, "guid": guid})
    guest = await message(shared / "a-stock-merchant-proof.json", lambda row: quick_slot_match(identity, row), timeout=22)
    replaced = merchant_sample(await fixture.action(62, guid), host=True)
    assert (replaced["rifles"], replaced["rounds"], replaced["reserve"], replaced["buyback"], replaced["cash"],
            replaced["host_rifles"]) == (1, 0, before["reserve"] + 4, 0, sold["cash"] - guest["paid"], 0), replaced
    assert checkpoint(engine)["revision"] == revision
    runtime.write_json(shared / "b-stock-merchant-proof.json", {
        **identity, "verified": True, "guid": guid, "before": before, "emptied": emptied,
        "sold": sold, "bought_back": replaced, "checkpoint_unchanged": True,
    })


async def prove_guest_dialogue_shop(shared, fixture, client, identity):
    assert client.shop_view is not None
    actor = native_finite_shop.CASTAWAY_ACTOR
    await message(shared / "b-stock-dialogue-shop-staged.json", lambda row: quick_slot_match(identity, row), timeout=14)
    interaction = b""
    try:
        async with asyncio.timeout(8):
            while (interaction := await fixture.action(121)) in BOARD_INTERACT_RETRY:
                await asyncio.sleep(.1)
        assert interaction == b"stock-dialogue-shop-interact", interaction
        async with asyncio.timeout(12):
            while (choice := await fixture.action(122)) in {
                    b"stock_dialogue_shop_waiting_dialogue", b"stock_dialogue_shop_waiting_response",
                    b"zone_fixture_pause_lease_unavailable"}:
                await asyncio.sleep(.1)
        assert choice == b"stock-dialogue-shop-choice", choice
        async with asyncio.timeout(12):
            while (ready := await fixture.action(124)) in {
                    b"stock_dialogue_shop_waiting_screen", b"stock_dialogue_shop_waiting_stock",
                    b"zone_fixture_pause_lease_unavailable"}:
                await asyncio.sleep(.1)
        header, *quotes = ready.decode("utf-8").splitlines()
        tag, *values = header.split("\t")
        assert tag == "stock-dialogue-shop-ready" and len(values) == 6, ready
        sequence, area, local_pawn, merchant, wallet, count = values
        assert (client.host_session, client.zone_epoch, area, local_pawn, merchant) == (
            identity["session"], identity["visit"], OBSERVATORY, identity["pawn"], actor), ready
        assert int(sequence) > 0 and 0 <= int(wallet) <= native_finite_shop.MAX_PRICE, ready
        offers = {}
        for quote in quotes:
            guid, price = quote.split("\t")
            assert re.fullmatch(r"[0-9A-F]{32}", guid) and guid not in offers, quote
            assert 0 <= int(price) <= native_finite_shop.MAX_PRICE, quote
            offers[guid] = int(price)
        assert 0 < int(count) == len(offers) <= 128, ready
        runtime.write_json(shared / "a-stock-dialogue-shop-proof.json", {
            **identity, "verified": True, "actor": actor, "sequence": int(sequence), "wallet": int(wallet),
            "offers": sorted(offers.items()),
        })
    finally:
        if interaction == b"stock-dialogue-shop-interact":
            async with asyncio.timeout(5):
                while (closed := await fixture.action(123)) in {
                        b"stock_dialogue_shop_waiting_close", b"zone_fixture_pause_lease_unavailable"}:
                    await asyncio.sleep(.1)
            assert closed == b"stock-dialogue-shop-closed", closed


async def prove_host_dialogue_shop(shared, fixture, engine, identity, pawn, checkpoint):
    before = fingerprint(engine.profile, engine.session_directory)
    revision = checkpoint(engine)["revision"]
    position = (await fixture.action(120, pawn)).decode("utf-8")
    tag, *pose, direct, distance, reach = position.split("\t")
    assert tag == "stock-dialogue-shop-staged" and len(pose) == 3 and direct == "false", position
    assert float(distance) > float(reach) > 0, position
    runtime.write_json(shared / "b-stock-dialogue-shop-staged.json", identity)
    guest = await message(shared / "a-stock-dialogue-shop-proof.json", lambda row: quick_slot_match(identity, row), timeout=36)
    actor = native_finite_shop.CASTAWAY_ACTOR
    report = await engine.bridge.command("native-finite-shop-list", pawn, actor, timeout=5)
    listing = native_finite_shop.matching_report(report, OBSERVATORY, pawn, "listed", guest=True, merchant=actor,
                                                resident=True)
    assert guest["actor"] == actor and guest["wallet"] == listing["wallet_after"] == listing["wallet_before"], guest
    assert guest["offers"] == sorted([row["guid"], row["price"]] for row in listing["offers"]), listing
    assert_checkpoint_unchanged(engine, checkpoint, revision, before)
    runtime.write_json(shared / "b-stock-dialogue-shop-proof.json", {
        **guest, "checkpoint_unchanged": True, "direct_reach": False, "distance": float(distance), "range": float(reach),
    })


async def open_stock_board(fixture, client, identity, *, after=0):
    async with asyncio.timeout(8):
        while (interaction := await fixture.action(49)) in BOARD_INTERACT_RETRY:
            await asyncio.sleep(.1)
    assert interaction.startswith(b"stock-board-interact\t"), interaction

    def visible():
        menu = client.last_game.get(native_board_contract.MENU_KEY, {})
        if ((menu.get("map"), menu.get("pawn"), menu.get("state")) == (OBSERVATORY, identity["pawn"], "visible")
                and menu["open"] > after):
            return menu
        error = next((row for row in reversed(worker_events(client.control))
                      if row.get("event") == "native_wire_board_stock_unavailable"), None)
        assert error is None, error
        return None

    menu = await wait_for(visible, "the actual native guest bounty board", timeout=10)
    return menu, interaction.decode("utf-8")


def applied_journal_rows(client):
    for entry in (client.stock_quest_journal.applied or "").split(","):
        fields = entry.split("|", 4)
        if len(fields) >= 4 and fields[3].startswith("/"):
            fields[3] = fields[3].partition("~")[0]
        yield "|".join(fields)


async def verify_guest_quest_row(client, quest, expected):
    row = await wait_for(lambda: next((entry for entry in applied_journal_rows(client)
                                      if entry.startswith(quest + "|") and entry == expected), None),
                         f"the quest row {expected} verified in the guest stock save", timeout=12)
    return row


MOUNTED_JOURNAL_QUEST = "SFCoop_MountedQuestFixture"
MOUNTED_JOURNAL_FOLLOWUP = "SFCoop_MountedQuestFollowup"
MOUNTED_JOURNAL_COMPANION = "SFCoop_MountedQuestCompanion"
MOUNTED_DIALOGUE_START = "SFCoop_MountedQuestDialogueStart"
STOCK_DIALOGUE_START = "Photo_BrnzQuarry"
DIALOGUE_FLAG = "DialogueFixture_Heard"
SCRIPTED_DIALOGUE_FLAG = "DialogueFixture_Clue"
DIALOGUE_REPUTATION = "Rep_Commune"
DIALOGUE_REP_DELTA = 9
DIALOGUE_NOTE_PREFIX = "#Co-op Field Record;Co-op Field Record;"
DIALOGUE_NOTE_SECTIONS = ("First entry %40 the relay%2C recorded.", "Second entry " + "x" * 1700)


def dialogue_page(notes):
    pages = [note for note in notes if note.startswith(DIALOGUE_NOTE_PREFIX)]
    if len(pages) == 1 and all(pages[0].count(section) == 1 for section in DIALOGUE_NOTE_SECTIONS):
        return pages[0]
    return None


def dialogue_reputation(status):
    if not status:
        return None
    values = dict(entry.split(":", 1) for entry in status[0].split(",") if entry != "-")
    return int(values.get(DIALOGUE_REPUTATION, 0))
MOUNTED_JOURNAL_TABLE = "/Game/Classes/Libraries/DataTables/Quests_DT.SFCoop-MountedQuestFixture"
SHADOW_MISSION_TABLE = "/Game/Classes/Libraries/DataTables/Quests_DT.SFCoopShadowMissionFixture"
MISSION_DOCUMENTS = {
    "mission-document": ("QPO_Data_01", "/Game/Classes/Libraries/DataTables/Quests_DT.Quests_DT"),
    "mission-document-mounted": ("SFCoop_MountedMissionDocument", MOUNTED_JOURNAL_TABLE),
    "mission-document-stock-id": ("Photo_DB_Turrets", SHADOW_MISSION_TABLE),
}
JOURNAL_DELTA_ROWS = tuple(f"SFCoop_JournalDelta_{index}" for index in range(8))
RUNTIME_JOURNAL_QUEST = "Clt_Brandy"
WALL_TAPE_QUEST = "QPO_WallTape"
WALL_TAPE_FLAG = "WallTapeFixture_Flag"
WALL_TAPE_ADVANTAGE = "Adv_Commune"
STOCK_QUEST_TRIGGER_FLAG = "SILVERFISH_COOP_NATIVE_STOCK_QUEST_TRIGGER_PROOF"
FUEL_TANK_QUEST = "Sab_Fuel_01"
FUEL_TANK_COUNTER = "Kill_ForestTank"


async def prove_guest_campaign_counter(shared, fixture, client, identity):
    match = lambda row: quick_slot_match(identity, row)
    checkpoints = ((0, "0", FUEL_TANK_COUNTER), (1, "1", FUEL_TANK_COUNTER),
                   (-10, "1", "None"), (-10, "-", "None"))
    for index, (step, value, tracker) in enumerate(checkpoints):
        await message(shared / f"b-stock-campaign-counter-{index}.json", match, timeout=18)
        row = f"{FUEL_TANK_QUEST}|{step}|7" + (f"|!{tracker}" if tracker != "None" else "")
        await verify_guest_quest_row(client, FUEL_TANK_QUEST, row)
        encoding = f"!{FUEL_TANK_COUNTER}|{value}"
        await wait_for(lambda: encoding in (client.stock_quest_journal.applied or "").split(","),
                       "the shared stock fuel-tank counter in the guest save", timeout=10)
        actual = await fixture.action(74, "counter-read")
        assert actual.decode("ascii") == f"stock-counter\t{step}\t{value}\t{tracker}", actual
        runtime.write_json(shared / f"a-stock-campaign-counter-{index}.json",
                           {**identity, "row": row, "counter": value})


async def prove_host_campaign_counter(shared, fixture, identity, checkpoint, engine):
    match = lambda row: quick_slot_match(identity, row)
    baseline = checkpoint(engine)["revision"]
    stages = (("seed", b"stock-counter-seeded"), ("increment", b"stock-counter-advanced"),
              ("complete", b"stock-counter-completed"), ("clear", b"stock-counter-cleared"))
    for index, (name, expected) in enumerate(stages):
        state = await fixture.action(72, "counter-" + name)
        assert state == expected, state
        if name == "increment":
            read = await fixture.action(72, "counter-read")
            assert read == f"stock-counter\t0\t1\t{FUEL_TANK_COUNTER}".encode("ascii"), read
        runtime.write_json(shared / f"b-stock-campaign-counter-{index}.json", identity)
        await message(shared / f"a-stock-campaign-counter-{index}.json", match, timeout=18)
    assert checkpoint(engine)["revision"] == baseline
    runtime.write_json(shared / "b-stock-campaign-counter-proof.json",
                       {**identity, "verified": True, "quest": FUEL_TANK_QUEST,
                        "raw_counts": [0, 1, 1, None], "steps": [0, 1, -10, -10], "checkpoint_unchanged": True})


async def load_wall_tape_trigger(fixture, operation="load"):
    assert await fixture.action(212, operation) == b"stock-quest-trigger-loading"
    async with asyncio.timeout(25):
        while (ready := await fixture.action(212, "ready")) == b"stock-quest-trigger-waiting":
            await asyncio.sleep(.15)
    status, _, actor = ready.decode("ascii").partition("\t")
    assert status == "stock-quest-trigger-ready" and actor.endswith(":PersistentLevel.Quest_Trigger_BP_C_1"), ready
    return actor


async def wall_tape_rewards(fixture):
    response = await fixture.action(212, "rewards")
    status, *points = response.decode("ascii").split("\t")
    assert status == "stock-quest-trigger-rewards" and len(points) == 3, response
    return [int(value) for value in points]


async def wall_tape_xp(fixture):
    response = await fixture.action(212, "xp")
    status, *points = response.decode("ascii").split("\t")
    assert status == "stock-quest-trigger-xp" and len(points) == 2, response
    return [int(value) for value in points]


async def prove_forced_wall_trigger(shared, fixture, worker, identity, *, host, initiator, mounted=False):
    match = lambda row: quick_slot_match(identity, row)
    side = "b" if host else "a"
    other = "a" if host else "b"
    prefix = f"forced-{initiator}-trigger"
    quest = "Raid_Refinery" if initiator == "guest" else "Sab_Alter_01"
    variant = ""
    if mounted:
        prefix += "-mounted"
        quest = "SFCoop_MountedForcedGuest" if initiator == "guest" else "Photo_DB_Turrets"
        variant = "mounted-"
    actor = await load_wall_tape_trigger(fixture, f"load-forced-{variant}{initiator}")
    try:
        assert await fixture.action(212, "configure-rewards") == b"stock-quest-trigger-configured"
        assert await fixture.action(212, "step") == b"stock-quest-trigger-step\t0"
        before = await wall_tape_xp(fixture)
        rewards_before = await wall_tape_rewards(fixture)
        runtime.write_json(shared / f"{side}-{prefix}-ready.json", {**identity, "actor": actor})
        peer = await message(shared / f"{other}-{prefix}-ready.json", match, timeout=10)
        assert peer["actor"] == actor, peer
        acting = host == (initiator == "host")
        if acting and host:
            assert await fixture.action(212, "insert") == b"stock-quest-trigger-inserted"
        elif acting:
            report_body = f"!step|{actor}|{quest}|0|-7"
            if mounted:
                report_body += f"|{MOUNTED_JOURNAL_TABLE}"
            released = asyncio.Event()
            send = worker.gameplay_action
            start = time.time()
            reports_by_operation = {}

            async def after_local_step(action, operation, target, *args, **kwargs):
                body = target.rsplit("@", 1)[-1] if target else ""
                if action == native_stock_quest_journal.DIALOGUE and (
                        body == report_body or body.startswith(report_body + "|")):
                    reports_by_operation[operation] = body
                    await released.wait()
                return await send(action, operation, target, *args, **kwargs)

            with patch.object(worker, "gameplay_action", new=after_local_step):
                try:
                    assert await fixture.action(212, "insert") == b"stock-quest-trigger-inserted"
                    assert await fixture.action(212, "step") == b"stock-quest-trigger-step\t-7"
                    assert await wall_tape_xp(fixture) == before
                    assert await wall_tape_rewards(fixture) == rewards_before
                finally:
                    released.set()
                receipt = await wait_for(lambda: next((row for row in worker_events(worker.control, since=start)
                    if row.get("event") == "native_stock_dialogue_relayed" and row.get("operation_id") in reports_by_operation),
                    None), "the forced quest report", timeout=12)
            assert receipt["status"] == "applied", receipt
            scope = (identity["session"], identity["visit"], identity["scope"], OBSERVATORY, identity["pawn"])
            assert receipt["operation_id"] in reports_by_operation, receipt
            report = native_stock_quest_journal.DialogueInput(scope, receipt["sequence"], reports_by_operation[receipt["operation_id"]])
            operation = receipt["operation_id"]
            replay = await worker.gameplay_action(report.action, operation, report.target)
            assert report.verifies(replay[report.result_key], identity["character"], operation), replay
            assert replay[report.result_key]["status"] == receipt["status"], replay
            duplicate = await worker.gameplay_action(report.action, uuid.uuid4().hex, report.target)
            assert duplicate[report.result_key]["status"] == "already-applied", duplicate
            if mounted:
                incorrect = native_stock_quest_journal.DialogueInput(scope, receipt["sequence"],
                    report_body.removesuffix(MOUNTED_JOURNAL_TABLE) + "/QuestMod/Tables/Wrong.Wrong")
                try:
                    await worker.gameplay_action(incorrect.action, uuid.uuid4().hex, incorrect.target)
                except ValueError as error:
                    assert str(error) == "stock_dialogue_trigger_unavailable", error
                else:
                    raise AssertionError("The host accepted the trigger with a different configured table")

        expected = [before[0] + 3, before[1] + (0 if host else 3)]
        async with asyncio.timeout(12):
            while (actual := await wall_tape_xp(fixture)) != expected:
                await asyncio.sleep(.15)
            while await fixture.action(212, "step") != b"stock-quest-trigger-step\t-7":
                await asyncio.sleep(.15)
            wanted = [value + award for value, award in zip(rewards_before, (7, 9, 5), strict=True)]
            while await wall_tape_rewards(fixture) != wanted:
                await asyncio.sleep(.15)
        if mounted:
            if host:
                def configured_row():
                    frame = worker.stock_quest_journal.frame(OBSERVATORY, identity["visit"]) or {}
                    return frame.get("templates", {}).get(quest) == MOUNTED_JOURNAL_TABLE
                await wait_for(configured_row, "the configured mounted table on the host", timeout=8)
            else:
                await verify_guest_quest_row(worker, quest, f"{quest}|-7|2|{MOUNTED_JOURNAL_TABLE}")
        runtime.write_json(shared / f"{side}-{prefix}-proof.json",
                           {**identity, "quest": quest, "xp": [before, actual], "verified": True,
                            "table": MOUNTED_JOURNAL_TABLE if mounted else None})
        await message(shared / f"{other}-{prefix}-proof.json", match, timeout=12)
    finally:
        assert await fixture.action(212, "unload") == b"stock-quest-trigger-unloading"


async def wall_alarm_devices(fixture):
    raw = await fixture.action(212, "alarm-ready")
    status, alarm, locker = raw.decode("ascii").split("\t")
    assert status == "stock-alarm-ready" and alarm.endswith(".AlarmLight_BP_C_4744")
    assert locker.endswith(".ElectronicLocker_01_BP_C_1")
    return alarm, locker


async def wall_alarm_state(fixture, device, active):
    deadline = time.monotonic() + 6
    expected = str(int(active))
    while time.monotonic() < deadline:
        raw = await fixture.action(212, f"alarm-read-{device}")
        fields = raw.decode("ascii").split("\t")
        assert len(fields) == 4 and fields[0] == "stock-alarm-state", raw
        _, looping, visible, audio = fields
        if looping == visible == expected:
            return {"active": active, "visible": active, "audio_active": audio == "1"}
        await asyncio.sleep(.05)
    raise AssertionError(f"{device} alarm did not settle to {active}: {fields}")


async def prove_guest_wall_alarms(shared, fixture, client, identity):
    match = lambda row: quick_slot_match(identity, row)
    alarm, locker = await wall_alarm_devices(fixture)
    assert not (await wall_alarm_state(fixture, "door", False))["visible"]
    runtime.write_json(shared / "a-stock-wall-alarms-ready.json", {**identity, "door": alarm, "locker": locker})
    door_started = await wall_alarm_state(fixture, "door", True)
    door_stopped = await wall_alarm_state(fixture, "door", False)
    runtime.write_json(shared / "a-stock-wall-door-alarm.json", {**identity, "started": door_started, "stopped": door_stopped})
    locker_started = await wall_alarm_state(fixture, "locker", True)
    locker_version = await wait_for(
        lambda: client.last_game.get(native_stock_switch.KEY, {}).get(locker, {}).get(native_stock_switch.OBSERVED),
        "the locker alarm on the guest's co-op stream", timeout=6)
    runtime.write_json(shared / "a-stock-wall-locker-alarm.json", {**identity, "started": locker_started, "version": locker_version})
    await message(shared / "b-stock-wall-alarms-hidden.json", match, timeout=10)
    retired = await wall_alarm_state(fixture, "locker", False)
    frame = client.gameplay[native_stock_switch.KEY]
    assert locker not in frame["switches"] and frame["sequence"] >= locker_version, frame
    runtime.write_json(shared / "a-stock-wall-alarms-proof.json",
                       {**identity, "door": alarm, "locker": locker, "door_started": door_started,
                        "door_stopped": door_stopped, "locker_started": locker_started, "locker_retired": retired,
                        "locker_version": locker_version, "census": frame["sequence"], "guest_level_visible": True})


async def prove_host_wall_alarms(shared, fixture, host, identity):
    match = lambda row: quick_slot_match(identity, row)
    alarm, locker = await wall_alarm_devices(fixture)
    guest = await message(shared / "a-stock-wall-alarms-ready.json", match, timeout=12)
    assert guest["door"] == alarm and guest["locker"] == locker, guest
    await wait_for(lambda: host.last_game.get(native_stock_switch.KEY, {}).get(alarm),
                   "the stock garage alarm in the host's authored power view", timeout=8)
    started = await fixture.action(212, "alarm-start-door")
    assert started == b"stock-alarm-started", started
    door_on = await wall_alarm_state(fixture, "door", True)
    door_off = await wall_alarm_state(fixture, "door", False)
    observed = await message(shared / "a-stock-wall-door-alarm.json", match, timeout=12)
    assert observed["started"]["active"] and not observed["stopped"]["active"], observed
    started = await fixture.action(212, "alarm-start-locker")
    assert started == b"stock-alarm-started", started
    locker_on = await wall_alarm_state(fixture, "locker", True)
    observed = await message(shared / "a-stock-wall-locker-alarm.json", match, timeout=12)
    assert observed["started"]["active"] and (await wall_alarm_state(fixture, "locker", True))["active"], observed
    assert await fixture.action(212, "alarm-hide") == b"stock-alarm-hide-queued"
    async with asyncio.timeout(8):
        while (hidden := await fixture.action(212, "alarm-hidden")) == b"stock-alarm-waiting":
            await asyncio.sleep(.05)
    assert hidden == b"stock-alarm-hidden", hidden
    runtime.write_json(shared / "b-stock-wall-alarms-hidden.json", identity)
    retired = await message(shared / "a-stock-wall-alarms-proof.json", match, timeout=10)
    assert retired["guest_level_visible"] and not retired["locker_retired"]["active"], retired
    runtime.write_json(shared / "b-stock-wall-alarms-proof.json",
                       {**retired, "host_door_started": door_on, "host_door_stopped": door_off,
                        "host_locker_started": locker_on, "host_level_hidden": True})


async def prove_guest_wall_tape_trigger(shared, fixture, client, identity):
    match = lambda row: quick_slot_match(identity, row)
    actor = await load_wall_tape_trigger(fixture)
    try:
        prepared = await message(shared / "b-stock-wall-tape-trigger-ready.json", match, timeout=32)
        assert prepared["actor"] == actor, prepared
        assert await fixture.action(212, "configure-rewards") == b"stock-quest-trigger-configured"
        await verify_guest_quest_row(client, WALL_TAPE_QUEST, f"{WALL_TAPE_QUEST}|1|2")
        before = await wall_tape_rewards(fixture)
        start = time.time()
        scope = (identity["session"], identity["visit"], identity["scope"], OBSERVATORY, identity["pawn"])
        report_body = f"!step|{actor}|{WALL_TAPE_QUEST}|1|2"
        released = asyncio.Event()
        send = client.gameplay_action
        reports_by_operation = {}

        async def after_local_step(action, operation, target, *args, **kwargs):
            body = target.rsplit("@", 1)[-1] if target else ""
            if action == native_stock_quest_journal.DIALOGUE and (
                    body == report_body or body.startswith(report_body + "|")):
                reports_by_operation[operation] = body
                await released.wait()
            return await send(action, operation, target, *args, **kwargs)

        def relay():
            reports = [row for row in worker_events(client.control, since=start)
                       if row.get("event") == "native_stock_dialogue_relayed" and row.get("operation_id") in reports_by_operation]
            return reports[0] if len(reports) == 1 else None

        with patch.object(client, "gameplay_action", new=after_local_step):
            try:
                inserted = await fixture.action(212, "insert")
                assert inserted == b"stock-quest-trigger-inserted", inserted
                async with asyncio.timeout(6):
                    while (local := await fixture.action(212, "step")) == b"stock-quest-trigger-step\t1":
                        await asyncio.sleep(.1)
                assert local == b"stock-quest-trigger-step\t2", local
                assert await wall_tape_rewards(fixture) == before
            finally:
                released.set()
            receipt = await wait_for(relay, "the guest's stock tape objective to be accepted", timeout=12)
        assert receipt["status"] == "applied", receipt
        assert receipt["operation_id"] in reports_by_operation, receipt
        report = native_stock_quest_journal.DialogueInput(scope, receipt["sequence"], reports_by_operation[receipt["operation_id"]])
        operation = receipt["operation_id"]
        replay = await client.gameplay_action(report.action, operation, report.target)
        assert report.verifies(replay[report.result_key], identity["character"], operation), replay
        assert replay[report.result_key]["status"] == receipt["status"], replay
        # A second peer can report the same occurrence with a different operation ID.
        duplicate = await client.gameplay_action(report.action, uuid.uuid4().hex, report.target)
        assert duplicate[report.result_key]["status"] == "already-applied", duplicate
        await verify_guest_quest_row(client, WALL_TAPE_QUEST, f"{WALL_TAPE_QUEST}|2|2")
        expected = prepared["rewards"]
        async with asyncio.timeout(10):
            while (rewards := await wall_tape_rewards(fixture)) != expected:
                await asyncio.sleep(.15)
        runtime.write_json(shared / "a-stock-wall-tape-trigger-proof.json",
                           {**identity, "actor": actor, "quest": WALL_TAPE_QUEST, "step": 2, "replayed": True,
                            "rewards_before": before, "rewards_after": rewards})
        await prove_guest_wall_alarms(shared, fixture, client, identity)
    finally:
        assert await fixture.action(212, "unload") == b"stock-quest-trigger-unloading"
    for mounted in (False, True):
        for initiator in ("guest", "host"):
            await prove_forced_wall_trigger(shared, fixture, client, identity, host=False, initiator=initiator, mounted=mounted)


async def prove_host_wall_tape_trigger(shared, fixture, host, identity, checkpoint, engine):
    match = lambda row: quick_slot_match(identity, row)
    baseline = checkpoint(engine)["revision"]
    actor = await load_wall_tape_trigger(fixture)
    try:
        assert await fixture.action(212, "seed") == b"stock-quest-trigger-seeded"
        assert await fixture.action(212, "configure-rewards") == b"stock-quest-trigger-configured"
        before = await wall_tape_rewards(fixture)
        expected = [before[0] + 7, before[1] + 9, before[2] + 5]
        runtime.write_json(shared / "b-stock-wall-tape-trigger-ready.json",
                           {**identity, "actor": actor, "rewards": expected})
        outcome = await message(shared / "a-stock-wall-tape-trigger-proof.json", match, timeout=20)
        assert outcome["actor"] == actor and outcome["step"] == 2 and outcome["replayed"], outcome
        frame = host.stock_quest_journal.frame(OBSERVATORY, identity["visit"])
        assert frame and frame["rows"].get(WALL_TAPE_QUEST) == [2, 2], frame
        assert frame["flags"].get(WALL_TAPE_FLAG) == expected[0], frame
        assert frame["flags"].get(WALL_TAPE_ADVANTAGE) == expected[2], frame
        assert await wall_tape_rewards(fixture) == outcome["rewards_after"] == expected
        assert checkpoint(engine)["revision"] == baseline
        runtime.write_json(shared / "b-stock-wall-tape-trigger-proof.json", {**outcome, "checkpoint_unchanged": True})
        await prove_host_wall_alarms(shared, fixture, host, identity)
    finally:
        assert await fixture.action(212, "unload") == b"stock-quest-trigger-unloading"
    for mounted in (False, True):
        for initiator in ("guest", "host"):
            await prove_forced_wall_trigger(shared, fixture, host, identity, host=True, initiator=initiator, mounted=mounted)
    assert checkpoint(engine)["revision"] == baseline


async def load_scripted_aggression(fixture):
    assert await fixture.action(212, "aggro-load") == b"stock-scripted-aggression-loading"
    async with asyncio.timeout(35):
        while (ready := await fixture.action(212, "aggro-ready")) == b"stock-scripted-aggression-waiting":
            await asyncio.sleep(.2)
    status, _, actor = ready.decode("ascii").partition("\t")
    assert status == "stock-scripted-aggression-ready" and actor.endswith(":PersistentLevel.NPC_AgroTrigger_BP_C_1"), ready
    return actor


async def scripted_aggression_state(fixture):
    raw = await fixture.action(212, "aggro-read")
    status, level, target = raw.decode("ascii").split("\t")
    assert status == "stock-scripted-aggression", raw
    return int(level), target


async def prove_guest_scripted_aggression(shared, fixture, client, identity):
    match = lambda row: quick_slot_match(identity, row)
    actor = await load_scripted_aggression(fixture)
    try:
        prepared = await message(shared / "b-stock-scripted-aggression-ready.json", match, timeout=35)
        assert prepared["actor"] == actor and prepared["target"] == "-", prepared
        assert (await scripted_aggression_state(fixture))[1] == "-"
        body = f"!aggro|{actor}"
        released = asyncio.Event()
        send = client.gameplay_action
        start = time.time()

        async def after_local_result(action, operation, target, *args, **kwargs):
            if action == native_stock_quest_journal.DIALOGUE and target.endswith("@" + body):
                await released.wait()
            return await send(action, operation, target, *args, **kwargs)

        with patch.object(client, "gameplay_action", new=after_local_result):
            try:
                ping = await fixture.action(212, "aggro-ping")
                assert ping == b"stock-scripted-aggression-pinged", ping
                detected = await scripted_aggression_state(fixture)
                assert detected[1] == identity["pawn"], detected
            finally:
                released.set()
        receipt = await wait_for(lambda: next((row for row in worker_events(client.control, since=start)
            if row.get("event") == "native_stock_dialogue_relayed"), None), "the scripted NPC trigger report", timeout=12)
        assert receipt["status"] == "applied", receipt
        scope = (identity["session"], identity["visit"], identity["scope"], OBSERVATORY, identity["pawn"])
        report = native_stock_quest_journal.DialogueInput(scope, receipt["sequence"], body)
        operation = receipt["operation_id"]
        replay = await client.gameplay_action(report.action, operation, report.target)
        assert report.verifies(replay[report.result_key], identity["character"], operation), replay
        assert replay[report.result_key]["status"] == receipt["status"], replay
        duplicate = await client.gameplay_action(report.action, uuid.uuid4().hex, report.target)
        assert duplicate[report.result_key]["status"] == "already-applied", duplicate
        runtime.write_json(shared / "a-stock-scripted-aggression-proof.json",
                           {**identity, "actor": actor, "local": detected, "replayed": True, "verified": True})
        await message(shared / "b-stock-scripted-aggression-proof.json", match, timeout=15)
    finally:
        assert await fixture.action(212, "aggro-unload") == b"stock-scripted-aggression-unloading"


async def prove_host_scripted_aggression(shared, fixture, identity, guest_pawn, checkpoint, engine):
    match = lambda row: quick_slot_match(identity, row)
    revision = checkpoint(engine)["revision"]
    actor = await load_scripted_aggression(fixture)
    try:
        before = await scripted_aggression_state(fixture)
        runtime.write_json(shared / "b-stock-scripted-aggression-ready.json",
                           {**identity, "actor": actor, "target": before[1]})
        guest = await message(shared / "a-stock-scripted-aggression-proof.json", match, timeout=20)
        after = await scripted_aggression_state(fixture)
        assert before[1] == "-" and after[1] == guest_pawn and after[0] >= before[0], (before, after)
        assert guest["actor"] == actor and guest["replayed"] and checkpoint(engine)["revision"] == revision
        runtime.write_json(shared / "b-stock-scripted-aggression-proof.json",
                           {**guest, "host_target": after[1], "host_guest_pawn": guest_pawn,
                            "host_level": after[0], "checkpoint_unchanged": True})
    finally:
        assert await fixture.action(212, "aggro-unload") == b"stock-scripted-aggression-unloading"


async def load_forge_switch(fixture):
    assert await fixture.action(212, "forge-switch-load") == b"stock-forge-switch-loading"
    async with asyncio.timeout(30):
        while (ready := await fixture.action(212, "forge-switch-ready")) == b"stock-forge-switch-waiting":
            await asyncio.sleep(.2)
    status, _, actor = ready.decode("ascii").partition("\t")
    assert status == "stock-forge-switch-ready" and native_stock_switch.actor_package(actor), ready
    return actor


async def await_circuit_lights(fixture, actor, powered=None, *, lamps=1):
    latest = None
    try:
        async with asyncio.timeout(9):
            while True:
                latest = await fixture.action(28, actor)
                for state in (False, True):
                    visible = lamps if state else 0
                    expected = f"circuit\t{int(state)}\t{lamps}\t{visible}".encode()
                    if (powered is None or state == powered) and latest == expected:
                        return state
                await asyncio.sleep(.08)
    except TimeoutError as error:
        raise AssertionError(f"Expected {actor} and its {lamps} lights at {powered}. Last read {latest!r}") from error


async def read_forge_state(fixture, actor, expected):
    latest = None
    try:
        async with asyncio.timeout(10):
            while (latest := await fixture.action(28, actor)) != expected:
                await asyncio.sleep(.08)
    except TimeoutError as error:
        raise AssertionError(f"{actor} expected {expected!r}, last read {latest!r}") from error


async def share_forge_light(fixture):
    raw = await fixture.action(212, "forge-switch-share-light")
    status, second, bulb = raw.decode("ascii").split("\t")
    assert status == "stock-forge-switch-shared" and all(map(native_stock_switch.actor_package, (second, bulb))), raw
    return second, bulb


async def prove_guest_shared_forge_light(shared, fixture, client, identity, actor):
    match = lambda row: quick_slot_match(identity, row)
    second, bulb = await share_forge_light(fixture)
    ready = await message(shared / "b-forge-shared-ready.json", match, timeout=14)
    assert ready["second"] == second and ready["bulb"] == bulb
    off, on, broken = b"power\t0\tintact\tlight\t0", b"power\t1\tintact\tlight\t1", b"power\t0\tbroken\tlight\t0"
    await read_forge_state(fixture, bulb, off)
    released = asyncio.Event()
    send = client.gameplay_action

    async def reject_one_preview(action, operation, target, *args, **kwargs):
        if action == native_stock_switch.REPORT and target == actor + "@1":
            await released.wait()
            raise RuntimeError("The fixture skipped this switch report")
        return await send(action, operation, target, *args, **kwargs)

    with patch.object(client, "gameplay_action", new=reject_one_preview):
        try:
            assert await fixture.action(27, actor) == b"stock_interact_pressed"
            await read_forge_state(fixture, bulb, on)
        finally:
            released.set()
        await read_forge_state(fixture, bulb, off)
    await read_forge_state(fixture, actor, b"circuit\t0\t1\t0")
    assert await fixture.action(27, actor) == b"stock_interact_pressed"
    runtime.write_json(shared / "a-forge-shared-first-on.json", identity)
    await message(shared / "b-forge-shared-off.json", match, timeout=15)
    await read_forge_state(fixture, actor, b"circuit\t1\t1\t0")
    switch = native_stock_switch
    original = client.gameplay[switch.KEY]["switches"][actor]
    assert original["powered"]
    context = "@".join(identity[field] for field in ("session", "visit", "scope", "pawn"))
    result = await client.bridge.command(switch.RESIDENT_PROJECT, OBSERVATORY, context, "-",
        f"{actor}|1|-|{original[switch.OBSERVED]}", timeout=2, update_status=False)
    assert result[switch.KEY][actor]["powered"] and await fixture.action(28, bulb) == off
    runtime.write_json(shared / "a-forge-shared-reapplied.json", identity)
    await read_forge_state(fixture, bulb, on)
    runtime.write_json(shared / "a-forge-shared-break-ready.json", identity)
    await read_forge_state(fixture, bulb, broken)
    for source in (b"circuit\t0\t1\t0", b"circuit\t1\t1\t0"):
        assert await fixture.action(27, actor) == b"stock_interact_pressed"
        await read_forge_state(fixture, actor, source)
        assert await fixture.action(28, bulb) == broken


async def prove_host_shared_forge_light(shared, fixture, identity, actor):
    match = lambda row: quick_slot_match(identity, row)
    second, bulb = await share_forge_light(fixture)
    await read_forge_state(fixture, actor, b"circuit\t0\t1\t0")
    await read_forge_state(fixture, second, b"circuit\t0\t1\t0")
    runtime.write_json(shared / "b-forge-shared-ready.json", {**identity, "second": second, "bulb": bulb})
    await message(shared / "a-forge-shared-first-on.json", match, timeout=24)
    await read_forge_state(fixture, actor, b"circuit\t1\t1\t1")
    for expected in (b"circuit\t1\t1\t1", b"circuit\t0\t1\t0"):
        assert await fixture.action(27, second) == b"stock_interact_pressed"
        await read_forge_state(fixture, second, expected)
    assert await fixture.action(28, actor) == b"circuit\t1\t1\t0"
    runtime.write_json(shared / "b-forge-shared-off.json", identity)
    await message(shared / "a-forge-shared-reapplied.json", match, timeout=14)
    assert await fixture.action(27, second) == b"stock_interact_pressed"
    await message(shared / "a-forge-shared-break-ready.json", match, timeout=14)
    assert await fixture.action(212, "forge-switch-break-light") == b"stock-forge-switch-light-broken"
    return bulb


async def prove_guest_forge_switch(shared, fixture, client, identity):
    match = lambda row: quick_slot_match(identity, row)
    initial = fingerprint(client.bridge.process.profile)
    actor = await load_forge_switch(fixture)
    try:
        baseline = await message(shared / "b-stock-forge-switch-ready.json", match, timeout=25)
        assert actor == baseline["actor"]
        original = await await_circuit_lights(fixture, actor, baseline["powered"])
        released = asyncio.Event()
        send = client.gameplay_action

        async def after_local_preview(action, operation, target, *args, **kwargs):
            if action == native_stock_switch.REPORT and target.rpartition("@")[0] == actor:
                await released.wait()
            return await send(action, operation, target, *args, **kwargs)

        with patch.object(client, "gameplay_action", new=after_local_preview):
            try:
                assert await fixture.action(27, actor) == b"stock_interact_pressed"
                assert await await_circuit_lights(fixture, actor, not original) is not original
            finally:
                released.set()
        runtime.write_json(shared / "a-stock-forge-switch-pressed.json", {**identity, "actor": actor})
        await message(shared / "b-stock-forge-switch-restored.json", match, timeout=18)
        assert await await_circuit_lights(fixture, actor, original) is original
        await prove_guest_shared_forge_light(shared, fixture, client, identity, actor)
        assert fingerprint(client.bridge.process.profile) == initial
        runtime.write_json(shared / "a-stock-forge-switch-proof.json",
                           {**identity, "actor": actor, "guest_preview": True, "host_restore": True,
                            "shared_endpoint": True, "preview_reverted": True, "broken_light": True})
    finally:
        assert await fixture.action(212, "forge-switch-unload") == b"stock-forge-switch-unloading"


async def prove_host_forge_switch(shared, fixture, identity, checkpoint, engine):
    match = lambda row: quick_slot_match(identity, row)
    revision = checkpoint(engine)["revision"]
    initial = fingerprint(engine.profile, engine.session_directory)
    actor = await load_forge_switch(fixture)
    try:
        original = await await_circuit_lights(fixture, actor)
        runtime.write_json(shared / "b-stock-forge-switch-ready.json",
                           {**identity, "actor": actor, "powered": original})
        pressed = await message(shared / "a-stock-forge-switch-pressed.json", match, timeout=20)
        assert pressed["actor"] == actor
        assert await await_circuit_lights(fixture, actor, not original) is not original
        assert await fixture.action(27, actor) == b"stock_interact_pressed"
        assert await await_circuit_lights(fixture, actor, original) is original
        runtime.write_json(shared / "b-stock-forge-switch-restored.json", identity)
        bulb = await prove_host_shared_forge_light(shared, fixture, identity, actor)
        projected = await message(shared / "a-stock-forge-switch-proof.json", match, timeout=14)
        await read_forge_state(fixture, bulb, b"power\t0\tbroken\tlight\t0")
        assert checkpoint(engine)["revision"] == revision and fingerprint(engine.profile, engine.session_directory) == initial
        runtime.write_json(shared / "b-stock-forge-switch-proof.json",
                           {**projected, "verified": True, "checkpoint_unchanged": True, "linked_lights": 1})
    finally:
        assert await fixture.action(212, "forge-switch-unload") == b"stock-forge-switch-unloading"


async def load_perdition_power(fixture):
    assert await fixture.action(212, "perdition-power-load") == b"stock-perdition-power-loading"
    async with asyncio.timeout(30):
        while (ready := await fixture.action(212, "perdition-power-ready")) == b"stock-perdition-power-waiting":
            await asyncio.sleep(.2)
    status, _, level = ready.decode("ascii").partition("\t")
    assert status == "stock-perdition-power-ready" and level.endswith(".Perdition_01_P:PersistentLevel"), ready
    names = {
        "generator": ("Switch_EatherGenerator_BP_C", 1), "branch": ("BasicBranch_BP_C", 1),
        "guest_lever": ("Switch_MultiCircut_BP_C", 0), "host_lever": ("Switch_MultiCircut_BP_C", 1),
        "guest_door": ("GarageDoor_01_BP_C", 2), "host_door": ("GarageDoor_01_BP_C", 1),
    }
    return {key: f"{cls} {level}.{cls}_{index}" for key, (cls, index) in names.items()}


async def perdition_door(fixture, actor):
    raw = await fixture.action(28, actor)
    status, opened, *position = raw.decode("ascii").split("\t")
    assert status == "garage" and opened in ("0", "1") and len(position) == 3, raw
    return opened == "1", tuple(map(float, position))


async def await_perdition_door(fixture, actor, closed, *, animated=False):
    samples = []
    async with asyncio.timeout(9):
        while True:
            opened, position = await perdition_door(fixture, actor)
            if opened:
                samples.append(position)
            if len(samples) >= 3 and samples[-3:] == [position] * 3 and math.dist(position, closed) > 40:
                if animated:
                    assert any(math.dist(point, position) > 1 and math.dist(point, closed) > 1 for point in samples), samples
                return position
            await asyncio.sleep(.08)


async def perdition_visibility(fixture, visible):
    operation = "show" if visible else "hide"
    assert await fixture.action(212, f"perdition-power-{operation}") == f"stock-perdition-power-{operation}-queued".encode()
    observation = "ready" if visible else "hidden"
    async with asyncio.timeout(12):
        while (raw := await fixture.action(212, f"perdition-power-{observation}")) == b"stock-perdition-power-waiting":
            await asyncio.sleep(.1)
    assert raw.split(b"\t")[0] == f"stock-perdition-power-{observation}".encode(), raw


async def perdition_garage_audio(fixture):
    raw = await fixture.action(212, "perdition-power-sound-read")
    columns = raw.decode("ascii").split("\t")
    assert len(columns) == 5 and columns[0] == "stock-perdition-power-sound", raw
    return tuple(map(int, columns[1:]))


async def verify_guest_perdition_visibility(shared, fixture, client, identity, actor, closed, opened):
    switch = native_stock_switch
    match = lambda row: quick_slot_match(identity, row)
    epoch = identity["visit"]

    def world_frame():
        return client.gameplay.get(switch.KEY, {})

    frame = world_frame()
    previous = frame["switches"][actor]
    assert previous["powered"]
    assert actor in client.last_game.get(switch.KEY, {})
    project = client.stock_switch_view.project_resident

    async def hold_one_device(guest, frame, **kwargs):
        rows = frame.get("switches", {})
        return await project(guest, {**frame, "switches": {name: row for name, row in rows.items() if name != actor}}, **kwargs)

    with patch.object(client.stock_switch_view, "project_resident", new=hold_one_device):
        await perdition_visibility(fixture, False)
        await wait_for(lambda: actor not in client.last_game.get(switch.KEY, {}), "the hidden guest device cleared", timeout=8)
        await perdition_visibility(fixture, True)
        reset = await fixture.action(212, "perdition-power-reset-local")
        assert reset == b"stock-perdition-power-local-door-reset", reset
        async with asyncio.timeout(8):
            while (pose := await perdition_door(fixture, actor)) != (False, closed):
                await asyncio.sleep(.1)
        assert actor not in client.last_game.get(switch.KEY, {})
        assert await fixture.action(212, "perdition-power-sound-arm") == b"stock-perdition-power-sound-armed"
    restored = await await_perdition_door(fixture, actor, closed)
    assert math.dist(restored, opened) < .5 and world_frame()["switches"][actor] == previous
    assert await perdition_garage_audio(fixture) == (0, 0, 0, 0)
    runtime.write_json(shared / "a-perdition-guest-restored.json", identity)

    retired = await message(shared / "b-perdition-host-hidden.json", match, timeout=14)
    assert retired["sequence"] >= previous[switch.OBSERVED]
    await wait_for(lambda: actor not in world_frame().get("switches", {}) and
        world_frame().get("sequence", 0) >= retired["sequence"], "the host power retirement", timeout=10)
    await switch.apply_interaction(client, {"map": OBSERVATORY, "epoch": epoch, "switches": {actor: previous}}, actor)
    assert actor not in world_frame()["switches"]
    runtime.write_json(shared / "a-perdition-replay-ignored.json", identity)

    await wait_for(lambda: (row := world_frame().get("switches", {}).get(actor)) and
        row[switch.OBSERVED] > retired["sequence"] and row["powered"], "the host's visible door again", timeout=12)
    assert await perdition_door(fixture, actor) == (True, opened)
    assert await perdition_garage_audio(fixture) == (0, 0, 0, 0)


async def verify_host_perdition_visibility(shared, fixture, identity, actors, opened):
    switch = native_stock_switch
    match = lambda row: quick_slot_match(identity, row)
    actor = actors["guest_door"]
    await message(shared / "a-perdition-guest-restored.json", match, timeout=24)
    assert await perdition_door(fixture, actor) == (True, opened)
    await perdition_visibility(fixture, False)
    host = fixture.worker
    await wait_for(lambda: not (set(actors.values()) & host.last_game.get(switch.KEY, {}).keys()) and
        host.last_game.get(switch.CENSUS), "the hidden host circuit census", timeout=10)
    version = host.last_game[switch.CENSUS]
    runtime.write_json(shared / "b-perdition-host-hidden.json", {**identity, "sequence": version})
    await message(shared / "a-perdition-replay-ignored.json", match, timeout=14)
    await perdition_visibility(fixture, True)
    assert await perdition_door(fixture, actor) == (True, opened)


async def prove_guest_perdition_power(shared, fixture, client, identity):
    match = lambda row: quick_slot_match(identity, row)
    initial = fingerprint(client.bridge.process.profile)
    actors = await load_perdition_power(fixture)
    try:
        initial_doors = {name: await perdition_door(fixture, actors[name]) for name in ("guest_door", "host_door")}
        assert not any(opened for opened, _ in initial_doors.values()), initial_doors
        synced = await message(shared / "b-perdition-power-ready.json", match, timeout=30)
        assert synced["actors"] == actors
        await await_circuit_lights(fixture, actors["branch"], False, lamps=6)
        since = time.time()
        assert await fixture.action(27, actors["guest_lever"]) == b"stock_interact_pressed"
        refuse = await wait_for(lambda: next((row for row in worker_events(client.control, since=since)
            if row.get("event") == "interaction_rejected" and "stock_switch_requires_power" in row.get("reason", "")), None),
            "the unpowered interlock refusal", timeout=10)
        assert (await perdition_door(fixture, actors["guest_door"])) == initial_doors["guest_door"]
        await await_stock_power(fixture, actors["guest_lever"], False)
        assert refuse.get("operation_id")

        released = asyncio.Event()
        send = client.gameplay_action

        async def after_local_start(action, operation, target, *args, **kwargs):
            if action == native_stock_switch.REPORT and target == actors["generator"] + "@1":
                await released.wait()
            return await send(action, operation, target, *args, **kwargs)

        with patch.object(client, "gameplay_action", new=after_local_start):
            try:
                assert await fixture.action(27, actors["generator"]) == b"stock_interact_pressed"
                await await_stock_power(fixture, actors["generator"], True)
                assert await fixture.action(28, actors["branch"]) == b"circuit\t0\t6\t0"
            finally:
                released.set()
        await await_circuit_lights(fixture, actors["branch"], True, lamps=6)
        assert await fixture.action(27, actors["guest_lever"]) == b"stock_interact_pressed"
        first = await await_perdition_door(fixture, actors["guest_door"], initial_doors["guest_door"][1], animated=True)
        assert await fixture.action(27, actors["guest_lever"]) == b"stock_interact_pressed"
        await await_stock_power(fixture, actors["guest_lever"], False)
        assert await perdition_door(fixture, actors["guest_door"]) == (True, first)
        await wait_for(lambda: actors["host_door"] in client.last_game.get(native_stock_switch.KEY, {}),
                       "the closed host door observation", timeout=8)
        armed = await fixture.action(212, "perdition-power-sound-arm-host")
        assert armed == b"stock-perdition-power-sound-armed", armed
        assert await perdition_garage_audio(fixture) == (0, 0, 0, 0)
        runtime.write_json(shared / "a-perdition-power-first-door.json", {**identity, "position": first})

        second = await await_perdition_door(fixture, actors["host_door"], initial_doors["host_door"][1], animated=True)
        audio = await perdition_garage_audio(fixture)
        end = time.monotonic() + 3
        while audio == (1, 0, 0, 0) and time.monotonic() < end:
            await asyncio.sleep(.05)
            audio = await perdition_garage_audio(fixture)
        assert audio == (1, 1, 1, 0), audio
        await verify_guest_perdition_visibility(shared, fixture, client, identity, actors["guest_door"],
                                                initial_doors["guest_door"][1], first)
        assert fingerprint(client.bridge.process.profile) == initial
        runtime.write_json(shared / "a-perdition-power-proof.json", {
            **identity, "first": first, "second": second, "generator_preview": True, "unpowered_refused": True,
            "guest_restored": True, "host_retired": True, "stale_receipt_ignored": True,
            "garage_audio_calls": audio, "garage_restore_silent": True,
        })
    finally:
        assert await fixture.action(212, "perdition-power-unload") == b"stock-perdition-power-unloading"


async def prove_host_perdition_power(shared, fixture, identity, checkpoint, engine):
    match = lambda row: quick_slot_match(identity, row)
    revision = checkpoint(engine)["revision"]
    initial = fingerprint(engine.profile, engine.session_directory)
    actors = await load_perdition_power(fixture)
    try:
        initial_doors = {name: await perdition_door(fixture, actors[name]) for name in ("guest_door", "host_door")}
        assert not any(opened for opened, _ in initial_doors.values()), initial_doors
        await await_stock_power(fixture, actors["generator"], False)
        await await_circuit_lights(fixture, actors["branch"], False, lamps=6)
        runtime.write_json(shared / "b-perdition-power-ready.json", {**identity, "actors": actors})
        await await_stock_power(fixture, actors["generator"], True)
        await await_circuit_lights(fixture, actors["branch"], True, lamps=6)
        first = await await_perdition_door(fixture, actors["guest_door"], initial_doors["guest_door"][1])
        remote = await message(shared / "a-perdition-power-first-door.json", match, timeout=15)
        assert math.dist(remote["position"], first) < .5, (remote, first)
        await await_stock_power(fixture, actors["guest_lever"], False)
        assert await perdition_door(fixture, actors["guest_door"]) == (True, first)
        assert await fixture.action(27, actors["host_lever"]) == b"stock_interact_pressed"
        second = await await_perdition_door(fixture, actors["host_door"], initial_doors["host_door"][1])
        await verify_host_perdition_visibility(shared, fixture, identity, actors, first)
        guest = await message(shared / "a-perdition-power-proof.json", match, timeout=17)
        assert math.dist(guest["second"], second) < .5, (guest, second)
        assert checkpoint(engine)["revision"] == revision and fingerprint(engine.profile, engine.session_directory) == initial
        runtime.write_json(shared / "b-perdition-power-proof.json", {
            **guest, "verified": True, "checkpoint_unchanged": True, "linked_lights": 6,
        })
    finally:
        assert await fixture.action(212, "perdition-power-unload") == b"stock-perdition-power-unloading"


async def prove_guest_mounted_journal(shared, fixture, client, identity, stock, prior_menu):
    journal = native_stock_quest_journal
    match = lambda row: quick_slot_match(identity, row)
    assert await fixture.action(74, "mounted-runtime-view") == b"stock-runtime-journal-absent"
    seeded = await message(shared / "b-mounted-journal-seeded.json", match, timeout=10)
    visit = seeded["visit"]

    def current_frame():
        frame = client.gameplay.get("host_world", {}).get(journal.KEY, {})
        return frame if frame.get("epoch") == visit and frame.get("templates", {}).get(
            MOUNTED_JOURNAL_QUEST) == MOUNTED_JOURNAL_TABLE and MOUNTED_JOURNAL_QUEST in frame.get("fallbacks", {}) else None

    frame = await wait_for(current_frame, "the host reporting the mounted journal template", timeout=10)
    step, final = seeded["steps"]
    expected_view = f"stock-mounted-journal-visible\t{step}\t{final}".encode("ascii")
    assert frame["rows"][MOUNTED_JOURNAL_QUEST] == [step, final], frame
    assert stock in frame["rows"], frame
    async with asyncio.timeout(8):
        while await fixture.action(74, "mounted-view-fallback") != expected_view:
            await asyncio.sleep(.1)
    mount = "mounted-mount-deposit" if seeded.get("deposit") else "mounted-mount"
    expected = f"{MOUNTED_JOURNAL_QUEST}|{step}|{final}|{MOUNTED_JOURNAL_TABLE}"
    runtime.write_json(shared / "a-mounted-journal-projected.json", {**identity, "row": expected})

    def progress_without_preview():
        frame = client.gameplay.get("host_world", {}).get(journal.KEY, {})
        retry = client.stock_quest_journal.retry_projection
        return (frame.get("epoch") == visit and frame.get("rows", {}).get(MOUNTED_JOURNAL_QUEST) == [final, final]
                and frame.get("templates", {}).get(MOUNTED_JOURNAL_QUEST) == MOUNTED_JOURNAL_TABLE
                and MOUNTED_JOURNAL_QUEST not in frame.get("fallbacks", {})
                and retry and f"{MOUNTED_JOURNAL_QUEST}|{final}|{final}|{MOUNTED_JOURNAL_TABLE}" in retry[0].split(","))

    await wait_for(progress_without_preview, "the mounted quest progress without a preview", timeout=10)
    assert await fixture.action(74, "mounted-view-fallback") == f"stock-mounted-journal-visible\t{final}\t{final}".encode()
    runtime.write_json(shared / "a-mounted-journal-progressed.json", identity)
    await message(shared / "b-mounted-journal-retired.json", match, timeout=10)
    await wait_for(lambda: client.stock_quest_journal.applied and
                   MOUNTED_JOURNAL_QUEST + "|" not in client.stock_quest_journal.applied,
                   "guest journal retirement", timeout=10)
    async with asyncio.timeout(8):
        while await fixture.action(74, "mounted-view-fallback") != b"stock-mounted-journal-absent":
            await asyncio.sleep(.1)
    runtime.write_json(shared / "a-mounted-journal-proof.json", {
        **identity, "verified": True, "row": expected, "stock_projected_without_template": True,
        "mounted_fallback_visible": True, "progress_without_preview": True, "retired": True,
    })
    await message(shared / "b-mounted-board-enabled.json", match, timeout=10)
    menu, _ = await open_stock_board(fixture, client, identity, after=prior_menu)
    catalog = await client.gameplay_action(native_board_contract.CATALOG, uuid.uuid4().hex, menu["board"])
    offered = catalog[native_board_contract.CATALOG_KEY]
    assert offered["templates"].get(MOUNTED_JOURNAL_QUEST) == MOUNTED_JOURNAL_TABLE
    assert MOUNTED_JOURNAL_QUEST in offered.get("fallbacks", {}), offered
    click = (await fixture.action(74, "mounted-board-fallback")).decode("ascii")
    assert click.startswith(f"stock-board-accept-pressed\t{MOUNTED_JOURNAL_QUEST}\t"), click
    async with asyncio.timeout(8):
        while await fixture.action(74, "mounted-view-fallback") != expected_view:
            await asyncio.sleep(.1)
    assert await fixture.action(74, mount) == b"stock-mounted-journal-mounted"
    await verify_guest_quest_row(client, MOUNTED_JOURNAL_QUEST, expected)
    assert await fixture.action(74, "mounted-view") == f"stock-mounted-journal-visible\t{step}\t{final}".encode("ascii")
    runtime.write_json(shared / "a-mounted-board-proof.json", {
        **identity, "verified": True, "accepted": click, "row": expected, "fallback_without_local_table": True,
    })
    ready = await message(shared / "b-mounted-board-ready.json", match, timeout=12)
    prior_bandages = ()
    if "debt_before" in ready:
        tag, *prior_bandages = (await fixture.action(74, "voucher-backpack")).decode("ascii").split("\t")
        assert tag == "stock-board-voucher-backpack"
        objective = ready["objective_guid"]
        assert await fixture.action(22, objective) == b"stock_reload_reserve_seeded"
        item, text = await guest_reload_row(fixture, objective)
        assert item == NINE_MM_BALL.item_path and int(RELOAD_ROUNDS.search(text)[1]) == 9
    async def verify_parent(current_step):
        if "debt_before" not in ready:
            expected = f"{MOUNTED_JOURNAL_QUEST}|{current_step}|{final}|{MOUNTED_JOURNAL_TABLE}"
        else:
            def runtime_quote():
                frame = client.gameplay.get("host_world", {}).get(journal.KEY, {})
                if (frame.get("epoch") == visit
                        and frame.get("rows", {}).get(MOUNTED_JOURNAL_QUEST) == [current_step, final]):
                    return frame.get("displays", {}).get(MOUNTED_JOURNAL_QUEST)
                return None

            display = await wait_for(runtime_quote, "the amended voucher and item reward from the host", timeout=12)
            terms = display.partition("^")[2].split(";")
            assert terms[:5] == [str(current_step), str(final), str(ready["cash"]), str(ready["xp"]), "1"], terms
            assert terms[5:] == ["/Game/Classes/Items/Key_Items/Item_DebtVoucher_3Mil.Item_DebtVoucher_3Mil_C",
                                 "/Game/Classes/Items/Item_Bandage.Item_Bandage_C"], terms
            expected = f"{MOUNTED_JOURNAL_QUEST}|{current_step}|{final}|{display}"
        return await verify_guest_quest_row(client, MOUNTED_JOURNAL_QUEST, expected)

    followup = f"{MOUNTED_JOURNAL_FOLLOWUP}|1|{final}|{MOUNTED_JOURNAL_TABLE}"
    stock_id_followup = f"{RUNTIME_JOURNAL_QUEST}|1|{final}|{MOUNTED_JOURNAL_TABLE}"
    await verify_parent(final)
    assert await fixture.action(74, "mounted-view-child") == b"stock-mounted-journal-absent"
    if "debt_before" not in ready:
        assert await fixture.action(74, "mounted-view-stock-id-child") == b"stock-mounted-journal-absent"
    menu, _ = await open_stock_board(fixture, client, identity, after=menu["open"])
    began = time.time()
    target = native_board_contract.menu_target(visit, menu["board"], MOUNTED_JOURNAL_QUEST)
    discarded = None
    interrupt = runtime.read_json(shared / SELECTABLE_SETTINGS).get("interrupt_menu_control") is True
    allow_replay = asyncio.Event()
    transport_request = client.transport.request

    async def lose_turnin_reply(payload, *args, **options):
        nonlocal discarded
        matches = payload.get("action") == "native-quest-turnin" and payload.get("target") == target
        if matches and discarded is not None:
            assert payload["operation_id"] == discarded
            await allow_replay.wait()
        result = await transport_request(payload, *args, **options)
        if matches and discarded is None and result.get("ok") is True:
            discarded = payload["operation_id"]
            if interrupt:
                await interrupt_menu_control(client)
            raise link.ActionTimeout("private lost reply after the stock board payout")
        return result

    def completion():
        return next((row for row in worker_events(client.control, since=began)
                     if row.get("event") == "native_wire_board_interaction" and row.get("state") == "completed"
                     and row.get("quest") == MOUNTED_JOURNAL_QUEST), None)

    voucher_debt = bandage = None
    voucher = "debt_before" in ready
    callback_bonus = ready.get("callback_bonus")
    recovering = voucher or bool(callback_bonus)

    async def read_guest_rewards():
        wallet_tag, cash, _ = (await fixture.action(74)).decode("ascii").split("\t")
        xp_tag, balance, earned = (await fixture.action(74, "xp")).decode("ascii").split("\t")
        assert (wallet_tag, xp_tag) == ("stock-board-guest-wallet", "stock-board-guest-xp")
        return int(cash), int(balance), int(earned)

    if callback_bonus:
        before_cash, before_xp, before_earned = await read_guest_rewards()
    with patch.object(client.transport, "request", new=lose_turnin_reply) if recovering else nullcontext():
        try:
            redeemed = (await fixture.action(74, "mounted-board-turnin")).decode("ascii")
            assert redeemed.startswith(f"stock-board-turnin-pressed\t{MOUNTED_JOURNAL_QUEST}\t"), redeemed
            completed = await verify_parent(native_board_contract.COMPLETE)
            await verify_guest_quest_row(client, MOUNTED_JOURNAL_FOLLOWUP, followup)
            assert await fixture.action(74, "mounted-view-child") == f"stock-mounted-journal-visible\t1\t{final}".encode("ascii")
            if not voucher:
                await verify_guest_quest_row(client, RUNTIME_JOURNAL_QUEST, stock_id_followup)
                assert await fixture.action(74, "mounted-view-stock-id-child") == (
                    f"stock-mounted-journal-visible\t1\t{final}".encode("ascii"))
            if voucher:
                await wait_for(lambda: discarded, "the discarded stock settlement reply", timeout=8)
                expected_debt = ready["debt_before"] - 3_000_000
                async with asyncio.timeout(8):
                    while await fixture.action(74, "voucher-debt") != f"stock-board-voucher-debt\t{expected_debt}".encode():
                        await asyncio.sleep(.1)
                    while True:
                        tag, *bandages = (await fixture.action(74, "voucher-backpack")).decode("ascii").split("\t")
                        assert tag == "stock-board-voucher-backpack"
                        item, text = await guest_reload_row(fixture, objective)
                        assert item == NINE_MM_BALL.item_path
                        if len(bandages) > len(prior_bandages) and int(RELOAD_ROUNDS.search(text)[1]) == 8:
                            break
                        await asyncio.sleep(.1)
                assert len(bandages) == len(prior_bandages) + 1 and set(prior_bandages) <= set(bandages), bandages
                (bandage,) = set(bandages) - set(prior_bandages)
                assert completion() is None, "Reward delivery must precede the replayed turn-in reply"
                voucher_debt = [ready["debt_before"], expected_debt]
        finally:
            allow_replay.set()
        operation = (await wait_for(completion, "the mounted parent turn-in acknowledgement", timeout=8))["operation_id"]
    assert discarded == (operation if recovering else None)
    replay = await client.gameplay_action("native-quest-turnin", operation, target)
    assert (replay.get("step"), replay.get("cash"), replay.get("xp")) == (
        native_board_contract.COMPLETE, ready["cash"], ready["xp"]), replay
    if callback_bonus:
        duplicate = await client.gameplay_action("native-quest-turnin", uuid.uuid4().hex, target)
        assert duplicate == {**replay, "effect": "native_quest_already_settled"}, duplicate
        expected = before_cash + ready["cash"], before_xp + ready["xp"], before_earned + ready["xp"]
        async with asyncio.timeout(8):
            while await read_guest_rewards() != expected:
                await asyncio.sleep(.1)
        assert replay["wallet"] == expected[0]
    children = (MOUNTED_JOURNAL_FOLLOWUP,) if voucher else (MOUNTED_JOURNAL_FOLLOWUP, RUNTIME_JOURNAL_QUEST)
    assert replay["followups"] == [{"quest_id": child, "step": 1, "present": False,
                                   "template": MOUNTED_JOURNAL_TABLE} for child in children], replay
    if voucher_debt:
        assert replay["item_rewards"] == ["/Game/Classes/Items/Item_Bandage.Item_Bandage_C"], replay
        assert (replay["objective_guid"], replay["objective_units_remaining"]) == (objective, 8), replay
        assert await client.gameplay_action("native-quest-turnin", operation, target) == replay
        current = (await fixture.action(74, "voucher-backpack")).decode("ascii").split("\t")[1:]
        assert current == bandages, current
        assert int(RELOAD_ROUNDS.search((await guest_reload_row(fixture, objective))[1])[1]) == 8
    runtime.write_json(shared / "a-mounted-followup-proof.json", {
        **identity, "verified": True, "redeemed": redeemed, "parent": completed, "followup": followup,
        "replay_unchanged": True, "rewards": [ready["cash"], ready["xp"]],
        **({"recovered_callback_payout": discarded == operation} if callback_bonus else {}),
        "turnin_recovered_after_disconnect": interrupt and discarded is not None,
        **({"stock_id_followup": stock_id_followup} if not voucher else {}),
        **({"debt": voucher_debt, "live_bandage_guid": bandage, "lost_reply_recovered": discarded is not None,
            "objective_guid": objective, "objective_units": [9, 8]}
           if voucher_debt else {}),
    })
    await message(shared / "b-mounted-board-cleaned.json", match, timeout=10)
    await wait_for(lambda: client.stock_quest_journal.applied and
                   all(name + "|" not in client.stock_quest_journal.applied
                       for name in (MOUNTED_JOURNAL_QUEST, *children)),
                   "retirement of the test quest chain", timeout=8)
    runtime_ready = await message(shared / "b-runtime-board-enabled.json", match, timeout=10)
    objective = runtime_ready["objective_guid"]
    assert await fixture.action(22, objective) == b"stock_reload_reserve_seeded"
    original = await guest_reload_row(fixture, objective)
    assert original[0] == NINE_MM_BALL.item_path and int(RELOAD_ROUNDS.search(original[1])[1]) == 9
    tag, *prior_bandages = (await fixture.action(74, "voucher-backpack")).decode("ascii").split("\t")
    assert tag == "stock-board-voucher-backpack"
    assert await fixture.action(74, "mounted-runtime-view") == b"stock-runtime-journal-absent"
    runtime_menu, _ = await open_stock_board(fixture, client, identity, after=menu["open"])
    offer = await client.gameplay_action(native_board_contract.CATALOG, uuid.uuid4().hex, runtime_menu["board"])
    catalog = offer[native_board_contract.CATALOG_KEY]
    assert RUNTIME_JOURNAL_QUEST not in catalog.get("templates", {})
    encoded = catalog["displays"][RUNTIME_JOURNAL_QUEST]
    assert encoded.partition("^")[2].split(";")[:4] == ["1", "2", "123", "4"], encoded
    assert "%C3%A9..." in encoded and len(encoded) <= journal.RUNTIME_ROW_LIMIT
    accepted = (await fixture.action(74, "mounted-runtime-board-pick")).decode("ascii")
    assert accepted.startswith(f"stock-board-accept-pressed\t{RUNTIME_JOURNAL_QUEST}\t"), accepted
    step, final = 1, 2

    def runtime_display(current_step):
        frame = client.gameplay.get("host_world", {}).get(journal.KEY, {})
        if frame.get("epoch") != visit or frame.get("rows", {}).get(RUNTIME_JOURNAL_QUEST) != [current_step, final]:
            return None
        assert RUNTIME_JOURNAL_QUEST not in frame.get("templates", {})
        return frame.get("displays", {}).get(RUNTIME_JOURNAL_QUEST)

    display = await wait_for(lambda: runtime_display(step), "the runtime-only quest display from the host", timeout=10)
    assert "Caf%C3%A9%3B mark %7C target 50%25" in display and "First visit%2C confirm.%0AThen report." in display
    assert "%C3%A9..." in display and len(display) <= journal.RUNTIME_ROW_LIMIT
    await verify_guest_quest_row(client, RUNTIME_JOURNAL_QUEST, f"{RUNTIME_JOURNAL_QUEST}|{step}|{final}|{display}")
    assert await fixture.action(74, "mounted-runtime-view") == f"stock-runtime-journal-visible\t{step}\t{final}".encode("ascii")
    runtime.write_json(shared / "a-runtime-journal-verified.json", {**identity, "text": True, "steps": [step, final]})
    ready = await wait_for(lambda: runtime_display(final), "the revised quest ready to turn in", timeout=10)
    assert ready.partition("^")[2].split(";")[:5] == ["2", "2", "123", "4", "0"], ready
    await verify_guest_quest_row(client, RUNTIME_JOURNAL_QUEST, f"{RUNTIME_JOURNAL_QUEST}|{final}|{final}|{ready}")
    redeem_menu, _ = await open_stock_board(fixture, client, identity, after=runtime_menu["open"])
    began = time.time()
    redeemed = (await fixture.action(74, "mounted-runtime-board-turnin")).decode("ascii")
    assert redeemed.startswith(f"stock-board-turnin-pressed\t{RUNTIME_JOURNAL_QUEST}\t"), redeemed

    def redemption():
        return next((row for row in worker_events(client.control, since=began)
                     if (row.get("event"), row.get("state"), row.get("quest"))
                     == ("native_wire_board_interaction", "completed", RUNTIME_JOURNAL_QUEST)), None)

    operation = (await wait_for(redemption, "the revised quest turn-in receipt", timeout=12))["operation_id"]
    target = native_board_contract.menu_target(visit, redeem_menu["board"], RUNTIME_JOURNAL_QUEST)
    receipt = await client.gameplay_action("native-quest-turnin", operation, target)
    assert (receipt.get("step"), receipt.get("cash"), receipt.get("xp")) == (native_board_contract.COMPLETE, 123, 4)
    assert "objective_guid" not in receipt and "objective_units_remaining" not in receipt, receipt
    assert receipt["item_rewards"] == ["/Game/Classes/Items/Item_Bandage.Item_Bandage_C"]
    assert await client.gameplay_action("native-quest-turnin", operation, target) == receipt
    async with asyncio.timeout(8):
        while True:
            _, *bandages = (await fixture.action(74, "voucher-backpack")).decode("ascii").split("\t")
            if len(bandages) > len(prior_bandages):
                break
            await asyncio.sleep(.1)
    assert await guest_reload_row(fixture, objective) == original
    (bandage,) = set(bandages) - set(prior_bandages)
    assert set(prior_bandages) <= set(bandages) and len(bandages) == len(prior_bandages) + 1
    completed = await wait_for(lambda: runtime_display(native_board_contract.COMPLETE),
                               "the revised quest completed in the journal", timeout=10)
    await verify_guest_quest_row(client, RUNTIME_JOURNAL_QUEST,
                                 f"{RUNTIME_JOURNAL_QUEST}|{native_board_contract.COMPLETE}|{final}|{completed}")
    runtime.write_json(shared / "a-runtime-turnin-proof.json", {
        **identity, "verified": True, "operation": operation, "turnin": redeemed, "quote": [123, 4],
        "item": bandage, "objective": objective, "remaining": 9,
    })
    await message(shared / "b-runtime-journal-retired.json", match, timeout=10)
    await wait_for(lambda: client.stock_quest_journal.applied and
                   RUNTIME_JOURNAL_QUEST + "|" not in client.stock_quest_journal.applied,
                   "retirement of the runtime-only entry", timeout=8)
    assert await fixture.action(74, "mounted-runtime-view") == b"stock-runtime-journal-absent"
    runtime.write_json(shared / "a-runtime-journal-proof.json", {
        **identity, "verified": True, "text": True, "steps": [step, final], "retired": True,
        "native_accept": accepted, "verified_quote": [123, 4],
    })


async def prove_host_mounted_journal(shared, fixture, host, identity, checkpoint_unchanged, stock_balances, guest_backpack,
                                     seed_guest_stack):
    settings = runtime.read_json(shared / SELECTABLE_SETTINGS)
    voucher = settings.get("mounted_voucher_turnin") is True
    callback = settings.get("mounted_callback_turnin") is True
    assert not (voucher and callback)
    seed = (await fixture.action(72, "mounted-seed-deposit" if voucher else "mounted-seed")).decode("ascii").split("\t")
    assert len(seed) == 3 and seed[0] == "stock-mounted-journal-seeded", seed
    match = lambda row: quick_slot_match(identity, row)
    runtime.write_json(shared / "b-mounted-journal-seeded.json", {**identity, "steps": list(map(int, seed[1:])), "deposit": voucher})
    await message(shared / "a-mounted-journal-projected.json", match, timeout=22)
    original_frame = host.stock_quest_journal.frame

    def without_mounted_preview(area, epoch):
        frame = original_frame(area, epoch)
        if frame is None or MOUNTED_JOURNAL_QUEST not in frame.get("fallbacks", {}):
            return frame
        return {**frame, "fallbacks": {key: preview for key, preview in frame["fallbacks"].items()
                                       if key != MOUNTED_JOURNAL_QUEST}}

    with patch.object(host.stock_quest_journal, "frame", new=without_mounted_preview):
        advanced = (await fixture.action(72, "mounted-advance")).decode("ascii").split("\t")
        assert advanced == ["stock-mounted-journal-advanced", seed[2]], advanced
        await message(shared / "a-mounted-journal-progressed.json", match, timeout=14)
        assert await fixture.action(72, "mounted-retire") == b"stock-mounted-journal-absent"
        runtime.write_json(shared / "b-mounted-journal-retired.json", identity)
        await message(shared / "a-mounted-journal-proof.json", match, timeout=14)
    assert await fixture.action(72, "mounted-board-enable") == b"stock-mounted-board-enabled"
    runtime.write_json(shared / "b-mounted-board-enabled.json", identity)
    try:
        await message(shared / "a-mounted-board-proof.json", match, timeout=34)
        host_xp, guest_xp, shared_cash = await stock_balances()
        debt = None
        if voucher:
            tag, value = (await fixture.action(72, "voucher-debt")).decode("ascii").split("\t")
            assert tag == "stock-board-voucher-debt" and int(value) >= 3_000_000
            debt = int(value)
            objective = uuid.uuid4().hex.upper()
            assert await seed_guest_stack(objective) == b"stock_reload_reserve_seeded"
        action = "mounted-finish-voucher" if voucher else "mounted-finish"
        if callback:
            action = "mounted-finish-callback"
        finished = (await fixture.action(72, action)).decode("ascii").split("\t")
        assert len(finished) == (6 if callback else 4) and finished[0] == "stock-mounted-journal-finished", finished
        _, stock_cash, stock_xp, *bonus = map(int, finished[1:])
        cash, xp = stock_cash, stock_xp
        if callback:
            assert all(amount > 0 for amount in bonus), bonus
            cash += bonus[0]
            xp += bonus[1]
        runtime.write_json(shared / "b-mounted-board-ready.json", {
            **identity, "cash": cash, "xp": xp, **({"callback_bonus": bonus} if callback else {}),
            **({"debt_before": debt, "objective_guid": objective} if voucher else {}),
        })
        guest = await message(shared / "a-mounted-followup-proof.json", match, timeout=38)
        assert await stock_balances() == (host_xp + xp, guest_xp + xp, shared_cash + cash)
        if callback:
            assert guest["recovered_callback_payout"] and guest["rewards"] == [cash, xp]
            assert await fixture.action(72, "callback") == b"stock-board-turnin-callback\t1"
            runtime.write_json(shared / "b-mounted-callback-proof.json", {
                **identity, "base": [stock_cash, stock_xp], "bonus": bonus,
                "paid": [cash, xp], "dispatches": 1, "recovered_callback_payout": True,
            })
        if voucher:
            assert await fixture.action(72, "voucher-debt") == f"stock-board-voucher-debt\t{debt - 3_000_000}".encode()
            assert guest["debt"] == [debt, debt - 3_000_000] and checkpoint_unchanged()
            assert guest["lost_reply_recovered"]
            retained = await guest_backpack()
            bandage = guest["live_bandage_guid"]
            assert retained[bandage][1] == "/Game/Classes/Items/Item_Bandage.Item_Bandage_C", retained.get(bandage)
            assert (guest["objective_guid"], guest["objective_units"]) == (objective, [9, 8]), guest
            assert retained[objective][1] == NINE_MM_BALL.item_path and int(RELOAD_ROUNDS.search(retained[objective][2])[1]) == 8
            runtime.write_json(shared / "b-mounted-voucher-proof.json", {
                **identity, "verified": True, "debt": guest["debt"], "cash": cash, "xp": xp,
                "live_bandage_guid": bandage,
                "lost_reply_recovered": True,
                "objective_guid": objective, "objective_units": guest["objective_units"],
            })
    finally:
        assert await fixture.action(72, "mounted-board-disable") == b"stock-mounted-board-disabled"
    assert await fixture.action(72, "mounted-retire") == b"stock-mounted-journal-absent"
    assert await fixture.action(72, "mounted-retire-child") == b"stock-mounted-journal-absent"
    if not voucher:
        assert await fixture.action(72, "mounted-retire-stock-id-child") == b"stock-mounted-journal-absent"
    assert checkpoint_unchanged(), "The mounted quest chain changed the disk checkpoint"
    runtime.write_json(shared / "b-mounted-board-cleaned.json", identity)
    assert await fixture.action(72, "mounted-runtime-board-enable") == b"stock-mounted-board-enabled"
    try:
        objective = uuid.uuid4().hex.upper()
        seeded = await seed_guest_stack(objective)
        assert seeded == b"stock_reload_reserve_seeded", seeded
        original = (await guest_backpack())[objective]
        balances = await stock_balances()
        runtime.write_json(shared / "b-runtime-board-enabled.json", {**identity, "objective_guid": objective})
        await message(shared / "a-runtime-journal-verified.json", match, timeout=32)
        assert await fixture.action(72, "mounted-runtime-finish") == b"stock-runtime-journal-ready"
        turned_in = await message(shared / "a-runtime-turnin-proof.json", match, timeout=50)
        assert await stock_balances() == (balances[0] + 4, balances[1] + 4, balances[2] + 123)
        backpack = await guest_backpack()
        assert backpack[turned_in["item"]][1] == "/Game/Classes/Items/Item_Bandage.Item_Bandage_C"
        assert turned_in["objective"] == objective and backpack[objective] == original
        assert int(RELOAD_ROUNDS.search(backpack[objective][2])[1]) == 9
        runtime.write_json(shared / "b-runtime-turnin-proof.json", {
            **identity, "verified": True, "balances_before": balances, "balances_after": await stock_balances(),
            "item": turned_in["item"], "remaining": turned_in["remaining"],
        })
    finally:
        assert await fixture.action(72, "mounted-runtime-board-disable") == b"stock-mounted-board-disabled"
    assert await fixture.action(72, "mounted-runtime-retire") == b"stock-runtime-journal-absent"
    assert checkpoint_unchanged(), "The runtime journal projection changed the disk checkpoint"
    runtime.write_json(shared / "b-runtime-journal-retired.json", identity)
    await message(shared / "a-runtime-journal-proof.json", match, timeout=14)


async def prove_guest_board(shared, fixture, client, identity):
    assert client.wire_board is not None, "The host did not advertise stock board support to the guest"
    await message(shared / "b-stock-board-ready.json",
                  lambda row: quick_slot_match(identity, row), timeout=10)
    received, release = asyncio.Event(), asyncio.Event()
    gameplay_action = client.gameplay_action

    async def hold_catalogue(action, *arguments, **options):
        result = await gameplay_action(action, *arguments, **options)
        if action == native_board_contract.CATALOG and not received.is_set():
            received.set()
            await release.wait()
        return result

    client.gameplay_action = hold_catalogue
    opening = asyncio.create_task(open_stock_board(fixture, client, identity))
    try:
        await asyncio.wait_for(received.wait(), 5)
        initial = client.last_game["sequence"]

        def updating():
            snapshot = client.last_game
            menu = snapshot.get(native_board_contract.MENU_KEY, {})
            if menu.get("state") == "loading" and snapshot["sequence"] > initial:
                return snapshot["sequence"]
            return None

        advanced = await wait_for(updating, "guest status while the stock board catalogue waits", timeout=2)
        release.set()
        menu, interaction = await opening
    finally:
        release.set()
        opening.cancel()
        await asyncio.gather(opening, return_exceptions=True)
        client.gameplay_action = gameplay_action
    selected = (await fixture.action(50, "Jmr_CrossRoads")).decode("utf-8")
    assert selected.startswith("stock-board-accept-pressed\tJmr_CrossRoads\t"), selected
    tag, quest, *_ = selected.split("\t")
    assert tag == "stock-board-accept-pressed" and native_board_contract.quest_id(quest), selected
    receipt = await message(shared / "b-stock-board-accepted.json",
                            lambda row: quick_slot_match(identity, row) and row.get("quest") == quest, timeout=12)
    row = await verify_guest_quest_row(client, quest, receipt["journal_row"])
    evidence = {**identity, "verified": True, "quest": quest, "journal_row": row, "menu": menu,
                "interaction": interaction, "selection": selected, "status_during_catalogue_wait": [initial, advanced]}
    runtime.write_json(shared / "a-stock-board-selection.json", evidence)

    ready = await message(shared / "b-stock-board-objective.json",
                          lambda row: quick_slot_match(identity, row) and row.get("quest") == quest, timeout=12)
    await verify_guest_quest_row(client, quest, ready["journal_row"])
    menu, _ = await open_stock_board(fixture, client, identity, after=menu["open"])

    async def live_xp():
        reply = (await fixture.action(74, "xp")).decode("utf-8")
        tag, balance, earned = reply.split("\t")
        assert tag == "stock-board-guest-xp", reply
        return int(balance), int(earned)

    initial_xp = await live_xp()
    start = time.time()
    turned_in = (await fixture.action(71, quest)).decode("utf-8")
    assert turned_in.startswith(f"stock-board-turnin-pressed\t{quest}\t"), turned_in
    done = await message(shared / "b-stock-board-completed.json",
                         lambda row: quick_slot_match(identity, row) and row.get("quest") == quest, timeout=14)
    journal = await verify_guest_quest_row(client, quest, done["journal_row"])
    async with asyncio.timeout(8):
        while True:
            raw_wallet = (await fixture.action(74)).decode("utf-8")
            tag, cash, debt = raw_wallet.split("\t")
            assert tag == "stock-board-guest-wallet", raw_wallet
            if int(cash) == done["wallet"][1] and int(debt) == client.gameplay.get("shared_debt"):
                break
            await asyncio.sleep(.1)

    def completed():
        return next((event for event in worker_events(client.control, since=start)
                     if event.get("event") == "native_wire_board_interaction" and event.get("state") == "completed"
                     and event.get("quest") == quest and event.get("board") == menu["board"]), None)

    ack = await wait_for(completed, "the guest stock Turn In receipt", timeout=8)
    expected_xp = tuple(value + done["xp"] for value in initial_xp)
    async with asyncio.timeout(8):
        while await live_xp() != expected_xp:
            await asyncio.sleep(.1)
    target = native_board_contract.menu_target(identity["visit"], menu["board"], quest)
    replay = await client.gameplay_action("native-quest-turnin", ack["operation_id"], target)
    assert (replay.get("quest_id"), replay.get("step")) == (quest, native_board_contract.COMPLETE), replay
    # A fresh request goes back to the game and confirms that the row remains completed.
    duplicate = await client.gameplay_action("native-quest-turnin", uuid.uuid4().hex, target)
    assert duplicate["effect"] == "native_quest_already_settled" and duplicate["wallet"] == done["wallet"][1], duplicate
    assert await live_xp() == expected_xp
    evidence["completion"] = {"selection": turned_in, "journal_row": journal,
                              "guest_xp": done["guest_xp"], "live_guest_xp": [initial_xp, expected_xp],
                              "guest_wallet": int(cash), "guest_debt": int(debt), "replay": True}
    runtime.write_json(shared / "a-stock-board-replayed.json", evidence)
    await message(shared / "b-stock-board-replay-verified.json", lambda row: quick_slot_match(identity, row), timeout=10)
    for operation, delta in (("credit", 7), ("debit", -7)):
        expected = done["wallet"][1] + (7 if delta < 0 else 0)
        edited = (await fixture.action(74, operation)).decode("utf-8")
        assert edited == f"stock-board-guest-wallet-edit\t{expected}\t{expected + delta}", edited
        await message(shared / f"b-stock-board-wallet-{operation}.json", lambda row: quick_slot_match(identity, row), timeout=10)
        await wait_for(lambda: client.gameplay.get("shared_wallet") == expected + delta,
                       f"the shared balance after the stock guest {operation}", timeout=8)
        async with asyncio.timeout(8):
            while True:
                readback = (await fixture.action(74)).decode("utf-8").split("\t")
                assert len(readback) == 3 and readback[0] == "stock-board-guest-wallet", readback
                if int(readback[1]) == expected + delta:
                    break
                await asyncio.sleep(.1)
    async with asyncio.timeout(8):
        while True:
            raw_wallet = (await fixture.action(74)).decode("utf-8")
            tag, cash, debt = raw_wallet.split("\t")
            assert tag == "stock-board-guest-wallet", raw_wallet
            if int(cash) == done["wallet"][1] and int(debt) == evidence["completion"]["guest_debt"]:
                break
            await asyncio.sleep(.1)
    runtime.write_json(shared / "a-stock-board-proof.json", {**evidence, "guest_wallet_reported": True})
    await prove_guest_mounted_journal(shared, fixture, client, identity, quest, menu["open"])
    reopened = await message(shared / "b-stock-board-reopened.json",
                             lambda row: quick_slot_match(identity, row), timeout=15)
    await verify_guest_quest_row(client, quest, reopened["journal_row"])
    reopened_menu, _ = await open_stock_board(fixture, client, identity, after=menu["open"])
    assert reopened_menu["board"] == menu["board"]
    prior_xp = await live_xp()
    pressed = (await fixture.action(71, quest)).decode("utf-8")
    assert pressed.startswith(f"stock-board-turnin-pressed\t{quest}\t"), pressed
    repaid = await message(shared / "b-stock-board-reopened-settled.json",
                          lambda row: quick_slot_match(identity, row), timeout=15)
    row = await verify_guest_quest_row(client, quest, repaid["journal_row"])
    expected_xp = tuple(value + done["xp"] for value in prior_xp)
    async with asyncio.timeout(8):
        while await live_xp() != expected_xp:
            await asyncio.sleep(.1)
    runtime.write_json(shared / "a-stock-board-reopened-proof.json", {
        **identity, "verified": True, "quest": quest, "journal_row": row, "selection": pressed,
        "guest_xp": [prior_xp, expected_xp],
    })


async def prove_host_board(shared, fixture, host, identity, character, pawn, checkpoint, engine):
    baseline = checkpoint(engine)["revision"]
    objectives = await fixture.action(72, "mounted-objective-qualification")
    assert objectives == b"stock-objective-qualification-verified", objectives
    assert checkpoint(engine)["revision"] == baseline
    runtime.write_json(shared / "b-stock-objective-qualification.json", {
        **identity, "verified": True, "checkpoint_unchanged": True,
    })
    approach = await fixture.action(51, pawn)
    assert approach.startswith(b"stock-board-approach\t"), approach
    runtime.write_json(shared / "b-stock-board-ready.json", identity)

    def applied_step(step, quest=None):
        return next((row for row in worker_events(host.control) if
                     row.get("event") == "native_board_contract_applied" and row.get("actor") == character
                     and (quest is None or row.get("quest_id") == quest)
                     and (row.get("step") == native_board_contract.COMPLETE) == (step == "completed")), None)

    applied = await wait_for(lambda: applied_step("started"), "the host applying the guest stock quest selection", timeout=17)
    quest = applied["quest_id"]

    def captured(expected):
        base = host.stock_quest_journal.frame(OBSERVATORY, identity["visit"])
        row = base["rows"].get(quest) if base else None
        return row if row and row[0] == expected else None

    step, final = await wait_for(lambda: captured(applied["step"]), "the host stock journal after acceptance", timeout=8)
    receipt = {**identity, "verified": True, "quest": quest, "journal_row": f"{quest}|{step}|{final}",
               "approach": approach.decode("utf-8"), "checkpoint_unchanged": baseline == checkpoint(engine)["revision"]}
    assert receipt["checkpoint_unchanged"], receipt
    runtime.write_json(shared / "b-stock-board-accepted.json", receipt)
    await message(shared / "a-stock-board-selection.json", lambda row: quick_slot_match(identity, row), timeout=14)

    async def stock_balances():
        receipt = (await fixture.action(72, f"{pawn}|{character}")).decode("utf-8")
        tag, *values = receipt.split("\t")
        assert tag == "stock-board-balances" and len(values) == 3, receipt
        return tuple(map(int, values))

    host_before, guest_before, wallet_before = await stock_balances()
    start = time.time()
    objective = (await fixture.action(70, quest)).decode("utf-8")
    assert objective.startswith("stock-board-objective-ready\t"), objective
    tag, identifier, before, expected, raw_cash, raw_xp = objective.split("\t")
    assert (tag, identifier, before, expected) == ("stock-board-objective-ready", quest, "1", "2"), objective
    cash, xp = int(raw_cash), int(raw_xp)
    ready, final = await wait_for(lambda: captured(2), "the host stock journal after objective progress", timeout=8)
    runtime.write_json(shared / "b-stock-board-objective.json",
                       {**identity, "quest": quest, "journal_row": f"{quest}|{ready}|{final}"})
    settled = await wait_for(lambda: applied_step("completed", quest), "stock quest redemption", timeout=18)
    assert (settled["cash"], settled["xp"], settled["wallet"]) == (cash, xp, wallet_before + cash), settled
    complete, final = await wait_for(lambda: captured(native_board_contract.COMPLETE),
                                     "the host stock journal after redemption", timeout=8)

    def guest_reward():
        return next((row for row in worker_events(host.control, since=start)
                     if row.get("event") == "native_resident_quest_xp_applied"
                     and row.get("character_id") == character), None)

    award = await wait_for(guest_reward, "the exact detached guest stock XP receipt", timeout=8)
    balances_after = await stock_balances()
    host_after, guest_after, wallet_after = balances_after
    assert balances_after == (host_before + xp, guest_before + xp, wallet_before + cash), (balances_after, award)
    assert (award["before"], award["after"]) == (guest_before, guest_after), award
    assert baseline == checkpoint(engine)["revision"], "The co-op quest checkpoint changed outside a save boundary"
    runtime.write_json(shared / "b-stock-board-completed.json", {
        **identity, "verified": True, "quest": quest, "journal_row": f"{quest}|{complete}|{final}",
        "checkpoint_unchanged": True, "cash": cash, "xp": xp, "guest_xp": [guest_before, guest_after],
        "host_xp": [host_before, host_after], "wallet": [wallet_before, wallet_after],
    })
    await message(shared / "a-stock-board-replayed.json", lambda row: quick_slot_match(identity, row), timeout=14)
    assert await stock_balances() == balances_after, "Stock balances changed on a duplicate turn-in"
    callback = await fixture.action(72, "callback")
    assert callback == b"stock-board-turnin-callback\t1", callback
    runtime.write_json(shared / "b-stock-board-callback-proof.json", {
        **identity, "verified": True, "quest": quest, "callback_dispatches": 1,
    })
    assert host.party["economy"]["wallet"] == settled["wallet"], "The shared wallet changed on a duplicate turn-in"
    assert sum(row.get("event") == "native_board_contract_applied" and row.get("quest_id") == quest
               and row.get("step") == native_board_contract.COMPLETE
               for row in worker_events(host.control, since=start)) == 1
    runtime.write_json(shared / "b-stock-board-replay-verified.json", identity)
    for operation, expected in (("credit", wallet_after + 7), ("debit", wallet_after)):
        await wait_for(lambda: host.party["economy"]["wallet"] == expected,
                       f"the host receiving the stock guest {operation}", timeout=10)
        assert await stock_balances() == (host_after, guest_after, expected)
        assert baseline == checkpoint(engine)["revision"]
        runtime.write_json(shared / f"b-stock-board-wallet-{operation}.json", identity)
    await message(shared / "a-stock-board-proof.json", lambda row: quick_slot_match(identity, row), timeout=14)
    async def guest_backpack():
        visit = host.control.generation, host.zone_epoch, OBSERVATORY, character, pawn
        return stock_reload_rows(await engine.bridge.capture_guest_inventory(*visit))

    async def seed_guest_stack(guid):
        return await fixture.action(22, quick_slot_arguments(host, character, pawn, guid))

    await prove_host_mounted_journal(shared, fixture, host, identity, lambda: baseline == checkpoint(engine)["revision"],
                                    stock_balances, guest_backpack, seed_guest_stack)

    before = await stock_balances()
    start = time.time()
    reopened = (await fixture.action(70, f"reopen|{quest}")).decode("utf-8")
    assert reopened == f"stock-board-objective-ready\t{quest}\t-10\t2\t{cash}\t{xp}", reopened
    ready, final = await wait_for(lambda: captured(2), "the stock journal after reopening the completed quest", timeout=8)
    runtime.write_json(shared / "b-stock-board-reopened.json", {
        **identity, "quest": quest, "journal_row": f"{quest}|{ready}|{final}",
    })

    def reopened_settlement():
        return next((row for row in worker_events(host.control, since=start)
                     if (row.get("event"), row.get("quest_id"), row.get("step"), row.get("actor"))
                     == ("native_board_contract_applied", quest, native_board_contract.COMPLETE, character)), None)

    paid_again = await wait_for(reopened_settlement, "the new stock payout for the reopened quest", timeout=15)
    after = (before[0] + xp, before[1] + xp, before[2] + cash)
    assert (paid_again["cash"], paid_again["xp"], paid_again["wallet"]) == (cash, xp, after[2]), paid_again
    complete, final = await wait_for(lambda: captured(native_board_contract.COMPLETE),
                                     "the completed journal row for the reopened quest", timeout=8)
    async with asyncio.timeout(8):
        while await stock_balances() != after:
            await asyncio.sleep(.1)
    assert await fixture.action(72, "callback") == b"stock-board-turnin-callback\t1"
    assert baseline == checkpoint(engine)["revision"]
    runtime.write_json(shared / "b-stock-board-reopened-settled.json", {
        **identity, "verified": True, "quest": quest, "journal_row": f"{quest}|{complete}|{final}",
        "balances_before": before, "balances_after": after, "checkpoint_unchanged": True,
    })
    await message(shared / "a-stock-board-reopened-proof.json",
                  lambda row: quick_slot_match(identity, row) and row.get("verified") is True, timeout=12)


async def prove_guest_mission_documents(shared, fixture, client, identity):
    match = lambda row: quick_slot_match(identity, row)
    reports = {}
    send = client.gameplay_action

    async def observe_report(action, operation, target, *args, **kwargs):
        result = await send(action, operation, target, *args, **kwargs)
        if action == native_stock_quest_journal.DIALOGUE:
            body = target.split("@", 3)[-1]
            reports.setdefault(body.split("|", 1)[0], []).append((operation, target, result))
        return result

    with patch.object(client, "gameplay_action", new=observe_report):
        for action, (quest, _) in MISSION_DOCUMENTS.items():
            for before in (0, 1):
                reply = await fixture.action(68, action)
                assert reply.decode("ascii").split("\t") == ["stock-mission-document", quest, str(before), "1"], reply
        proof = await message(shared / "b-stock-mission-documents.json", match, timeout=15)
        for quest, _ in MISSION_DOCUMENTS.values():
            await verify_guest_quest_row(client, quest, proof["rows"][quest])
            await wait_for(lambda: reports.get(quest), f"the report for {quest}", timeout=9)
    for quest, table in MISSION_DOCUMENTS.values():
        (operation, target, reply), = reports.pop(quest)
        assert target.endswith(f"@{quest}|{table}|1"), target
        assert reply[native_stock_quest_journal.DIALOGUE_RESULT]["status"] == "applied", reply
        replay = await send(native_stock_quest_journal.DIALOGUE, operation, target)
        assert replay == reply, (replay, reply)
    assert not reports, reports
    runtime.write_json(shared / "a-stock-mission-documents.json", {**identity, "verified": True, "replayed": True})
    completed = await message(shared / "b-stock-shadow-mission-completed.json", match, timeout=12)
    quest, _ = MISSION_DOCUMENTS["mission-document-stock-id"]
    await verify_guest_quest_row(client, quest, completed["row"])
    runtime.write_json(shared / "a-stock-shadow-mission-completed.json", {**identity, "row": completed["row"]})


async def prove_guest_journal_delta(shared, client, identity):
    matches = lambda row: quick_slot_match(identity, row)
    await message(shared / "b-stock-journal-delta-seeded.json", matches, timeout=14)
    entries = {f"{quest}|1|2|{MOUNTED_JOURNAL_TABLE}" for quest in JOURNAL_DELTA_ROWS}
    await wait_for(lambda: entries <= set(applied_journal_rows(client)),
                   "the full journal baseline in the guest stock save", timeout=14)
    assert client.gameplay_snapshots.journal_row_updates
    counter = "snapshot_journal_deltas_decoded"
    before = client.transport.statistics()[counter]
    runtime.write_json(shared / "a-stock-journal-delta-ready.json", identity)
    first = JOURNAL_DELTA_ROWS[0]
    journal_row = await verify_guest_quest_row(client, first, f"{first}|2|2|{MOUNTED_JOURNAL_TABLE}")
    assert entries - {f"{first}|1|2|{MOUNTED_JOURNAL_TABLE}"} <= set(applied_journal_rows(client))
    count = client.transport.statistics()[counter] - before
    assert count > 0, count
    runtime.write_json(shared / "a-stock-journal-delta-proof.json",
                       {**identity, "decoded": count, "row": journal_row, "verified": True})
    await message(shared / "b-stock-journal-delta-proof.json", matches, timeout=12)


async def prove_host_journal_delta(shared, fixture, host, identity):
    matches = lambda row: quick_slot_match(identity, row)
    try:
        assert await fixture.action(72, "mounted-journal-delta-seed") == b"stock-journal-delta-seeded"
        runtime.write_json(shared / "b-stock-journal-delta-seeded.json", identity)
        await message(shared / "a-stock-journal-delta-ready.json", matches, timeout=18)
        before = host.relay.statistics()
        assert await fixture.action(72, "mounted-journal-delta-step") == b"stock-journal-delta-advanced"
        guest = await message(shared / "a-stock-journal-delta-proof.json", matches, timeout=18)
        after = host.relay.statistics()
        encoded = after["snapshot_journal_deltas_encoded"] - before["snapshot_journal_deltas_encoded"]
        encoded_bytes = after["snapshot_journal_delta_encoded_bytes"] - before["snapshot_journal_delta_encoded_bytes"]
        assert guest.get("verified") and encoded > 0 and encoded_bytes > 0, (guest, encoded, encoded_bytes)
    finally:
        assert await fixture.action(72, "mounted-journal-delta-clear") == b"stock-journal-delta-cleared"
    runtime.write_json(shared / "b-stock-journal-delta-proof.json", {
        **identity, "verified": True, "encoded": encoded, "encoded_bytes": encoded_bytes, "row": guest["row"],
    })


async def prove_guest_simmi(shared, fixture, client, identity):
    match = lambda row: quick_slot_match(identity, row)
    assert await fixture.action(74, "mounted-ensure") == b"stock-mounted-journal-mounted"
    await message(shared / "b-stock-simmi-ready.json", match, timeout=12)
    await prove_guest_mission_documents(shared, fixture, client, identity)
    await prove_guest_journal_delta(shared, client, identity)
    async def interact():
        async with asyncio.timeout(8):
            while (opened := await fixture.action(67)) in BOARD_INTERACT_RETRY:
                await asyncio.sleep(.1)
        assert opened == b"stock-simmi-interact", opened
        return opened

    interaction = b""
    try:
        interaction = await interact()
        start = time.time()
        async with asyncio.timeout(12):
            while (activation := await fixture.action(68, "activate-quests")) == b"stock-simmi-waiting-dialogue":
                await asyncio.sleep(.1)
        assert activation == b"stock-simmi-activation-pressed\t3\t1\t1\t1", activation
        settled = await message(shared / "b-stock-simmi-dialogue.json", match, timeout=15)
        rows = {}
        for quest, (step, final) in settled["quests"].items():
            rows[quest] = await verify_guest_quest_row(client, quest, f"{quest}|{step}|{final}|{MOUNTED_JOURNAL_TABLE}")

        events = await wait_for(
            lambda: rows if (len(rows := [row for row in worker_events(client.control, since=start)
                                         if row.get("event") == "native_stock_dialogue_relayed"]) == 3) else None,
            "the three stock dialogue outcomes acknowledged by the host", timeout=8,
        )
        assert all(row["status"] == "applied" for row in events), events
        record = native_stock_quest_journal.DialogueInput(
            (identity["session"], identity["visit"], identity["scope"], OBSERVATORY, identity["pawn"]),
            events[0]["sequence"], f"{MOUNTED_JOURNAL_QUEST}|{MOUNTED_JOURNAL_TABLE}|1",
        )
        operation = events[0]["operation_id"]
        replay = await client.gameplay_action(record.action, operation, record.target)
        assert record.verifies(replay[record.result_key], identity["character"], operation), replay
        assert replay[record.result_key]["status"] == events[0]["status"], replay
        runtime.write_json(shared / "a-stock-simmi-dialogue-proof.json", {
            **identity, "verified": True, "rows": rows, "activation_count": len(events), "replayed": True,
        })
        ready = await message(shared / "b-stock-simmi-turnin-ready.json", match, timeout=12)
        eligible = (MOUNTED_JOURNAL_QUEST, MOUNTED_JOURNAL_COMPANION)
        for quest in eligible:
            await verify_guest_quest_row(client, quest, f"{quest}|2|2|{MOUNTED_JOURNAL_TABLE}")
        assert MOUNTED_JOURNAL_FOLLOWUP + "|" not in client.stock_quest_journal.applied
        await fixture.action(73)
        interaction = await interact()

        turnin_start = time.time()
        send = client.gameplay_action
        receipts_by_operation = {}
        reported = {}
        lost = set()

        async def lose_one_receipt(action, operation, target, *args, **kwargs):
            if action == native_stock_quest_journal.DIALOGUE:
                _, _, sequence, body = target.split("@", 3)
                reported[int(sequence)] = body
            reply = await send(action, operation, target, *args, **kwargs)
            if action != native_stock_quest_journal.DIALOGUE_TURNIN:
                return reply
            original = receipts_by_operation.setdefault(operation, reply)
            assert reply == original, (reply, original)
            if target.endswith("|" + MOUNTED_JOURNAL_COMPANION) and operation not in lost:
                lost.add(operation)
                raise TimeoutError("Discard the first companion quest receipt after settlement")
            return reply

        with patch.object(client, "gameplay_action", new=lose_one_receipt):
            async with asyncio.timeout(12):
                while (pressed := await fixture.action(68, "turn-in-quest")) == b"stock-simmi-waiting-dialogue":
                    await asyncio.sleep(.1)
            parts = pressed.decode("ascii").split("\t")
            assert len(parts) == 10 and parts[:8] == ["stock-simmi-turnins-pressed", "2", "2", "2", "1", "1", "7", "1"], pressed
            selections = parts[8:]
            selected = [native_stock_quest_journal.dialogue_turnin_selection(target) for target in selections]
            assert all(selected) and tuple(quest for _, quest in selected) == eligible, pressed
            speaker = selected[0][0]
            assert selected[1][0] == speaker and native_board_contract.board_matches_map(speaker, OBSERVATORY), pressed

            paid = await message(shared / "b-stock-simmi-turnin-paid.json", match, timeout=16)
            assert paid["speaker"] == speaker and paid["rewards"] == ready["rewards"]
            completed = {}
            for quest in eligible:
                completed[quest] = await verify_guest_quest_row(client, quest,
                    f"{quest}|{native_board_contract.COMPLETE}|2|{MOUNTED_JOURNAL_TABLE}")
            followup = f"{MOUNTED_JOURNAL_FOLLOWUP}|1|2|{MOUNTED_JOURNAL_TABLE}"
            await verify_guest_quest_row(client, MOUNTED_JOURNAL_FOLLOWUP, followup)
            if ready["stock_id_followup"]:
                await verify_guest_quest_row(client, RUNTIME_JOURNAL_QUEST, ready["stock_id_followup"])
            started = {
                MOUNTED_DIALOGUE_START: f"{MOUNTED_DIALOGUE_START}|1|2|{MOUNTED_JOURNAL_TABLE}",
                STOCK_DIALOGUE_START: f"{STOCK_DIALOGUE_START}|1|2",
            }
            for quest, expected in started.items():
                await verify_guest_quest_row(client, quest, expected)

            def receipts():
                rows = [row for row in worker_events(client.control, since=turnin_start)
                        if row.get("event") == "native_dialogue_turnin_relayed"]
                return rows if len(rows) == len(eligible) else None

            results = await wait_for(receipts, "the two stock dialogue turn-in receipts", timeout=8)
            expected_bodies = (
                f"!flags|{DIALOGUE_FLAG}:7",
                "!note|" + DIALOGUE_NOTE_PREFIX + DIALOGUE_NOTE_SECTIONS[0],
                "!note|" + DIALOGUE_NOTE_PREFIX + DIALOGUE_NOTE_SECTIONS[1],
                f"!rep|2:{DIALOGUE_REP_DELTA}",
                f"!flags|{SCRIPTED_DIALOGUE_FLAG}:1",
                # The stock clue actor also writes its authored empty journal entry.
                "!note|#;;",
                f"{MOUNTED_DIALOGUE_START}|{MOUNTED_JOURNAL_TABLE}|1",
                f"{STOCK_DIALOGUE_START}|/Game/Classes/Libraries/DataTables/Quests_DT.Quests_DT|1",
            )

            def starts_relayed():
                relayed = [row for row in worker_events(client.control, since=turnin_start)
                           if row.get("event") == "native_stock_dialogue_relayed"]
                by_body = {}
                for row in relayed:
                    body = reported[row["sequence"]]
                    by_body.setdefault(body, []).append(row)
                if all(body in by_body for body in expected_bodies):
                    return by_body
                return None

            try:
                relayed = await wait_for(starts_relayed,
                                         "the authored flags, pages, reputation and two quest activations", timeout=8)
            except AssertionError as error:
                raise AssertionError((str(error), {key: value[:120] for key, value in reported.items()})) from error
        assert set(relayed) == set(expected_bodies), [body[:120] for body in relayed]
        assert all(len(rows) == 1 for rows in relayed.values()), {body[:120]: len(rows) for body, rows in relayed.items()}
        flag_receipt, first_page, second_page, rep_receipt, clue_receipt, clue_note, *activation_receipts = (
            relayed[body][0] for body in expected_bodies
        )
        assert all(result["status"] == "applied" for result in results), results
        assert results[1]["sequence"] == results[0]["sequence"] + 1, results
        assert results[1]["operation_id"] != results[0]["operation_id"], results
        assert lost == {results[1]["operation_id"]}, lost

        assert [row["sequence"] for row in (flag_receipt, first_page, second_page)] == list(
            range(results[0]["sequence"] - 3, results[0]["sequence"]))
        assert rep_receipt["sequence"] == results[-1]["sequence"] + 1
        assert clue_receipt["sequence"] == rep_receipt["sequence"] + 1
        assert clue_note["sequence"] == clue_receipt["sequence"] + 1
        assert [row["sequence"] for row in activation_receipts] == [clue_note["sequence"] + 1, clue_note["sequence"] + 2]
        scope = (identity["session"], identity["visit"], identity["scope"], OBSERVATORY, identity["pawn"])
        effects = (
            (flag_receipt, f"!flags|{DIALOGUE_FLAG}:7"),
            (first_page, "!note|" + DIALOGUE_NOTE_PREFIX + DIALOGUE_NOTE_SECTIONS[0]),
            (second_page, "!note|" + DIALOGUE_NOTE_PREFIX + DIALOGUE_NOTE_SECTIONS[1]),
            (rep_receipt, f"!rep|2:{DIALOGUE_REP_DELTA}"),
            (clue_receipt, f"!flags|{SCRIPTED_DIALOGUE_FLAG}:1"),
            (clue_note, "!note|#;;"),
        )
        for receipt, body in effects:
            report = native_stock_quest_journal.DialogueInput(scope, receipt["sequence"], body)
            operation = receipt["operation_id"]
            replay = await client.gameplay_action(report.action, operation, report.target)
            assert report.verifies(replay[report.result_key], identity["character"], operation), replay
            assert replay[report.result_key]["status"] == receipt["status"], replay
        expected_flags = {f"!{DIALOGUE_FLAG}|7", f"!{SCRIPTED_DIALOGUE_FLAG}|1"}
        await wait_for(lambda: expected_flags <= set((client.stock_quest_journal.applied or "").split(",")),
                       "the stock response and clue receiver flags read back from the guest save", timeout=8)
        await wait_for(lambda: dialogue_reputation(client.guest_reputation.applied) == paid["reputation"],
                       "canonical faction reputation projected to the guest", timeout=8)
        page = await wait_for(lambda: dialogue_page((client.stock_quest_journal.applied or "").split(",")),
                              "the merged stock journal page verified in the guest save", timeout=8)
        assert page == paid["page"]
        for result, selection in reversed(list(zip(results, selections, strict=True))):
            turnin = native_stock_quest_journal.DialogueTurnIn(scope, result["sequence"], selection)
            replay = await client.gameplay_action(turnin.action, result["operation_id"], turnin.target)
            assert replay == receipts_by_operation[result["operation_id"]], replay
        runtime.write_json(shared / "a-stock-simmi-turnin-proof.json", {
            **identity, "verified": True, "speaker": speaker, "completions": completed,
            "followup": followup, "rewards": paid["rewards"], "replayed": True, "lost_receipt_recovered": True,
            "stock_id_followup": ready["stock_id_followup"],
            "activations": started, "operations": [row["sequence"] for row in (*results, *activation_receipts)],
            "campaign_flag": {DIALOGUE_FLAG: 7}, "faction_reputation": {DIALOGUE_REPUTATION: paid["reputation"]},
            "merged_narrative": page, "note_replayed": True, "scripted_flag": {SCRIPTED_DIALOGUE_FLAG: 1},
        })
        await message(shared / "b-stock-simmi-dialogue-retired.json", match, timeout=12)
        await wait_for(lambda: client.stock_quest_journal.applied is not None and
                       all(not entry.startswith(SIMMI_QUEST + "|")
                           for entry in client.stock_quest_journal.applied.split(",")),
                       "the Fine Vintage row to clear before the ordinary Simmi offer", timeout=8)
        async with asyncio.timeout(5):
            while await fixture.action(74, "mounted-view-stock-id-child") != b"stock-mounted-journal-absent":
                await asyncio.sleep(.1)
        await fixture.action(73)
        interaction = await interact()
        responses = []
        async with asyncio.timeout(16):
            while True:
                result = (await fixture.action(68)).decode("utf-8")
                if result.startswith("stock-simmi-board\t"):
                    break
                if result != "stock-simmi-waiting-dialogue":
                    assert result in {"stock-simmi-introduction-pressed", "stock-simmi-jobs-pressed"}, result
                    responses.append(result)
                await asyncio.sleep(.1)
        _, opened, board = result.split("\t")
        assert board == SIMMI_BOARD and int(opened) > 0, result
        assert "stock-simmi-jobs-pressed" in responses, responses
        selected = (await fixture.action(69)).decode("utf-8")
        if not selected.startswith(f"stock-board-accept-pressed\t{SIMMI_QUEST}\t{opened}\t"):
            screen = client.wire_board.stock_open
            runtime.write_json(shared / "a-stock-simmi-accept-edge.json", {
                **identity, "result": selected, "open": int(opened),
                "projected_offer": screen is not None and SIMMI_QUEST in screen.offers,
                "status": client.last_game.get(native_board_contract.MENU_KEY),
                "quest_row": (await fixture.action(74, "mounted-view-stock-id-child")).decode("utf-8"),
            })
            raise AssertionError(selected)
        settled = await message(shared / "b-stock-simmi-accepted.json", match, timeout=12)
        entry = await verify_guest_quest_row(client, SIMMI_QUEST, settled["journal_row"])
        runtime.write_json(shared / "a-stock-simmi-proof.json", {
            **identity, "verified": True, "board": board, "responses": responses, "selection": selected, "journal_row": entry,
        })
    finally:
        if interaction == b"stock-simmi-interact":
            closed = await fixture.action(73)
            assert closed == b"stock-simmi-closed", closed


async def prove_host_simmi(shared, fixture, host, identity, character, pawn, checkpoint, engine):
    match = lambda row: quick_slot_match(identity, row)
    baseline = checkpoint(engine)["revision"]
    assert await fixture.action(72, "mounted-ensure") == b"stock-mounted-journal-mounted"
    start = time.time()
    approach = (await fixture.action(66, pawn)).decode("utf-8")
    tag, x, y, z, before_xp, after_xp = approach.split("\t")
    assert tag == "stock-simmi-approach" and int(after_xp) == max(int(before_xp), 3), approach
    runtime.write_json(shared / "b-stock-simmi-ready.json", {**identity, "approach": [x, y, z]})
    def mission_rows():
        frame = host.stock_quest_journal.frame(OBSERVATORY, identity["visit"])
        if not frame:
            return None
        rows = {}
        for quest, table in MISSION_DOCUMENTS.values():
            progress = frame["rows"].get(quest)
            source = frame.get("templates", {}).get(quest)
            if not progress or progress[0] != 1 or (source and source != table):
                return None
            rows[quest] = "|".join((quest, *map(str, progress), *([source] if source else [])))
        return rows

    documents = await wait_for(mission_rows, "stock and mounted document assignments in the host journal", timeout=18)
    for action, (quest, source) in MISSION_DOCUMENTS.items():
        if action != "mission-document":
            assert documents[quest].endswith("|" + source), documents
    runtime.write_json(shared / "b-stock-mission-documents.json", {**identity, "rows": documents})
    await message(shared / "a-stock-mission-documents.json", match, timeout=18)
    quest, table = MISSION_DOCUMENTS["mission-document-stock-id"]
    _, _, final, _ = documents[quest].split("|")
    assert await fixture.action(72, "mounted-complete-document-stock-id") == b"stock-mounted-document-completed"

    def completed_document():
        frame = host.stock_quest_journal.frame(OBSERVATORY, identity["visit"])
        return (frame and frame["rows"].get(quest) == [-10, int(final)]
                and frame.get("templates", {}).get(quest) == table)

    await wait_for(completed_document, "the mounted table after the stock document's quest completes", timeout=12)
    completed = f"{quest}|-10|{final}|{table}"
    runtime.write_json(shared / "b-stock-shadow-mission-completed.json", {**identity, "row": completed})
    result = await message(shared / "a-stock-shadow-mission-completed.json", match, timeout=12)
    assert result["row"] == completed
    await prove_host_journal_delta(shared, fixture, host, identity)
    assert baseline == checkpoint(engine)["revision"]
    quests = {quest: [1, 2] for quest in (MOUNTED_JOURNAL_QUEST, MOUNTED_JOURNAL_FOLLOWUP, FUEL_TANK_QUEST)}

    def table_quests():
        frame = host.stock_quest_journal.frame(OBSERVATORY, identity["visit"])
        return frame and all(frame["rows"].get(quest) == value and
                             frame.get("templates", {}).get(quest) == MOUNTED_JOURNAL_TABLE
                             for quest, value in quests.items())

    await wait_for(table_quests, "all stock dialogue activations in the host journal", timeout=30)
    runtime.write_json(shared / "b-stock-simmi-dialogue.json", {**identity, "quests": quests})
    await message(shared / "a-stock-simmi-dialogue-proof.json", match, timeout=24)
    assert table_quests() and baseline == checkpoint(engine)["revision"]

    async def balances():
        raw = (await fixture.action(72, f"{pawn}|{character}")).decode("ascii")
        tag, *values = raw.split("\t")
        assert tag == "stock-board-balances" and len(values) == 3, raw
        return tuple(map(int, values))

    before_host, before_guest, before_wallet = await balances()
    before_rep = await wait_for(lambda: host.last_game.get("native-resident-reputation"),
                                "the host faction reputation baseline", timeout=8)
    before_rep = dialogue_reputation(before_rep)
    assert await fixture.action(72, "mounted-retire-child") == b"stock-mounted-journal-absent"
    offers = {
        MOUNTED_JOURNAL_QUEST: "mounted-finish",
        MOUNTED_JOURNAL_COMPANION: "mounted-finish-companion",
    }
    rewards = {}
    for quest, action in offers.items():
        tag, final, cash, xp = (await fixture.action(72, action)).decode("ascii").split("\t")
        assert tag == "stock-mounted-journal-finished" and final == "2"
        rewards[quest] = [int(cash), int(xp)]
    settings = runtime.read_json(shared / SELECTABLE_SETTINGS)
    stock_id_followup = None if settings.get("mounted_voucher_turnin") else (
        f"{RUNTIME_JOURNAL_QUEST}|1|2|{MOUNTED_JOURNAL_TABLE}")
    runtime.write_json(shared / "b-stock-simmi-turnin-ready.json", {
        **identity, "rewards": rewards, "stock_id_followup": stock_id_followup,
    })

    def turnins():
        rows = [row for row in worker_events(host.control, since=start)
                if row.get("event") == "native_board_contract_applied"
                and row.get("step") == native_board_contract.COMPLETE]
        return rows if len(rows) == len(offers) else None

    payouts = await wait_for(turnins, "both mounted stock dialogue turn-ins on the host", timeout=18)
    assert [row["quest_id"] for row in payouts] == list(offers), payouts
    speaker = payouts[0]["board"]
    total_cash = total_xp = 0
    for payout in payouts:
        cash, xp = rewards[payout["quest_id"]]
        total_cash += cash
        total_xp += xp
        assert (payout["actor"], payout["board"], payout["cash"], payout["xp"], payout["wallet"]) == (
            character, speaker, cash, xp, before_wallet + total_cash), payout
    after_rep = before_rep + DIALOGUE_REP_DELTA
    await wait_for(lambda: dialogue_reputation(host.last_game.get("native-resident-reputation")) == after_rep,
                   "the stock faction reputation adjustment on the host", timeout=8)
    def narrative():
        frame = host.stock_quest_journal.frame(OBSERVATORY, identity["visit"])
        return dialogue_page(frame.get("notes", [])) if frame else None

    page = await wait_for(narrative, "one stock journal page containing both guest-authored sections", timeout=8)
    runtime.write_json(shared / "b-stock-simmi-turnin-paid.json", {
        **identity, "speaker": speaker, "rewards": rewards, "reputation": after_rep, "page": page,
    })
    await message(shared / "a-stock-simmi-turnin-proof.json", match, timeout=24)
    assert dialogue_reputation(host.last_game.get("native-resident-reputation")) == after_rep
    assert narrative() == page

    def completed():
        frame = host.stock_quest_journal.frame(OBSERVATORY, identity["visit"])
        return frame and all(frame["rows"].get(quest) == [native_board_contract.COMPLETE, 2] for quest in offers) and (
            frame["rows"].get(MOUNTED_JOURNAL_FOLLOWUP) == [1, 2]
            and (not stock_id_followup or (frame["rows"].get(RUNTIME_JOURNAL_QUEST) == [1, 2]
                 and frame.get("templates", {}).get(RUNTIME_JOURNAL_QUEST) == MOUNTED_JOURNAL_TABLE))
            and frame["rows"].get(MOUNTED_DIALOGUE_START) == [1, 2]
            and frame["rows"].get(STOCK_DIALOGUE_START) == [1, 2]
            and frame.get("flags", {}).get(DIALOGUE_FLAG) == 7
            and frame.get("flags", {}).get(SCRIPTED_DIALOGUE_FLAG) == 1
            and frame.get("templates", {}).get(MOUNTED_DIALOGUE_START) == MOUNTED_JOURNAL_TABLE)

    assert completed() and baseline == checkpoint(engine)["revision"]
    assert len(turnins() or []) == 2
    assert await balances() == (before_host + total_xp, before_guest + total_xp, before_wallet + total_cash)
    for action in ("mounted-retire", "mounted-retire-child", "mounted-retire-companion",
                   "mounted-retire-dialogue-start", "mounted-retire-dialogue-stock",
                   "mounted-retire-dialogue-stock-id", "mounted-retire-document-stock-id"):
        assert await fixture.action(72, action) == b"stock-mounted-journal-absent"
    if stock_id_followup:
        assert await fixture.action(72, "mounted-retire-stock-id-child") == b"stock-mounted-journal-absent"
    runtime.write_json(shared / "b-stock-simmi-dialogue-retired.json", identity)

    def accepted():
        return next((row for row in worker_events(host.control, since=start)
                     if (row.get("event"), row.get("actor"), row.get("board"), row.get("quest_id"))
                     == ("native_board_contract_applied", character, SIMMI_BOARD, SIMMI_QUEST)), None)

    result = await wait_for(accepted, "the Fine Vintage acceptance from Simmi's stock dialogue", timeout=28)

    def journal():
        frame = host.stock_quest_journal.frame(OBSERVATORY, identity["visit"])
        row = frame["rows"].get(SIMMI_QUEST) if frame else None
        return row if row and row[0] == result["step"] else None

    step, final = await wait_for(journal, "Fine Vintage in the host stock journal", timeout=8)
    assert step > 0 and baseline == checkpoint(engine)["revision"]
    evidence = {**identity, "verified": True, "quest": SIMMI_QUEST, "board": SIMMI_BOARD,
                "journal_row": f"{SIMMI_QUEST}|{step}|{final}", "checkpoint_unchanged": True}
    runtime.write_json(shared / "b-stock-simmi-accepted.json", evidence)
    await message(shared / "a-stock-simmi-proof.json", match, timeout=14)


async def await_npc_fixture(fixture, action, key, *waiting, reputation_restore=False):
    tag, columns, timeout = {
        75: ("stock-npc-identity-ready", 4, 15),
        76: ("stock-npc-identity-observed", 4, 15),
        77: ("stock-npc-identity-retired", 2, 10),
        78: ("stock-npc-identity-retired", 2, 10),
        79: ("stock-npc-barter-staged", 9, 10),
        80: ("stock-npc-barter-opened", 6, 10),
        81: ("stock-npc-barter-confirmed", 4, 12),
        82: ("stock-npc-barter-host", 8, 10),
        83: ("stock-npc-barter-guest", 7, 12),
    }[action]
    if reputation_restore:
        tag, columns = "stock-npc-barter-reputation-restored", 2
    if action == 79 and "|seed-player|" in key:
        tag, columns = "stock-npc-barter-guest-seeded", 2
    if action == 82 and key.endswith("|baseline"):
        tag, columns = "stock-npc-barter-baseline", 1
    if action == 83 and key.endswith("|close"):
        tag, columns, timeout = "stock-npc-barter-closed", 2, 8
    if action == 83 and key.endswith("|busy"):
        tag, columns, timeout = "stock-npc-barter-busy", 2, 8
    if action == 83 and key.endswith("|closed-settled"):
        tag, columns = "stock-npc-barter-closed-settled", 5
    row = None
    catalog_states = []
    try:
        async with asyncio.timeout(timeout):
            while True:
                row = (await fixture.action(action, key)).decode("utf-8")
                status = row.partition("\t")[0]
                if status == "stock_npc_barter_waiting_catalog" and (not catalog_states or row != catalog_states[-1]):
                    catalog_states = [*catalog_states[-3:], row]
                if status not in waiting and status != "zone_fixture_pause_lease_unavailable":
                    break
                await asyncio.sleep(.12)
    except TimeoutError as error:
        detail = f"Stock NPC identity action {action} timed out with reply {row!r}"
        if catalog_states:
            session = fixture.worker.last_game.get("native_resident_barter_session")
            deferred = [event.get("reason") for event in worker_events(fixture.worker.control)
                        if event.get("event") == "native_resident_guest_barter_deferred"]
            detail += f"; catalog states {catalog_states!r}; worker session {session!r}; deferred {deferred[-3:]!r}"
        raise TimeoutError(detail) from error
    fields = row.split("\t")
    if len(fields) != columns or fields[0] != tag:
        raise RuntimeError(f"Stock NPC identity action {action} returned {row!r}")
    return fields


def npc_barter_receipt(row, source, expected_wallet):
    _, guid, stock, acquired, quantity, wallet, kept, *sold = row
    assert guid == source and re.fullmatch(r"[A-F0-9]{32}", acquired) and acquired != source, row
    assert [int(stock), int(quantity), int(wallet), int(kept)] == [5, 3, expected_wallet, 7], row
    receipt = {"source": guid, "stock": int(stock), "acquired": acquired, "quantity": int(quantity),
               "wallet": int(wallet), "guest_kept": int(kept)}
    if sold:
        sold_guid, = sold
        assert re.fullmatch(r"[A-F0-9]{32}", sold_guid) and sold_guid not in (guid, acquired), row
        receipt["sold"] = sold_guid
    return receipt


def npc_barter_reputation(value):
    if value == "-":
        return None
    assert re.fullmatch(r"-?(?:0|[1-9][0-9]{0,9})", value), value
    signed = int(value)
    assert -(2**31) <= signed < 2**31, value
    return signed


async def restore_npc_barter_reputation(fixture, key):
    async with asyncio.timeout(8):
        while (raw := (await fixture.action(82, f"{key}|restore")).decode("utf-8")) == "zone_fixture_pause_lease_unavailable":
            await asyncio.sleep(.12)
    if raw == "stock_npc_barter_reputation_not_staged":
        return raw, None
    tag, _, value = raw.partition("\t")
    assert tag == "stock-npc-barter-reputation-restored", raw
    return tag, npc_barter_reputation(value)


async def prove_guest_npc_barter(shared, fixture, identity, key, client=None):
    from . import native_resident_barter, native_resident_barter_guest

    match = lambda row: quick_slot_match(identity, row) and row.get("key") == key
    opening = None
    failure = None
    received, release, replayed = asyncio.Event(), asyncio.Event(), asyncio.Event()
    gameplay_action = client.gameplay_action if client is not None else None
    bridge_command = client.bridge.command if client is not None else None
    first_settlement = None

    async def hold_exchange(action, *arguments, **options):
        result = await gameplay_action(action, *arguments, **options)
        if action == native_resident_barter.EXCHANGE and not received.is_set():
            received.set()
            await release.wait()
        return result

    async def drop_first_settlement_ack(action, *arguments, **options):
        nonlocal first_settlement
        result = await bridge_command(action, *arguments, **options)
        if action == native_resident_barter_guest.SETTLE and result["status"] == "accepted":
            if first_settlement is None:
                first_settlement = arguments
                raise TimeoutError("stock barter fixture lost the local settlement acknowledgement")
            assert arguments == first_settlement
            replayed.set()
        return result

    try:
        async with asyncio.timeout(45):
            staged = await message(shared / "b-stock-npc-barter-staged.json", match, timeout=10)
            source, before = staged["source"], staged["wallet"]
            arguments = f"{key}|{source}"
            player_stack = staged["guest_source"]
            seeded = await await_npc_fixture(fixture, 79, f"{key}|seed-player|{player_stack}",
                                             "stock_npc_barter_waiting_stock_link")
            assert seeded == ["stock-npc-barter-guest-seeded", player_stack], seeded
            opening_retries = ("stock_npc_barter_waiting_stock_link", "stock_npc_barter_waiting_approach",
                               "stock_npc_barter_waiting_reputation")
            refused = await await_npc_fixture(fixture, 80, arguments, *opening_retries)
            _, alert = await await_npc_fixture(fixture, 83, f"{key}|busy", "stock_npc_barter_waiting_busy_alert")
            runtime.write_json(shared / "a-stock-npc-barter-busy.json", {
                **identity, "key": key, "screen": refused[-1], "alert": alert,
            })
            await message(shared / "b-stock-npc-barter-released.json", match, timeout=10)
            opened = await await_npc_fixture(fixture, 80, arguments, *opening_retries)
            _, offered, value, relation, owned_save, screen = opened
            assert offered == source and npc_barter_reputation(value) == staged["reputation_staged"], opened
            assert 0 <= int(relation) <= 2 and owned_save and screen != refused[-1], opened
            opening = {
                **identity, "key": key, "source": source, "reputation_staged": npc_barter_reputation(value),
                "reputation_save": owned_save, "stock_disposition": int(relation), "stock_screen": screen,
            }
            runtime.write_json(shared / "a-stock-npc-barter-opened.json", opening)
            if client is not None:
                client.gameplay_action = hold_exchange
                client.bridge.command = drop_first_settlement_ack
            confirmed = await await_npc_fixture(fixture, 81, arguments, "stock_npc_barter_waiting_catalog")
            price = int(confirmed[3])
            assert confirmed[1] == source and int(confirmed[2]) == before and 0 < price <= before, confirmed
            runtime.write_json(shared / "a-stock-npc-barter-confirmed.json", {
                **identity, "key": key, "source": source, "price": price,
            })
            host = await message(shared / "b-stock-npc-barter-settled.json", match, timeout=12)
            if client is not None:
                await asyncio.wait_for(received.wait(), 5)
                assert (await await_npc_fixture(fixture, 83, f"{key}|close"))[1] == "closed"
                await wait_for(lambda: not client.last_game.get(native_resident_barter_guest.SESSION),
                               "the stock barter window to close while its exchange reply waits", timeout=4)
                release.set()
                await asyncio.wait_for(replayed.wait(), 6)
                raw = await await_npc_fixture(fixture, 83, f"{key}|closed-settled", "stock_npc_barter_waiting_guest_commit")
                label, acquired, quantity, wallet, kept = raw
                assert label == "stock-npc-barter-closed-settled"
                observed = {**host["settlement"], "acquired": acquired, "quantity": int(quantity),
                            "wallet": int(wallet), "guest_kept": int(kept)}
            else:
                raw = await await_npc_fixture(fixture, 83, arguments, "stock_npc_barter_waiting_catalog",
                                              "stock_npc_barter_waiting_guest_commit")
                observed = {**host["settlement"], **npc_barter_receipt(raw, source, before - price)}
            assert host["settlement"]["sold"] != player_stack
            assert observed == host["settlement"], (observed, host)
            runtime.write_json(shared / "a-stock-npc-barter-settled.json", {
                **identity, "key": key, "settlement": observed,
            })
    except BaseException as error:
        failure = error
        raise
    finally:
        release.set()
        if client is not None:
            client.gameplay_action = gameplay_action
            client.bridge.command = bridge_command
        try:
            closed = await await_npc_fixture(fixture, 83, f"{key}|close")
            assert closed[1] in {"closed", "already-closed", "no-screen"}, closed
            runtime.write_json(shared / "a-stock-npc-barter-closed.json", {
                **identity, "key": key, "close": closed[1], "stock_screen": opening and opening["stock_screen"],
            })
        except (AssertionError, RuntimeError, TimeoutError, OSError) as close_error:
            if failure is None:
                raise
            failure.add_note(f"Stock barter fixture cleanup failed with {close_error!r}")

    restored = await message(shared / "b-stock-npc-barter-restored.json", match, timeout=12)
    original = restored["reputation_restored"]
    assert original == staged["reputation_before"], (restored, staged)
    expected = "-" if original is None else str(original)
    raw = await await_npc_fixture(
        fixture, 83, f"{key}|restored|{expected}", "stock_npc_barter_waiting_reputation_restore", reputation_restore=True,
    )
    assert npc_barter_reputation(raw[1]) == original, raw
    runtime.write_json(shared / "a-stock-npc-barter-proof.json", {
        **opening, "verified": True, "price": price, "settlement": observed, "busy_alert": alert,
        "reputation_restored": original, "closed_before_exchange_reply": client is not None,
        "closed_settlement_replayed": replayed.is_set(),
    })


async def prove_host_npc_barter(shared, fixture, identity, key, checkpoint, engine):
    match = lambda row: quick_slot_match(identity, row) and row.get("key") == key
    revision = checkpoint(engine)["revision"]
    staging = None
    try:
        async with asyncio.timeout(45):
            staged = await await_npc_fixture(fixture, 79, key, "stock_npc_barter_waiting_stock_link")
            _, source, cash, x, y, z, old_rep, staged_rep, player_stack = staged
            assert re.fullmatch(r"[A-F0-9]{32}", source) and int(cash) >= 6000, staged
            assert re.fullmatch(r"[A-F0-9]{32}", player_stack) and player_stack != source, staged
            assert npc_barter_reputation(staged_rep) == 1100, staged
            staging = {
                **identity, "key": key, "source": source, "wallet": int(cash), "approach": [float(x), float(y), float(z)],
                "reputation_staged": npc_barter_reputation(staged_rep), "reputation_before": npc_barter_reputation(old_rep),
                "guest_source": player_stack,
            }
            stock_menu = await await_npc_fixture(fixture, 80, f"{key}|{source}")
            runtime.write_json(shared / "b-stock-npc-barter-staged.json", staging)
            try:
                refused = await message(shared / "a-stock-npc-barter-busy.json", match, timeout=20)
                assert refused["alert"] and refused["screen"] and stock_menu[-1]
            finally:
                closed = await await_npc_fixture(fixture, 83, f"{key}|close")
                assert closed[1] == "closed", closed
            # The host's own stock menu can compact empty slots from prior drops.
            # Read the exact backpack after that menu closes and before the guest trades.
            await await_npc_fixture(fixture, 82, f"{key}|baseline")
            assert revision == checkpoint(engine)["revision"]
            runtime.write_json(shared / "b-stock-npc-barter-released.json", staging)
            confirmed = await message(shared / "a-stock-npc-barter-confirmed.json", match, timeout=20)
            price = confirmed["price"]
            assert confirmed["source"] == source and 0 < price <= int(cash), confirmed
            raw = await await_npc_fixture(fixture, 82, key, "stock_npc_barter_waiting_host_commit")
            observed = npc_barter_receipt(raw, source, int(cash) - price)
            assert revision == checkpoint(engine)["revision"]
            runtime.write_json(shared / "b-stock-npc-barter-settled.json", {
                **identity, "key": key, "settlement": observed,
            })
            guest = await message(shared / "a-stock-npc-barter-settled.json", match, timeout=12)
            assert guest["settlement"] == observed, guest
    finally:
        restore_tag, original = await restore_npc_barter_reputation(fixture, key)
        if staging is not None:
            assert restore_tag == "stock-npc-barter-reputation-restored" and original == staging["reputation_before"]
            runtime.write_json(shared / "b-stock-npc-barter-restored.json", {
                **identity, "key": key, "reputation_restored": original,
            })

    await message(shared / "a-stock-npc-barter-proof.json", match, timeout=12)
    assert revision == checkpoint(engine)["revision"]
    runtime.write_json(shared / "b-stock-npc-barter-proof.json", {
        **identity, "key": key, "verified": True, "price": price, "settlement": observed,
        "host_backpack_unchanged": True, "checkpoint_unchanged": True,
        "reputation_staged": staging["reputation_staged"], "reputation_restored": original,
    })


async def stock_corpse_sample(fixture, action, key):
    async with asyncio.timeout(8):
        while True:
            raw = await fixture.action(action, f"{key}|corpse-state")
            if raw not in {b"stock_npc_corpse_waiting_ragdoll", b"stock_npc_identity_shot_target_unavailable",
                           b"zone_fixture_pause_lease_unavailable"}:
                break
            await asyncio.sleep(.1)
    tag, actor, alive, capsule, trader, menu, *coordinates = raw.decode().split("\t")
    assert tag == "stock-npc-corpse-state" and {alive, menu} <= {"true", "false"}, raw
    pose = tuple(map(float, coordinates))
    assert len(pose) == 6 and all(map(math.isfinite, pose)), raw
    return dict(actor=actor, alive=alive == "true", capsule=int(capsule), trader_box=int(trader),
                trader_menu=menu == "true", root=pose[:3], body=pose[3:])


async def prove_npc_corpse(shared, fixture, identity, key, *, host):
    side, action = ("b", 77) if host else ("a", 76)
    prefix = f"{side}-stock-npc-corpse"
    match = lambda row: quick_slot_match(identity, row) and row.get("key") == key
    before = await message(shared / f"{prefix}-living.json", match)
    died = await stock_corpse_sample(fixture, action, key)
    living = before["state"]
    assert living["alive"] and living["capsule"] > 0 and not died["alive"] and living["actor"] == died["actor"], (before, died)
    if not host and identity["map"] == OBSERVATORY and os.environ.get(STOCK_NPC_BARTER_FLAG) == "1":
        assert living["trader_box"] > 0, before
    runtime.write_json(shared / f"{prefix}-dead.json", {**identity, "key": key, "state": died})
    drag = identity["map"] == CROSSROADS and os.environ.get(STOCK_FLAYER_FLAG) == "1"
    if host:
        await message(shared / "a-stock-npc-corpse-dead.json", match, timeout=8)
        verb, expected = ("corpse-grab", b"stock-npc-corpse-grabbed") if drag else (
            "corpse-impulse", b"stock-npc-corpse-impulsed")
        received = await fixture.action(action, f"{key}|{verb}")
        assert received == expected, received
    else:
        moved = await message(shared / "b-stock-npc-corpse-moved.json", match, timeout=12)
    samples = []
    try:
        async with asyncio.timeout(8):
            while True:
                after = await stock_corpse_sample(fixture, action, key)
                horizontal = math.dist(died["body"][:2], after["body"][:2])
                samples.append(after)
                if horizontal >= 100 and (host or math.dist(after["body"], moved["state"]["body"]) <= 75):
                    break
                await asyncio.sleep(.15)
        runtime.write_json(shared / f"{prefix}-moved.json", {**identity, "key": key, "state": after})
        if host:
            await message(shared / "a-stock-npc-corpse-moved.json", match, timeout=10)
    finally:
        runtime.write_json(shared / f"{prefix}-samples.json", {**identity, "key": key, "samples": samples})
        if drag and host:
            released = await fixture.action(action, f"{key}|corpse-release")
            assert released == b"stock-npc-corpse-released", released
    assert after["actor"] == died["actor"] and not after["alive"] and math.dist(after["root"], living["root"]) <= 12
    assert after["capsule"] == 0 and after["trader_box"] in (-1, 0) and not after["trader_menu"], (before, died, after)
    runtime.write_json(shared / f"{prefix}-proof.json", {**identity, "key": key, "verified": True,
                       "before": living, "dead": died, "moved": after})


async def prove_guest_npc_ballistic(shared, fixture, client, identity, key, *, fatal=False):
    match = lambda row: quick_slot_match(identity, row) and row["key"] == key
    case = "npc-ballistic"
    initial = fingerprint(client.bridge.process.profile)
    baseline = await message(shared / f"b-stock-{case}-baseline.json", match, timeout=12)
    rounds = tuple(baseline["rounds"])
    assert len(rounds) == 2 and rounds[0] == rounds[1] + 1 and rounds[1] >= 0, baseline
    if fatal:
        state = await stock_corpse_sample(fixture, 76, key)
        runtime.write_json(shared / "a-stock-npc-corpse-living.json", {**identity, "key": key, "state": state})
    guid, target = baseline["guid"], f"npc:{int(key[-4:], 16)}"
    scope = (identity["session"], identity["visit"], identity["scope"], identity["map"], identity["pawn"])
    relay = client.guest_personal_actions
    send = relay._send
    rejected = {}

    async def observe_send(worker, record):
        retry = await send(worker, record)
        if retry or worker is not client or record.scope != scope or relay.current_scope(worker) != scope:
            return retry
        if isinstance(record, native_resident_combat.ShotInput) and record.body == f"{guid}|{rounds[0]}|{rounds[1]}":
            firing = record.sequence
        elif isinstance(record, native_resident_combat.ContactInput):
            firing, item, actor, *_ = native_resident_combat.parse_body(record.action, record.body, record.sequence)
            if (item, actor) != (guid, target):
                return retry
        else:
            return retry
        operation = record.operation(worker.bridge.input_namespace)
        if fatal:
            runtime.write_json(shared / f"a-stock-npc-defeat-send-{record.sequence}.json",
                               {"action": record.action, "body": record.body, "operation": operation})
        for event in reversed(worker_events(worker.control)):
            if (event.get("event"), event.get("sequence"), event.get("operation_id")) == (
                    f"{record.event}_rejected", record.sequence, operation):
                rejected.setdefault(firing, {"action": record.action, "body": record.body, "event": event})
                break
        return retry

    with patch.object(relay, "_send", observe_send):
        verb = "fatal-fire" if fatal else "fire"
        stock = await fixture.action(76, f"{key}|{verb}|{guid}")
        fields = stock.decode("ascii").split("\t")
        assert len(fields) == 5 and fields[:2] == ["stock-npc-identity-shot", target] and fields[3:] == list(map(str, rounds)), stock
        sequence = int(fields[2])
        runtime.write_json(shared / f"a-stock-{case}-fired.json", {**identity, "key": key, "shot": sequence})
        if fatal:
            trace = ""
            try:
                async with asyncio.timeout(5):
                    while True:
                        trace = (await fixture.action(76, f"{key}|flight|{sequence}")).decode("utf-8")
                        if "|impact=" in trace or "|no-contact|" in trace:
                            break
                        await asyncio.sleep(.1)
            finally:
                runtime.write_json(shared / "a-stock-npc-defeat-flight.json", {
                    **identity, "key": key, "shot": sequence, "trace": trace,
                })
            assert "|awaiting-npc-reference" in trace, ("The fatal stock hit did not exercise deferred identity", trace)

        def outcome():
            if refusal := rejected.get(sequence):
                evidence = {**identity, "key": key, "shot": sequence, "guid": guid, "target": target, **refusal}
                runtime.write_json(shared / f"a-stock-{case}-rejected.json", evidence)
                raise AssertionError(("Stock spawned NPC shot or contact terminally rejected", evidence))
            try:
                row = runtime.read_json(shared / f"b-stock-{case}-applied.json")
            except (FileNotFoundError, PermissionError):
                return None
            return row["contact"] if match(row) else None

        receipt = await wait_for(outcome, "the host result for the exact spawned NPC shot", timeout=17)
    details = native_resident_combat.parse_body(
        native_resident_combat.CONTACT, receipt["contact"], receipt["sequence"])
    assert details[:3] == (sequence, guid, target), receipt
    assert receipt["effect"] == ("defeated" if fatal else "damaged"), receipt
    if fatal:
        assert len(details) == 7, details
        before, after = map(float, details[6].split(","))
        assert before == 1 and after <= 0, details
    requested = f"{identity['session']}@{identity['visit']}@{receipt['sequence']}@{receipt['contact']}"
    replay = await client.gameplay_action(native_resident_combat.CONTACT, receipt["operation_id"], requested)
    assert replay[native_resident_combat.ContactInput.result_key] == receipt, replay
    assert fingerprint(client.bridge.process.profile) == initial
    runtime.write_json(shared / f"a-stock-{case}-replayed.json", {**identity, "key": key, "contact": receipt})


async def prove_host_npc_ballistic(shared, fixture, host, identity, pawn, key, *, fatal=False, weapon=None):
    match = lambda row: quick_slot_match(identity, row) and row["key"] == key
    case = "npc-ballistic"
    if weapon is None:
        checked = await message(shared / "b-stock-shot-contact-proof.json",
                                lambda row: quick_slot_match(identity, row), timeout=5)
        previous = checked["contact"]
        _, guid, *_ = native_resident_combat.parse_body(
            native_resident_combat.CONTACT, previous["contact"], previous["sequence"])
        assert checked["rounds_after"] == 6
        before_rounds = checked["rounds_after"]
    else:
        guid, before_rounds = weapon
    assert before_rounds > 0
    rounds = (before_rounds, before_rounds - 1)
    target = f"npc:{int(key[-4:], 16)}"

    async def health(verb="health"):
        raw = await fixture.action(77, f"{key}|{verb}")
        fields = raw.decode("ascii").split("\t")
        assert len(fields) == 4 and fields[:2] == ["stock-npc-identity-health", target] and fields[3] in {"0", "1"}, raw
        return float(fields[2]), fields[3] == "1"

    before, credited = await health("stage-host-survival" if fatal else "health")
    assert math.isfinite(before) and before > 0 and not credited
    if fatal:
        assert before == 2000
        state = await stock_corpse_sample(fixture, 77, key)
        runtime.write_json(shared / "b-stock-npc-corpse-living.json", {**identity, "key": key, "state": state})
    runtime.write_json(shared / f"b-stock-{case}-baseline.json",
                       {**identity, "key": key, "guid": guid, "rounds": rounds})
    fired = await message(shared / f"a-stock-{case}-fired.json", match, timeout=18)

    def applied():
        (visit, _, _), receipts = host.resident_combat.completed.get(identity["character"], ((None, None, None), {}))
        if visit is None or (visit.session, visit.epoch, visit.area, visit.pawn) != (
                identity["session"], identity["visit"], identity["map"], pawn):
            return None
        shot = receipts.get(fired["shot"], (None, {}))[1].get(native_resident_combat.ShotInput.result_key)
        if not shot or shot["shot"] != f"{guid}|{rounds[0]}|{rounds[1]}":
            return None
        for _, result in receipts.values():
            contact = result.get(native_resident_combat.ContactInput.result_key)
            if contact and contact["contact"].startswith(f"{fired['shot']}|{guid}|{target}|"):
                return contact
        return None

    receipt = await wait_for(applied, "the settled contact on the same spawned NPC", timeout=14)
    after, credited = await health()
    assert credited and (after <= 0 if fatal else 0 < after < before), (before, after, credited, receipt)
    assert receipt["effect"] == ("defeated" if fatal else "damaged"), receipt
    runtime.write_json(shared / f"b-stock-{case}-applied.json", {**identity, "key": key, "contact": receipt})
    repeated = await message(shared / f"a-stock-{case}-replayed.json", match, timeout=14)
    assert repeated["contact"] == receipt and await health() == (after, True), repeated
    runtime.write_json(shared / f"b-stock-{case}-proof.json", {
        **identity, "verified": True, "key": key, "target": target, "shot": fired["shot"], "contact": receipt,
        "health_before": before, "health_after": after, "guest_credit": True,
        "rounds_before": rounds[0], "rounds_after": rounds[1],
    })


async def prove_guest_npc_identity(shared, fixture, identity, client=None, *, barter_client=None):
    match = lambda row: quick_slot_match(identity, row)
    ready = await message(shared / "b-stock-npc-identity-ready.json", match, timeout=18)
    key = ready["key"]
    observed = await await_npc_fixture(fixture, 76, key, "stock_npc_identity_waiting_replica")
    _, shared_key, item_class, replica = observed
    assert (shared_key, item_class) == (key, ready["npc_class"]), observed
    runtime.write_json(shared / "a-stock-npc-identity-observed.json", {**identity, "key": key, "actor": replica})
    if identity["map"] == OBSERVATORY and os.environ.get(STOCK_NPC_BARTER_FLAG) == "1":
        from ._native_stock_door_live_fixture import run_optional

        await run_optional(shared, identity, "a", prove_guest_npc_barter(shared, fixture, identity, key, barter_client),
                           name="npc-barter", area=identity["map"])
    if client is not None:
        from ._native_stock_door_live_fixture import run_optional

        if identity["map"] == OBSERVATORY and os.environ.get(STOCK_SPAWNED_NPC_MELEE_FLAG) == "1":
            await run_optional(shared, identity, "a", prove_guest_melee_npc_identity(shared, fixture, client, identity, key),
                               name="npc-melee", area=identity["map"], timeout=30)
        buckshot = os.environ.get("SILVERFISH_COOP_NATIVE_STOCK_BUCKSHOT_PROOF") == "1"
        await run_optional(shared, identity, "a", prove_guest_npc_ballistic(shared, fixture, client, identity, key, fatal=not buckshot),
                           name="npc-ballistic", area=identity["map"], requires="shot-contact" if identity["map"] == OBSERVATORY else None)
        if not buckshot:
            await run_optional(shared, identity, "a", prove_npc_corpse(shared, fixture, identity, key, host=False),
                               name="npc-corpse", area=identity["map"], requires="npc-ballistic")
        if buckshot:
            from ._native_stock_buckshot_proof_fixture import verify_guest

            await run_optional(shared, identity, "a", verify_guest(shared, fixture, client, identity, key),
                               name="buckshot", area=identity["map"], requires="npc-ballistic", timeout=32)
    await message(shared / "b-stock-npc-identity-retired.json", match, timeout=14)
    retired = await await_npc_fixture(fixture, 78, key, "stock_npc_identity_waiting_retirement")
    assert retired == ["stock-npc-identity-retired", key], retired
    runtime.write_json(shared / "a-stock-npc-identity-proof.json", {
        **identity, "verified": True, "key": key, "class": item_class, "local_actor": replica,
    })


async def prove_host_npc_identity(shared, fixture, identity, checkpoint, engine, host=None, pawn=None, *, weapon=None):
    match = lambda row: quick_slot_match(identity, row)
    baseline = checkpoint(engine)["revision"]
    result = await await_npc_fixture(fixture, 75, "", "stock_npc_identity_waiting_roster",
                                    "stock_npc_identity_waiting_marker")
    _, key, item_class, actor = result
    assert re.fullmatch(r"[A-F0-9]{32}", key), result
    ready = {**identity, "key": key, "npc_class": item_class, "actor": actor}
    runtime.write_json(shared / "b-stock-npc-identity-ready.json", ready)
    replica = await message(shared / "a-stock-npc-identity-observed.json", match, timeout=18)
    assert replica["key"] == key, replica
    if identity["map"] == OBSERVATORY and os.environ.get(STOCK_NPC_BARTER_FLAG) == "1":
        from ._native_stock_door_live_fixture import run_optional

        await run_optional(shared, identity, "b", prove_host_npc_barter(shared, fixture, identity, key, checkpoint, engine),
                           name="npc-barter", area=identity["map"])
    if host is not None:
        from ._native_stock_door_live_fixture import run_optional

        if identity["map"] == OBSERVATORY and os.environ.get(STOCK_SPAWNED_NPC_MELEE_FLAG) == "1":
            await run_optional(shared, identity, "b", prove_host_melee_npc_identity(shared, fixture, host, identity, pawn, key),
                               name="npc-melee", area=identity["map"], timeout=30)
        buckshot = os.environ.get("SILVERFISH_COOP_NATIVE_STOCK_BUCKSHOT_PROOF") == "1"
        await run_optional(shared, identity, "b", prove_host_npc_ballistic(shared, fixture, host, identity, pawn, key, fatal=not buckshot, weapon=weapon),
                           name="npc-ballistic", area=identity["map"], requires="shot-contact" if identity["map"] == OBSERVATORY else None)
        if not buckshot:
            await run_optional(shared, identity, "b", prove_npc_corpse(shared, fixture, identity, key, host=True),
                               name="npc-corpse", area=identity["map"], requires="npc-ballistic")
        if buckshot:
            from ._native_stock_buckshot_proof_fixture import verify_host

            await run_optional(shared, identity, "b",
                               verify_host(shared, fixture, host, engine, identity, pawn, key, checkpoint),
                               name="buckshot", area=identity["map"], requires="npc-ballistic", timeout=32)
    retired = await await_npc_fixture(fixture, 77, key, "stock_npc_identity_waiting_retirement")
    assert retired == ["stock-npc-identity-retired", key], retired
    runtime.write_json(shared / "b-stock-npc-identity-retired.json", ready)
    await message(shared / "a-stock-npc-identity-proof.json", match, timeout=14)
    assert baseline == checkpoint(engine)["revision"]
    runtime.write_json(shared / "b-stock-npc-identity-proof.json", {**ready, "verified": True, "checkpoint_unchanged": True})


async def prove_stock_flayer_defeat(shared, fixture, identity, *, client=None, engine=None, host=None,
                                    pawn=None, checkpoint=None):
    folder = shared / "crossroads-flayer"
    folder.mkdir(exist_ok=True)
    if client is not None:
        await prove_guest_npc_identity(folder, fixture, identity, client)
    else:
        guid = quick_slot_proof(shared)["host"]["guid"]
        before = rounds_after_crossroads(shared)
        try:
            await prove_host_npc_identity(folder, fixture, identity, checkpoint, engine, host, pawn, weapon=(guid, before))
        finally:
            visit = identity["session"], identity["visit"], CROSSROADS, identity["character"], pawn
            rows = stock_reload_rows(await engine.bridge.capture_guest_inventory(*visit))
            rounds = int(RELOAD_ROUNDS.search(rows[guid][2])[1])
            runtime.write_json(shared / "b-stock-flayer-weapon-after.json", {**identity, "rounds": rounds})
    tag = "b" if host is not None else "a"
    for name in ("npc-ballistic", "npc-corpse"):
        path = folder / f"{tag}-stock-{name}-outcome.json"
        assert runtime.read_json(path)["verified"], path
    spawn = runtime.read_json(folder / "b-stock-npc-identity-ready.json")
    assert spawn["npc_class"] == "/Game/Classes/NPCs/NPC_Flayer.NPC_Flayer_C", spawn


async def prove_restored_flayer_combat(shared, fixture, identity, *, client=None, engine=None, host=None,
                                       pawn=None, checkpoint=None):
    from types import SimpleNamespace

    from ._native_stock_dock_combat_proof_fixture import fixture_reply, loadout_sample, read_dock_flight

    host_side = host is not None
    match = lambda row: quick_slot_match(identity, row)
    origin_file = shared / "b-restored-flayer-origin.json"
    settings = runtime.read_json(shared / "native-selectable-role-settings.json")
    delayed_health = settings.get("delayed_flayer_health", False)
    area = identity["map"]
    assert area == CROSSROADS
    status_side, status_action = ("b", 75) if host_side else ("a", 76)

    async def capture_status(key, phase):
        raw = await fixture.action(status_action, f"natural-status|{key}")
        status = raw.decode("ascii", errors="replace")
        runtime.write_json(shared / f"{status_side}-restored-flayer-{phase}.json",
                           {**identity, "key": key, "status": status})
        return status

    if host_side:
        baseline, original = checkpoint(engine)["revision"], fingerprint(engine.profile, engine.session_directory)
        fresh = settings.get("fresh_flayer_spawn") is True
        stage = await fixture_reply(fixture, 75, "spawned-flayer" if fresh else "natural-flayer", retry=(
            b"stock_flayer_fixture_waiting_cohort", b"stock_flayer_fixture_waiting_new_stock_controller",
            b"stock_npc_identity_waiting_marker"), timeout=18)
        tag, key, npc_class, actor, spawner, approach = stage.decode("ascii").split("\t")
        assert tag == "stock-npc-identity-ready" and npc_class == "/Game/Classes/NPCs/NPC_Flayer.NPC_Flayer_C", stage
        assert spawner.startswith(f"{CROSSROADS}.CrossRoads_P:PersistentLevel.AI_Spawner_Squad_BP_C_"), stage
        raw = await fixture_reply(fixture, 75, f"natural-loadout|loadout|{uuid.uuid4().hex.upper()}",
                                  retry=(b"stock_flayer_fixture_waiting_detached_guest",))
        loadout = loadout_sample(raw)
        moved = await fixture_reply(fixture, 75, f"natural-approach|{approach}")
        assert moved == b"stock-flayer-guest-approached", moved
        runtime.write_json(origin_file, {**identity, "key": key, "actor": actor, "spawner": spawner,
                                        "class": npc_class, "loadout": loadout, "approach": approach,
                                        "origin": "stock-spawn" if fresh else "antfarm-restore"})
        await message(shared / "a-restored-flayer-approached.json", match, timeout=12)
        await capture_status(key, "nearby")
        if delayed_health:
            deferred = await message(shared / "a-restored-flayer-health-deferred.json", match, timeout=20)
            assert deferred["key"] == key, deferred
            assert await fixture.action(75, f"natural-baseline|{key}") == b"stock-flayer-health-released"
        seen = await message(shared / "a-restored-flayer-ready.json", match, timeout=27)
        assert seen["key"] == key, seen
    else:
        origin = await message(origin_file, match, timeout=28)
        key, loadout = origin["key"], origin["loadout"]
        guid, rounds = loadout["guid"], loadout["rounds"]
        stage = "seed-loadout" if loadout["source"] == "seeded" else "match-loadout"
        ready = await fixture_reply(fixture, 76, f"natural-loadout|{stage}|{guid}",
                                    retry=(b"dock_fixture_waiting_loadout_projection",))
        assert loadout_sample(ready)["rounds"] == rounds
        await fixture_reply(fixture, 76, f"natural-loadout|equip|{guid}")
        ready = await fixture_reply(fixture, 76, f"natural-loadout|read-equipped|{guid}", retry=(b"dock_fixture_waiting_",))
        assert ready == f"stock-dock-equip-ready\t{guid}\t{rounds}".encode("ascii"), ready
        moved = await fixture_reply(fixture, 76, f'natural-approach|{origin["approach"]}')
        assert moved == b"stock-flayer-guest-approached", moved
        await capture_status(key, "approached")
        if delayed_health:
            deferred = await fixture_reply(fixture, 76, f"natural-baseline|{key}", retry=(
                b"stock_flayer_fixture_waiting_health_identity",), timeout=16)
            assert deferred == b"stock-flayer-health-deferred", deferred
            runtime.write_json(shared / "a-restored-flayer-health-deferred.json", {**identity, "key": key})
        try:
            _, seen_key, npc_class, actor = await await_npc_fixture(fixture, 76, key, "stock_npc_identity_waiting_replica")
        except TimeoutError:
            await capture_status(key, "timeout")
            raise
        assert (seen_key, npc_class) == (key, origin["class"])
        report = await capture_status(key, "ready-status")
        actor_name = actor.rsplit(".", 1)[-1]
        sample = next(row for row in report.split("\t") if row.startswith(f"{actor_name}:"))
        guest_health = float(sample.partition(":health=")[2].split(":", 1)[0])
        assert guest_health > 0, report
        runtime.write_json(shared / "a-restored-flayer-ready.json",
                           {**identity, "key": key, "actor": actor, "health": guest_health})
    guid, rounds = loadout["guid"], loadout["rounds"]
    target = f"npc:{int(key[-4:], 16)}"

    async def health():
        raw = await fixture.action(77, f"{key}|health")
        tag, contact, hp, credit = raw.decode("ascii").split("\t")
        assert (tag, contact) == ("stock-npc-identity-health", target) and credit in ("0", "1"), raw
        assert math.isfinite(float(hp)), raw
        return float(hp), credit == "1"

    if host_side:
        hp_before, _ = await health()
        assert hp_before > 0 and seen["health"] == math.ceil(hp_before), (seen, hp_before)
        hit_series = []
    else:
        before = fingerprint(client.bridge.process.profile)
        shot_fixture = SimpleNamespace(action=lambda _, sequence: fixture.action(76, f"{key}|{sequence}"))
    for attempt in range(rounds):
        flight_file = shared / f"a-restored-flayer-shot-{attempt}.json"
        result_file = shared / f"b-restored-flayer-shot-{attempt}.json"
        if host_side:
            fired = await message(flight_file, match, timeout=18)
            flight = fired["flight"]
            shot = flight["shot"]
            if flight["actor"] != seen["actor"]:
                runtime.write_json(result_file, {**identity, "shot": shot, "miss": True})
                continue
            assert flight["reportable"], fired

            def applied():
                (visit, _, _), receipts = host.resident_combat.completed.get(identity["character"], ((None, None, None), {}))
                if not visit or (visit.session, visit.epoch, visit.area, visit.pawn) != (
                        identity["session"], identity["visit"], area, pawn):
                    return None
                spent = receipts.get(shot, (None, {}))[1].get(native_resident_combat.ShotInput.result_key)
                if not spent or spent["shot"] != f"{guid}|{rounds - attempt}|{rounds - attempt - 1}":
                    return None
                for _, result in receipts.values():
                    contact = result.get(native_resident_combat.ContactInput.result_key)
                    if contact and contact["contact"].startswith(f"{shot}|{guid}|{target}|"):
                        return contact
                return None

            receipt = await wait_for(applied, "the exact stock-restored Flayer contact", timeout=8)
            after, credited = await health()
            assert after < hp_before and receipt["effect"] in ("damaged", "defeated"), (hp_before, after, receipt)
            if receipt["effect"] == "defeated":
                assert after <= 0 and credited, (after, credited, receipt)
            hit_series.append({"before": hp_before, "after": after, "receipt": receipt})
            hp_before = after
            await capture_status(key, f"contact-{attempt}")
            runtime.write_json(result_file, {**identity, "shot": shot, "receipt": receipt})
        else:
            try:
                raw = await fixture_reply(fixture, 76, f"{key}|fire|{guid}", retry=(
                    b"native_resident_shot_fixture_input_busy", b"native_resident_shot_fixture_target_lane_unavailable"), timeout=9)
            except (AssertionError, TimeoutError):
                await capture_status(key, f"blocked-{attempt}")
                raise
            row = raw.decode("ascii").split("\t")
            assert len(row) == 5 and row[:2] == ["stock-npc-identity-shot", target], raw
            shot, loaded, remaining = map(int, row[2:])
            assert (loaded, remaining) == (rounds - attempt, rounds - attempt - 1), raw
            flight = await read_dock_flight(shot_fixture, shot)
            await capture_status(key, f"contact-{attempt}")
            runtime.write_json(flight_file, {**identity, "flight": flight})
            response = await message(result_file, match, timeout=14)
            assert response["shot"] == shot, response
            if response.get("miss"):
                assert flight["actor"] != actor, flight
                continue
            receipt = response["receipt"]
        if receipt["effect"] == "defeated":
            break
    else:
        raise AssertionError("The stock-restored Flayer survived the guest's magazine")

    async with asyncio.timeout(10):
        while True:
            corpse = await stock_corpse_sample(fixture, 77 if host_side else 76, key)
            if not corpse["alive"] and corpse["capsule"] == 0:
                break
            await asyncio.sleep(.1)
    if not host_side:
        request = f"{identity['session']}@{identity['visit']}@{receipt['sequence']}@{receipt['contact']}"
        replay = await client.gameplay_action(native_resident_combat.CONTACT, receipt["operation_id"], request)
        assert replay[native_resident_combat.ContactInput.result_key] == receipt
        assert fingerprint(client.bridge.process.profile) == before
        runtime.write_json(shared / "a-restored-flayer-defeated.json", {**identity, "key": key, "receipt": receipt,
                           "corpse": corpse, "verified": True})
        return
    guest = await message(shared / "a-restored-flayer-defeated.json", match, timeout=14)
    assert guest["key"] == key and guest["receipt"] == receipt
    assert (await health())[0] == hp_before
    assert_checkpoint_unchanged(engine, checkpoint, baseline, original)
    runtime.write_json(shared / "b-restored-flayer-defeated.json", {**identity, "key": key, "hits": hit_series,
                       "corpse": corpse, "verified": True})


async def stock_host_prop_fixture(fixture, action):
    async with asyncio.timeout(10):
        while (raw := await fixture.action(action, "local")) == b"zone_fixture_pause_lease_unavailable":
            await asyncio.sleep(.1)
    rows = raw.decode("ascii").split("\t")
    tag = {93: "stock-host-prop-grabbed", 94: "stock-host-prop-sample", 95: "stock-host-prop-released",
           189: "stock-host-prop-impulsed"}[action]
    assert rows[:2] == [tag, STOCK_HOST_PROP_ACTOR], (action, raw)
    if action != 94:
        assert len(rows) == 2, raw
        return
    assert len(rows) == 27 and all(value in {"0", "1"} for value in (*rows[8:12], rows[13])), raw
    position_rotation = tuple(map(float, rows[17:23]))
    assert all(math.isfinite(value) for value in position_rotation), raw
    network = dict(location=position_rotation[:3], rotation=position_rotation[3:],
                   sleeping=rows[23] == "1", physics=rows[24] == "1", dormancy=int(rows[25]), awake=int(rows[26]))
    values = tuple(map(float, rows[2:8]))
    velocity = tuple(map(float, rows[14:17]))
    assert all(math.isfinite(value) for value in (*values, *velocity)) and rows[12] in {"0", "1", "2", "3"}, raw
    return dict(actor=rows[1], location=values[:3], rotation=values[3:], held=rows[8] == "1",
                replicated=rows[9] == "1", movement=rows[10] == "1", local_grip=rows[11] == "1",
                role=int(rows[12]), owned=rows[13] == "1", velocity=velocity, network=network)


def stock_prop_enrolled_and_free(pose, *, host):
    return (pose["role"] == (3 if host else 1) and pose["movement"] and (pose["replicated"] or not host)
            and not pose["held"] and not pose["owned"] and not pose["local_grip"]
            and math.hypot(*pose["velocity"]) < 12)


def stock_prop_rotation_quaternion(rotation):
    # Convert Unreal's yaw around +Z, pitch around -Y, and roll around -X.
    pitch, yaw, roll = (math.radians(math.remainder(axis, 360)) / 2 for axis in rotation)
    cp, cy, cr = math.cos(pitch), math.cos(yaw), math.cos(roll)
    sp, sy, sr = -math.sin(pitch), math.sin(yaw), -math.sin(roll)
    return (sr * cp * cy - cr * sp * sy, cr * sp * cy + sr * cp * sy,
            cr * cp * sy - sr * sp * cy, cr * cp * cy + sr * sp * sy)


def stock_prop_pose_matches(pose, other, *, distance=30, angle=15):
    if math.dist(pose["location"], other["location"]) > distance:
        return False
    left = stock_prop_rotation_quaternion(pose["rotation"])
    right = stock_prop_rotation_quaternion(other["rotation"])
    # The absolute dot product gives the cosine of half the shortest rotation angle.
    return abs(sum(a * b for a, b in zip(left, right, strict=True))) >= math.cos(math.radians(angle) / 2)


async def settled_stock_host_prop(fixture, *, host, label, accepts=lambda pose: True,
                                  confirms=lambda pose: True, timeout=12):
    pose = previous = None
    try:
        async with asyncio.timeout(timeout):
            while True:
                pose = await stock_host_prop_fixture(fixture, 94)
                ready = stock_prop_enrolled_and_free(pose, host=host) and accepts(pose)
                if (ready and previous and stock_prop_pose_matches(pose, previous, distance=4, angle=4)
                        and confirms(pose)):
                    return pose
                previous = pose if ready else None
                await asyncio.sleep(.12)
    except TimeoutError as error:
        raise AssertionError(f"{label} did not settle with an enrolled unheld typewriter: {pose!r}") from error


async def host_prop_at(fixture, target, origin, *, distance=70):
    pose = None
    try:
        async with asyncio.timeout(10):
            while True:
                pose = await stock_host_prop_fixture(fixture, 94)
                if (pose["role"] == 1 and not pose["local_grip"] and math.dist(pose["location"], origin) > 15
                        and math.dist(pose["location"], target["location"]) <= distance):
                    return pose
                await asyncio.sleep(.1)
    except TimeoutError as error:
        raise AssertionError(f"Host typewriter did not reach the guest's stock replica: {pose!r}") from error


def stock_host_prop_witness(path, match):
    try:
        row = runtime.read_json(path)
    except (FileNotFoundError, PermissionError):
        return None
    return row if match(row) and row.get("verified") is True else None


async def observe_host_prop_settlement(shared, fixture, identity, phase, label, accepts=lambda pose: True):
    candidate = None
    match = lambda row: quick_slot_match(identity, row)
    tolerance = {"distance": 4, "angle": 4} if phase == "unheld" else {}

    def confirm_with_host(pose):
        nonlocal candidate
        if candidate is None or pose != candidate:
            candidate = pose
            runtime.write_json(shared / f"a-stock-host-prop-{phase}-candidate.json", {
                **identity, "verified": True, "pose": pose,
            })
        terminal = stock_host_prop_witness(shared / f"b-stock-host-prop-{phase}-terminal.json", match)
        return terminal is not None and stock_prop_pose_matches(pose, terminal["pose"], **tolerance)

    return await settled_stock_host_prop(fixture, host=False, label=label, accepts=accepts,
                                         confirms=confirm_with_host, timeout=14)


async def confirm_host_prop_settlement(shared, fixture, identity, phase, label, initial, accepts=lambda pose: True):
    terminal, matched = initial, False
    match = lambda row: quick_slot_match(identity, row)
    tolerance = {"distance": 4, "angle": 4} if phase == "unheld" else {}

    def confirm_with_guest(pose):
        nonlocal terminal
        terminal = pose
        candidate = stock_host_prop_witness(shared / f"a-stock-host-prop-{phase}-candidate.json", match)
        return candidate is not None and stock_prop_pose_matches(pose, candidate["pose"], **tolerance)

    try:
        final_pose = await settled_stock_host_prop(fixture, host=True, label=label, accepts=accepts,
                                                   confirms=confirm_with_guest,
                                                   timeout=22 if phase == "unheld" else 12)
        matched = True
        return final_pose
    finally:
        runtime.write_json(shared / f"b-stock-host-prop-{phase}-terminal.json", {
            **identity, "verified": matched, "pose": terminal,
        })


async def diagnose_stock_host_prop_contact(fixture):
    async def pawn_response(action):
        tag, response, stock_ignore, *viewer = (await fixture.action(94, action)).decode("ascii").split("\t")
        assert tag == "stock-host-prop-pawn-response" and len(viewer) == 3
        return {"response": int(response), "stock_ignore_when_asleep": int(stock_ignore), "viewer": list(map(float, viewer))}

    async def observe():
        result = (await fixture.action(94, "rest-diagnose-clear")).decode("ascii")
        await asyncio.sleep(.4)
        return {"sleep_request": result, "pose": await stock_host_prop_fixture(fixture, 94)}

    initial = await pawn_response("rest-pawn-read")
    report = {"collision": initial, "baseline": await observe()}
    if initial["response"] == 2 and report["baseline"]["pose"]["network"]["awake"] == 1:
        try:
            ignored = await pawn_response("rest-pawn-ignore")
            assert ignored["response"] == 0, ignored
            report["pawn_ignored"] = {"collision": ignored, **await observe()}
        finally:
            restored = await pawn_response("rest-pawn-block")
            assert restored["response"] == 2, restored
        report["pawn_restored"] = {"collision": restored, **await observe()}
    return report


async def prove_guest_host_prop(shared, fixture, client, identity):
    from ._native_stock_guest_prop_proof_fixture import await_stock_guest_prop_approach

    match = lambda row: quick_slot_match(identity, row)
    initial = fingerprint(client.bridge.process.profile)
    staged = await message(shared / "b-stock-host-prop-observer-stage.json", match, timeout=17)
    where = await await_stock_guest_prop_approach(client, staged["position"], identity=identity)
    origin = await settled_stock_host_prop(fixture, host=False, label="The guest's starting body",
                                           accepts=lambda pose: stock_prop_pose_matches(pose, staged["pose"]))
    assert await fixture.action(94, "rest-arm") == b"stock-host-prop-rest-armed"
    runtime.write_json(shared / "a-stock-host-prop-initial.json", {**identity, "pose": origin, "position": where})

    try:
        unheld = await message(shared / "b-stock-host-prop-unheld.json", match, timeout=18)
        assert unheld["input"] == "host-impulse" and stock_prop_pose_matches(origin, unheld["origin"]), unheld
        settled_unheld = await observe_host_prop_settlement(
            shared, fixture, identity, "unheld", "The guest's body after the unheld host impulse",
            accepts=lambda pose: (
                math.dist(pose["location"], origin["location"]) >= 20
                and pose["network"]["sleeping"] and pose["network"]["awake"] == 0
            ))
    finally:
        failure = sys.exception()
        effect = (await fixture.action(94, "rest-observe")).decode("ascii").split("\t")
        runtime.write_json(shared / "a-stock-host-prop-rest-notice.json", {
            **identity, "mode": "stock-notify", "witness": effect,
        })
        if failure is not None:
            try:
                before = await stock_host_prop_fixture(fixture, 94)
                result = (await fixture.action(94, "rest-diagnose")).decode("ascii")
                after = await stock_host_prop_fixture(fixture, 94)
                cleared = (await fixture.action(94, "rest-diagnose-clear")).decode("ascii")
                after_clear = await stock_host_prop_fixture(fixture, 94)
                runtime.write_json(shared / "a-stock-host-prop-rest-failure.json", {
                    **identity, "before": before, "result": result, "after": after,
                    "clear_result": cleared, "after_clear": after_clear,
                })
                runtime.write_json(shared / "a-stock-host-prop-contact-diagnosis.json", {
                    **identity, **await diagnose_stock_host_prop_contact(fixture),
                })
            except (AssertionError, RuntimeError, TimeoutError, OSError) as capture_error:
                failure.add_note(f"Could not diagnose the guest's resting prop: {capture_error!r}")
    assert effect[0] == "stock-host-prop-rest-observed" and int(effect[1]) > 0, effect
    assert settled_unheld["network"]["sleeping"] and settled_unheld["network"]["awake"] == 0, settled_unheld
    # Stock replication handles the impulse. Wake only the aligned guest body
    # after the initial checks expire to exercise the fallback on its own.
    await asyncio.sleep(2.25)
    assert await fixture.action(94, "rest-wake") == b"stock-host-prop-woke"
    started = time.monotonic()
    resettled = await settled_stock_host_prop(
        fixture, host=False, label="The aligned guest body after a late local wake",
        accepts=lambda pose: pose["network"]["sleeping"] and pose["network"]["awake"] == 0
        and stock_prop_pose_matches(pose, settled_unheld, distance=4, angle=4), timeout=5,
    )
    for key in ("location", "rotation"):
        assert resettled["network"][key] == settled_unheld["network"][key], resettled
    runtime.write_json(shared / "a-stock-host-prop-late-wake.json", {
        **identity, "verified": True, "pose": resettled, "settled_ms": round((time.monotonic() - started) * 1000),
    })
    assert fingerprint(client.bridge.process.profile) == initial
    runtime.write_json(shared / "a-stock-host-prop-unheld.json", {
        **identity, "verified": True, "input": unheld["input"], "origin": origin, "pose": settled_unheld,
    })

    held = await message(shared / "b-stock-host-prop-held.json", match, timeout=14)
    observed = await host_prop_at(fixture, held["pose"], settled_unheld["location"], distance=16)
    stationary = []
    async with asyncio.timeout(6):
        while len(stationary) < 12:
            await asyncio.sleep(.05)
            sample = await stock_host_prop_fixture(fixture, 94)
            # Require a steady received pose before measuring gravity drift.
            # A stock handle can still shift after the first stable readback.
            if stationary and not stock_prop_pose_matches(
                sample["network"], stationary[0]["network"], distance=4, angle=6
            ):
                stationary.clear()
            stationary.append(sample)
    vertical_error = max(abs(sample["location"][2] - sample["network"]["location"][2]) for sample in stationary)
    assert vertical_error <= 8, stationary
    assert await fixture.action(94, "held-offset") == b"stock-host-prop-offset-applied"
    started = time.monotonic()
    async with asyncio.timeout(2):
        while True:
            corrected = await stock_host_prop_fixture(fixture, 94)
            if math.dist(corrected["location"], corrected["network"]["location"]) <= 8:
                break
            await asyncio.sleep(.04)
    assert math.dist(corrected["network"]["location"], stationary[-1]["network"]["location"]) <= 6, corrected
    runtime.write_json(shared / "a-stock-host-prop-held.json", {
        **identity, "pose": observed, "stationary": stationary, "corrected": corrected,
        "offset_recovery_ms": round((time.monotonic() - started) * 1000),
    })

    await message(shared / "b-stock-host-prop-dropped.json", match, timeout=14)
    try:
        settled = await observe_host_prop_settlement(
            shared, fixture, identity, "dropped", "The guest's body after the host released it")
    finally:
        failure = sys.exception()
        try:
            pose = await stock_host_prop_fixture(fixture, 94)
            runtime.write_json(shared / "a-stock-host-prop-release-network.json", {**identity, "pose": pose})
        except (AssertionError, RuntimeError, TimeoutError, OSError) as capture_error:
            if failure is None:
                raise
            failure.add_note(f"Could not capture the guest's final prop movement: {capture_error!r}")
    assert fingerprint(client.bridge.process.profile) == initial
    runtime.write_json(shared / "a-stock-host-prop-proof.json", {
        **identity, "verified": True, "origin": origin, "unheld": settled_unheld, "held": observed,
        "held_vertical_error_cm": vertical_error, "offset_recovered": True, "dropped": settled,
    })


async def prove_host_local_prop(shared, fixture, engine, identity, pawn, checkpoint):
    from ._native_stock_guest_prop_proof_fixture import restore_stock_guest_prop, stage_stock_guest_prop

    match = lambda row: quick_slot_match(identity, row)
    revision = checkpoint(engine)["revision"]
    initial = fingerprint(engine.profile, engine.session_directory)
    starting_pose = await settled_stock_host_prop(fixture, host=True, label="The host's starting body")

    failure = None
    try:
        position = await stage_stock_guest_prop(fixture, pawn)
        runtime.write_json(shared / "b-stock-host-prop-observer-stage.json", {
            **identity, "position": position, "host_guest_pawn": pawn, "pose": starting_pose,
        })
        ready = await message(shared / "a-stock-host-prop-initial.json", match, timeout=20)
        origin = await settled_stock_host_prop(fixture, host=True, label="The host body before the impulse")
        assert math.dist(ready["position"], position) < 65, ready
        assert stock_prop_pose_matches(origin, ready["pose"]), (origin, ready)

        await stock_host_prop_fixture(fixture, 189)
        def moved_and_asleep(pose):
            return (25 <= math.dist(pose["location"], origin["location"]) <= 160
                    and pose["network"]["sleeping"] and pose["network"]["awake"] == 0)

        settled_unheld = await settled_stock_host_prop(
            fixture, host=True, label="The host body after the unheld impulse", accepts=moved_and_asleep)
        runtime.write_json(shared / "b-stock-host-prop-unheld.json", {
            **identity, "input": "host-impulse", "origin": origin, "pose": settled_unheld,
        })
        settled_unheld = await confirm_host_prop_settlement(
            shared, fixture, identity, "unheld", "The host body with the guest's settled impulse readback",
            settled_unheld, accepts=moved_and_asleep)
        witness = await message(shared / "a-stock-host-prop-unheld.json", match, timeout=10)
        assert witness["verified"] and stock_prop_pose_matches(settled_unheld, witness["pose"]), witness
        assert checkpoint(engine)["revision"] == revision
        assert fingerprint(engine.profile, engine.session_directory) == initial

        await stock_host_prop_fixture(fixture, 93)
        try:
            prior = None
            async with asyncio.timeout(8):
                while True:
                    held = await stock_host_prop_fixture(fixture, 94)
                    ready = (held["held"] and held["local_grip"] and held["replicated"] and held["movement"]
                             and math.dist(held["location"], settled_unheld["location"]) > 15
                             and math.hypot(*held["velocity"]) < 12)
                    if ready and prior and stock_prop_pose_matches(prior, held, distance=4, angle=4):
                        break
                    prior = held if ready else None
                    await asyncio.sleep(.1)
            runtime.write_json(shared / "b-stock-host-prop-held.json", {**identity, "pose": held})
            # Collect the host body during the guest's observation window. A stock
            # handle can still oscillate near scenery after reaching its held pose.
            observations = [held]
            report = asyncio.create_task(message(shared / "a-stock-host-prop-held.json", match, timeout=12))
            try:
                while not report.done():
                    current = await stock_host_prop_fixture(fixture, 94)
                    assert current["held"] and current["local_grip"], current
                    observations.append(current)
                    await asyncio.sleep(.05)
                observer = await report
            finally:
                if not report.done():
                    report.cancel()
                    await asyncio.gather(report, return_exceptions=True)
            for received in (observer["stationary"][-1], observer["corrected"]):
                assert any(stock_prop_pose_matches(received, current, distance=16) for current in observations), received
        finally:
            await stock_host_prop_fixture(fixture, 95)
        dropped = await settled_stock_host_prop(
            fixture, host=True, label="The host's body after release", timeout=6,
        )
        runtime.write_json(shared / "b-stock-host-prop-dropped.json", {**identity, "pose": dropped})
        dropped = await confirm_host_prop_settlement(
            shared, fixture, identity, "dropped", "The host body with the guest's settled release readback", dropped)
        remote = await message(shared / "a-stock-host-prop-proof.json", match, timeout=14)
        assert remote["verified"] is True and stock_prop_pose_matches(dropped, remote["dropped"]), remote
    except BaseException as error:
        failure = error
        raise
    finally:
        try:
            restored = await restore_stock_guest_prop(fixture, pawn)
            if failure is None:
                assert restored == "stock-guest-prop-stage-restored\trestored", restored
            elif restored not in ("stock-guest-prop-stage-restored\trestored", "stock-guest-prop-stage-restored\tno-stage"):
                failure.add_note(f"Host typewriter observer cleanup returned {restored!r}")
        except (AssertionError, RuntimeError, TimeoutError, OSError) as cleanup:
            if failure is None:
                raise
            failure.add_note(f"Host typewriter observer cleanup failed with {cleanup!r}")

    assert checkpoint(engine)["revision"] == revision
    assert fingerprint(engine.profile, engine.session_directory) == initial
    runtime.write_json(shared / "b-stock-host-prop-proof.json", {
        **identity, "verified": True, "origin": origin, "unheld": settled_unheld, "held": held,
        "held_observations": len(observations), "dropped": dropped,
    })


async def wipe_travel_return(shared, identity, side, run, host=None):
    from ._native_stock_door_live_fixture import run_optional

    await run_optional(shared, identity, side, run, name="wipe-travel", area=CROSSROADS, timeout=95)
    match = lambda row: quick_slot_match(identity, row)
    route = shared / "b-stock-wipe-travel-route.json"
    if host is not None:
        outcomes = [runtime.read_json(shared / f"{seat}-stock-wipe-travel-outcome.json") for seat in ("a", "b")]
        lethal = shared / "b-stock-wipe-travel-lethal-attempted.json"
        attempted = lethal.is_file() and match(runtime.read_json(lethal))
        frame = host.last_game
        guest = host.native_recipients().get(identity["character"], {})
        healthy_source = (
            not attempted and not host.stopping and not host.transitioning and host.zone_epoch == identity["visit"]
            and frame.get("state") == "hosting" and frame.get("map") == CROSSROADS
            and frame.get("native_roster", {}).get("state") == "qualified"
            and guest.get("connected") and host.party["wipe"] is None and not host.party["pending_spawns"]
            and all(not host.party["players"][owner]["downed"] for owner in host.roles().values())
        )
        mode = "recovered" if all(row["verified"] for row in outcomes) else "overlap" if healthy_source else "blocked"
        runtime.write_json(route, {**identity, "mode": mode, "lethal_attempted": attempted})
    choice = await message(route, match, timeout=14)
    if choice["mode"] == "blocked":
        raise AssertionError("Observatory checks require a live recovered party after the Crossroads wipe")
    return choice["mode"] == "recovered"


def _scripted_location(frame):
    location = frame.get("location")
    if isinstance(location, (list, tuple)) and len(location) == 3 and all(
            type(value) in (int, float) and math.isfinite(value) for value in location):
        return list(location)
    return None


async def stock_mine_action(fixture, action, target=""):
    async with asyncio.timeout(8):
        while (reply := await fixture.action(action, target)) == b"zone_fixture_pause_lease_unavailable":
            await asyncio.sleep(.05)
    return reply


def stock_mine_sample(reply):
    rows = reply.decode("ascii").split("\t")
    assert len(rows) == 6 and rows[0] == "stock-mine", reply
    _, mine, state, *axes = rows
    assert re.fullmatch(r"[A-Za-z0-9_]{1,96}", mine) and state in {"intact", "pending", "retired"}, reply
    point = [float(axis) for axis in axes]
    assert all(map(math.isfinite, point)), reply
    return {"mine": mine, "state": state, "position": point}


async def prove_host_stock_mine(shared, fixture, host, identity):
    match = lambda row: quick_slot_match(identity, row)
    mine = stock_mine_sample(await stock_mine_action(fixture, 185))
    target = mine["mine"]
    assert mine["state"] == "intact"

    def roster():
        return host.last_game.get(native_destructibles.KEY) if host.last_game.get("map") == LAKE else None

    await wait_for(lambda: target in (roster() or ()), "the intact named host Land Mine", timeout=7)
    runtime.write_json(shared / "b-stock-placed-mine-ready.json", {**identity, **mine})
    before = await message(shared / "a-stock-placed-mine-ready.json", match, timeout=12)
    assert before["mine"] == target and before["state"] == "intact"
    baseline = {row[0] for row in host.last_game.get(native_anomaly_effects.KEY, ())}
    cues = {}

    def sample_cues():
        for row in host.last_game.get(native_anomaly_effects.KEY, ()):
            if row[0] not in baseline and row[1] == "blast" and math.dist(mine["position"], row[2]) < 3:
                cues[row[0]] = row
        return bool(cues)

    original_notice = host.relay.send_gameplay_change
    notices = []

    def observe_notice(epoch, *, allowed=None):
        if epoch == identity["visit"] and allowed is None and (actors := roster()) is not None and target not in actors:
            notices.append(time.perf_counter_ns())
        original_notice(epoch, allowed=allowed)

    began = time.perf_counter_ns()
    with patch.object(host.relay, "send_gameplay_change", new=observe_notice):
        assert await stock_mine_action(fixture, 186, target) == b"stock-mine-detonated"
        await wait_for(lambda: notices, "the breakable roster change notice", timeout=3)
    await wait_for(sample_cues, "the host's stock mine blast cue", timeout=7)
    cue, = cues.values()
    runtime.write_json(shared / "b-stock-placed-mine-cue.json", {**identity, "mine": target, "cue": cue})
    until = time.monotonic() + 1.3
    while time.monotonic() < until:
        sample_cues()
        await asyncio.sleep(.05)
    assert list(cues.values()) == [cue], cues
    await wait_for(lambda: roster() is not None and target not in roster(), "the host's retired Land Mine roster", timeout=6)
    assert await stock_mine_action(fixture, 185, target) == b"stock-mine-absent"
    observed = await message(shared / "a-stock-placed-mine-proof.json", match, timeout=12)
    assert observed["verified"] and observed["mine"] == target and observed["cue"] == cue
    runtime.write_json(shared / "b-stock-placed-mine-proof.json", {
        **identity, "verified": True, "mine": target, "position": mine["position"], "cue": cue,
        "host_actor_absent": True, "guest_actor_retired": True,
        "notice_ms_from_detonate_request": round((notices[0] - began) / 1_000_000, 2),
    })


async def prove_guest_stock_mine(shared, fixture, client, identity):
    from tools.silverfish.embedded_engine import _current_startup

    rendered = all(arg.casefold() != "-nullrhi" for arg in _current_startup(()).argv[1:])
    render_mode = "rendered" if rendered else "nullrhi"
    match = lambda row: quick_slot_match(identity, row)
    ready = await message(shared / "b-stock-placed-mine-ready.json", match, timeout=12)
    target = ready["mine"]
    before = stock_mine_sample(await stock_mine_action(fixture, 185, target))
    assert before["state"] == "intact" and math.dist(before["position"], ready["position"]) < 1, before
    position = _scripted_location(client.last_game["pawns"]["local"])
    assert position and math.dist(position, before["position"]) < native_anomaly_effects.KINDS["blast"]
    playback = client.stock_explosion_playback
    visit = client.stock_interaction_scope()
    assert visit == (identity["session"], identity["visit"], LAKE, identity["pawn"])
    stock_command = client.bridge.command
    stock_project = playback.project
    consume_notice = client.transport.consume_gameplay_change
    observed_frames = {}
    commands = []
    notices = []
    mine_projections = []

    def observe_notice():
        notices.append(time.perf_counter_ns())
        return consume_notice()

    async def observe_command(action, *args, **kwargs):
        if action == native_destructibles.RESIDENT_COMMAND and target not in args[-1].split("|"):
            mine_projections.append((time.perf_counter_ns(), notices[-1] if notices else None))
        if action != native_anomaly_effects.RESIDENT_STOCK_EXPLOSION:
            return await stock_command(action, *args, **kwargs)
        entry = {"cue": args[-1]}
        commands.append(entry)
        try:
            result = await stock_command(action, *args, **kwargs)
            entry["view"] = result.get(native_anomaly_effects.STOCK_EXPLOSION_VIEW)
            return result
        except (OSError, RuntimeError, ValueError) as error:
            entry["error"] = repr(error)
            raise

    async def observe_frame(peer, frame, current_visit):
        for row in frame.get("cues", ()):
            observed_frames[row[0]] = {"cue": row, "visit_matches": current_visit == visit,
                "scope_matches": peer.last_game.get("save_scope") == identity["scope"],
                "current": native_anomaly_effects._current_roster(peer, frame, current_visit)}
        return await stock_project(peer, frame, current_visit)

    try:
        with (patch.object(client.bridge, "command", observe_command), patch.object(playback, "project", observe_frame),
              patch.object(client.transport, "consume_gameplay_change", new=observe_notice)):
            runtime.write_json(shared / "a-stock-placed-mine-ready.json", {**identity, **before})
            expected = await message(shared / "b-stock-placed-mine-cue.json", match, timeout=12)
            assert expected["mine"] == target
            serial = expected["cue"][0]
            await wait_for(lambda: observed_frames.get(serial) == {
                "cue": expected["cue"], "visit_matches": True, "scope_matches": True, "current": True,
            }, "the guest's exact mine cue in the current save and visit", timeout=8)
            if rendered:
                await wait_for(lambda: playback.lease == (visit, identity["scope"]) and playback.played.count(serial) == 1,
                               "the guest's exact stock mine presentation acknowledgment", timeout=8)
            await wait_for(lambda: mine_projections, "the guest's snapshot without the mine", timeout=6)
    finally:
        runtime.write_json(shared / "a-stock-placed-mine-playback.json", {
            **identity, "render_mode": render_mode, "frames": observed_frames, "commands": commands,
            "played": list(playback.played),
        })
    async with asyncio.timeout(8):
        while (retired := stock_mine_sample(await stock_mine_action(fixture, 185, target)))["state"] != "retired":
            await asyncio.sleep(.05)
    assert retired["mine"] == target and math.dist(retired["position"], before["position"]) < 1
    applied_at, notice_at = mine_projections[0]
    assert notice_at is not None and applied_at >= notice_at, (mine_projections, notices)
    runtime.write_json(shared / "a-stock-placed-mine-proof.json", {
        **identity, "verified": True, **retired, "cue": expected["cue"], "render_mode": render_mode,
        "playback_acknowledged": rendered,
        "notice_to_projection_ms": round((applied_at - notice_at) / 1_000_000, 2),
    })


async def prove_guest_scripted_revive(shared, fixture, client, identity, *, case="cistern"):
    from ._native_stock_party_proof_fixture import _await_marker, _host_casualty_player, _read, _revive_hold

    await _read(shared, f"b-stock-{case}-downed", identity, timeout=24)
    player, = await wait_for(lambda: _host_casualty_player(client), "the downed host's replicated player ID")
    target = f"player|{player}"
    await _await_marker(fixture, target, True)
    await _revive_hold(fixture, 103, target)
    recovered = await _read(shared, f"b-stock-{case}-revived", identity)
    await _await_marker(fixture, target, False)
    runtime.write_json(shared / f"a-stock-{case}-revived.json", {
        **identity, "verified": True, "operation_id": recovered["revive"]["operation_id"],
    })


async def prove_host_scripted_revive(shared, fixture, engine, host, identity, pawn, checkpoint, since, *, case="cistern"):
    from ._native_stock_party_proof_fixture import _action, _await_posture, _down, _posture, _read, _ready_for_party_trial

    before = fingerprint(engine.profile, engine.session_directory)
    revision = checkpoint(engine)["revision"]
    local = await _posture(fixture, "local")
    if case == "cistern":
        hit, = await _action(fixture, 101, "local")
        assert hit in ("stock-party-host-fatal", "stock-party-host-already-downed"), (local, hit)
    else:
        hit = "stock-party-host-already-downed"

    def casualty(effect, start):
        return next((row for row in reversed(worker_events(host.control, since=start)) if
                     (row.get("event"), row.get("effect"), row.get("target")) == ("gameplay_action", effect, "host")), None)

    downed = await wait_for(lambda: casualty("downed", since), "the host casualty during scripted travel")
    assert downed["health"] == 0, downed
    await _await_posture(fixture, "local", lambda row: _down(row, local))
    regrouped = await _action(fixture, 103, f"regroup|{pawn}")
    assert regrouped == ["stock-party-regrouped", pawn], regrouped
    runtime.write_json(shared / f"b-stock-{case}-downed.json", {**identity, "casualty": downed})
    revive = await wait_for(lambda: casualty("revive", downed["time_unix"]), "the guest's stock revive", timeout=20)
    assert revive["health"] > 0
    standing = await _await_posture(fixture, "local", lambda row: _ready_for_party_trial(row, local["name"]))
    runtime.write_json(shared / f"b-stock-{case}-revived.json", {
        **identity, "verified": True, "native_hit": hit, "standing": standing, "revive": revive,
    })
    confirmed = await _read(shared, f"a-stock-{case}-revived", identity)
    assert confirmed["verified"] is True and confirmed["operation_id"] == revive["operation_id"], confirmed
    assert_checkpoint_unchanged(engine, checkpoint, revision, before)


async def scripted_stock_guest(shared, fixture, client, identity, name, role_frame):
    def matches(row):
        return (row.get("session"), row.get("character")) == (identity["session"], identity["character"])

    for index, (kind, destination) in enumerate(SCRIPTED_LEGS, 1):
        path = shared / f"a-stock-scripted-{index}.json"
        began = time.time()
        source = identity["map"]
        host = {}
        target = None
        phase = "host_arrival"
        try:
            arrival = shared / f"b-stock-scripted-{index}.json"
            if source in (LAB_E206, CISTERN):
                case = f"scripted-{index}-revive"
                request = shared / f"b-stock-{case}-downed.json"

                def pending():
                    for path in (arrival, request):
                        if path.is_file() and (row := runtime.read_json(path)) and matches(row):
                            return path, row
                    return None

                signal, row = await wait_for(pending, f"the host arrival or revive request for {kind}", timeout=55)
                if signal == request:
                    assert quick_slot_match(identity, row), row
                    await prove_guest_scripted_revive(shared, fixture, client, identity, case=case)
            host = await message(arrival, matches, timeout=55)
            assert (host["kind"], host["map"], host["source"]) == (kind, destination, source), host
            assert (host["visit"] == identity["visit"]) == (source == destination), host
            target = _scripted_location(host)
            assert target is not None, host

            def ready():
                frame = client.last_game
                pawn = frame.get("pawns", {}).get("local", {})
                location = _scripted_location(pawn)
                if (client.host_session == identity["session"] and client.zone_epoch == host["visit"]
                        and frame.get("state") == "connected" and frame.get("map") == destination
                        and frame.get("save_scope") == identity["scope"] and frame.get("server_connection") is True
                        and frame.get("sequence", 0) > identity["sequence"] and location is not None
                        and math.dist(location, target) <= 600):
                    return frame
                return None

            phase = "guest_arrival"
            frame = await wait_for(ready, f"the connected guest at the stock {kind} arrival", timeout=26)
            pawn = frame["pawns"]["local"]["name"]
            assert (pawn == identity["pawn"]) == (source == destination), (identity, pawn)
            phase = "guest_inventory"
            inventory = await local_inventory(fixture, name)
            assert inventory == identity["inventory"], inventory
            use_cues = []
            if kind == "stardust":
                stardust = "/Game/Classes/Items/Artifacts/Art_DreamDust.Art_DreamDust_C"
                use_cues = [row for row in worker_events(client.control, since=began)
                            if row.get("item_class") == stardust and row.get("event") in
                            {"native_avatar_use_sound_played", "native_avatar_use_visual_played"}]
                assert len(use_cues) == 2 and len({row["serial"] for row in use_cues}) == 1, use_cues
            phase = "guest_role"
            identity = {**identity, "map": destination, "visit": host["visit"], "pawn": pawn,
                        "sequence": role_frame(frame, "guest", client.bridge, area=destination)}
        except (Exception, asyncio.CancelledError) as error:
            frame = client.last_game
            pawn = frame.get("pawns", {}).get("local", {})
            location = _scripted_location(pawn)
            distance = math.dist(location, target) if location and target else None
            runtime.write_json(path, {
                "pid": identity["pid"], "session": identity["session"], "character": identity["character"],
                "source": source, "map": destination, "visit": host.get("visit"), "kind": kind,
                "verified": False, "phase": phase, "error": repr(error)[:1024],
                "expected": {"scope": identity["scope"], "location": target},
                "observed": {"session": client.host_session, "visit": client.zone_epoch,
                             "map": frame.get("map"), "scope": frame.get("save_scope"), "state": frame.get("state"),
                             "server_connection": frame.get("server_connection"), "sequence": frame.get("sequence"),
                             "pawn": pawn.get("name"), "location": location,
                             "distance_cm": distance if distance is not None and math.isfinite(distance) else None},
            })
            raise
        runtime.write_json(path, {**identity, "source": source, "kind": kind, "verified": True,
                                  "location": frame["pawns"]["local"]["location"], "use_cues": use_cues})
        if destination == LAB_E206 and source != destination and os.environ.get(STOCK_CRATE_FLAG) == "1":
            from . import _native_stock_crate_live_fixture as crates

            await crates.run_optional(shared, identity, "a", crates.guest(
                shared, fixture, client, identity, crate=crates.LAB_CABINET, name="lab-cabinet"),
                name="lab-cabinet", area=LAB_E206)
        if destination == LAB_E206 and source != destination:
            from ._native_stock_door_live_fixture import run_optional

            await run_optional(shared, identity, "a", prove_guest_lab_terminal(shared, fixture, identity),
                               name="lab-terminal", area=LAB_E206)
        if source == LAB_E206 and destination == CISTERN:
            from ._native_stock_door_live_fixture import run_optional

            await run_optional(shared, identity, "a", prove_guest_scripted_revive(shared, fixture, client, identity),
                               name="cistern-revive", area=CISTERN, timeout=44)
        if destination == LAKE:
            from ._native_stock_door_live_fixture import run_optional

            await run_optional(shared, identity, "a", prove_guest_stock_mine(shared, fixture, client, identity),
                               name="placed-mine", area=LAKE, timeout=40)
    return identity


async def scripted_stock_host(shared, fixture, engine, host, identity, guest, character, checkpoint, bound):
    async def stock(action, argument, expected):
        reply = b""
        while True:
            try:
                async with asyncio.timeout(12):
                    while not host.party["players"]["host"]["downed"]:
                        reply = await fixture.action(action, argument)
                        if reply not in (b"zone_fixture_pause_lease_unavailable", b"stock_scripted_fixture_card_waiting",
                                         b"stock_scripted_fixture_inventory_waiting",
                                         b"stock_drop_waiting_inventory_view", b"stock_drop_waiting_inventory_input"):
                            assert reply == expected, (action, argument, reply)
                            return
                        await asyncio.sleep(.08)
            except TimeoutError as error:
                raise TimeoutError(f"Stock travel action {action} in {host.last_game.get('map')} returned {reply!r}") from error
            case = f"scripted-{index}-revive"
            if source not in (LAB_E206, CISTERN) or (shared / f"b-stock-{case}-downed.json").exists():
                raise AssertionError(f"The host was downed in {source} before stock travel action {action}")
            await prove_host_scripted_revive(
                shared, fixture, engine, host, guest, bound(), checkpoint, arrival_started, case=case)

    events = []
    streamed_rest_path = shared / "b-stock-streamed-rest-proof.json"
    streamed_bed = runtime.read_json(streamed_rest_path)["bed"] if streamed_rest_path.is_file() else ""
    fallback = f"PlayerStart {OBSERVATORY}.Observitory_P:PersistentLevel.PlayerStart_4"
    guest_pid, guest_scope = guest["pid"], guest["scope"]
    active_guid = None
    roles = host.roles()
    refusal = host.travel_refusal(OBSERVATORY, roles, staying=True)
    if refusal and any(row["reason"] == "too_far" for row in refusal.get("blockers", ())):
        staged = await fixture.action(184, bound())
        assert staged.startswith(b"stock-scripted-regroup\t"), staged
        await wait_for(lambda: host.travel_refusal(OBSERVATORY, roles, staying=True) is None,
                       "the exact party to regroup after the Observatory combat checks", timeout=12)
    arrival_started = time.time()
    for index, (kind, destination) in enumerate(SCRIPTED_LEGS, 1):
        before = host.last_game
        started = time.time()
        source, prior_visit = before["map"], host.zone_epoch
        old_driver, old_guest = before["native_roster"]["driver"], bound()
        old_revision = checkpoint(engine)["revision"]
        assert old_guest and before["save_scope"] == identity["scope"], before
        door_name = None
        use_effects = None
        if kind == "dream-return":
            guid = active_guid
            await wait_for(lambda: host.last_game.get("native_dream_isolation", {}).get("state") == "ready",
                           "Exchange's native countdown guard")
            await stock(136, "", b"stock-scripted-dream-power-pressed")
        elif kind == "discovered-door":
            guid = None
        else:
            guid = uuid.uuid4().hex.upper()
            argument = f"{kind}|{guid}"
            await stock(134, argument, b"stock-scripted-travel-seeded")

        async def completion():
            if kind != "dream-return":
                await stock(135, argument, b"stock-scripted-travel-use-pressed")
            name = "stardust_return_completed" if kind == "dream-return" else "native_resident_transport_request"
            return await wait_for(lambda: next((row for row in worker_events(host.control)
                if row.get("event") == name and row.get("guid") == guid), None), f"the stock {kind} result", timeout=42)

        if kind == "discovered-door":
            raw = await fixture.action(213, old_guest)
            assert raw.startswith(b"stock-discovered-door-interacted\t"), raw
            door_name = raw.split(b"\t", 1)[1].decode()

            def door_outcome():
                events = worker_events(host.control, since=started)
                for row in events:
                    if row.get("event") == "native_authored_zone_request" and row.get("actor") == door_name:
                        return row
                    if (row.get("event"), row.get("effect")) == ("gameplay_action", "downed"):
                        runtime.write_json(shared / "b-stock-scripted-door-interrupted.json", {
                            **identity, "visit": prior_visit, "map": source, "actor": door_name, "event": row,
                        })
                        raise AssertionError(f"The party was downed before the Cistern door settled: {row['target']}")
                return None

            event = await wait_for(door_outcome, "the stock discovered door's travel result", timeout=42)
            assert event["discovered"] and event["kind"] == "door" and event["exit_crossing"] > 0, event
            assert (event["source"], event["destination"], event["entrance"], event["travel_time_step"]) == (
                CISTERN, CROSSROADS, "CR_Cstrn", 7), event
        elif module := native_resident_transport.DRAW_CUBES.get(kind):
            def choose(options):
                assert destination in options, (kind, destination, options)
                return destination

            # Fix only the random choice. Eligibility, the input event, and the stock item are live.
            with patch.object(module, "choice", side_effect=choose) as draw:
                event = await completion()
                assert event["result"]["ok"], event
                draw.assert_called_once()
        else:
            event = await completion()
        result = event if kind == "dream-return" else event["result"]
        assert result["ok"] and result["map"] == destination, event
        readiness_kind = "exit" if kind == "discovered-door" else kind
        ready, = (row for row in worker_events(host.control, since=started)
                  if (row.get("event"), row.get("epoch"), row.get("kind"))
                  == ("native_departure_reports_checked", prior_visit, readiness_kind))
        assert ready["awaiting"] == 0 and ready["time_unix"] <= event["time_unix"], (ready, event)
        assert (host.zone_epoch == prior_visit) == (source == destination)
        assert (host.last_game["native_roster"]["driver"] == old_driver) == (source == destination)
        pawn = await wait_for(bound, f"the exact reattached guest after {kind}", timeout=18)
        assert (pawn == old_guest) == (source == destination)
        current = checkpoint(engine)
        assert current["revision"] > old_revision and current["world"]["map"] == destination, current
        saved_party = current["world"]["party"]
        arrival = host.last_game["native_authored_arrival"]
        if kind == "stardust":
            active_guid = guid
            trip = native_dream.visit(saved_party)
            assert trip["guid"] == guid and trip["phase"] == "visiting" and trip["return_map"] == OBSERVATORY, trip
            marker = f"PlayerStart {EXCHANGE}.Exchange_01_P:PersistentLevel.PlayerStart_1"
            assert (arrival["actor"], arrival["placement"]) == (marker, "player_start"), arrival
            _, stack = await native_resident_transport.operate(host, engine.bridge, kind, "inspect", guid)
            assert (stack["state"], stack["quantity"]) == ("present", 1), stack
            use_effects, = (row for row in worker_events(host.control, since=started)
                            if row.get("event") == "native_dream_effects_committed" and row.get("guid") == guid)
            assert use_effects["presentation_ms"] == 1800 and use_effects["after"] > use_effects["before"], use_effects
        elif kind == "dream-return":
            assert native_dream.visit(saved_party) is None
            native_resident_transport.Travel("blue", guid, source, destination, "Bed", streamed_bed).verify_arrival(host.last_game)
        elif kind == "discovered-door":
            actor = f"Dungeon_TransitionDoor_BP_C {CROSSROADS}.CrossRoads_P:PersistentLevel.Dungeon_TransitionDoor_BP_C_1"
            assert (arrival["actor"], arrival["placement"]) == (actor, "arrow"), arrival
        else:
            module = native_blue if kind == "blue" else native_resident_transport.DRAW_CUBES[kind]
            assert module.ledger(saved_party)["spent"][guid] == "arrived", current
            entrance = "Bed" if kind == "blue" else module.ARRIVAL
            bed = streamed_bed if kind == "blue" else ""
            native_resident_transport.Travel(kind, guid, source, destination, entrance, bed).verify_arrival(host.last_game)
            _, item = await native_resident_transport.operate(host, engine.bridge, kind, "inspect", guid)
            assert (item["state"], item["quantity"]) == ("absent", 0), item
        if streamed_bed and kind in ("blue", "dream-return"):
            assert (arrival["actor"], arrival["placement"]) == (fallback, "fallback_start"), arrival
            assert current["world"]["native_rest"] == {"destination": OBSERVATORY, "bed": streamed_bed}
        step = {"pid": engine.pid, "session": identity["session"], "character": character, "host_guest_pawn": pawn,
                "source": source, "map": destination,
                "visit": host.zone_epoch, "kind": kind, "guid": guid, "location": arrival["location"],
                "arrival": arrival, "from_driver": old_driver, "to_driver": host.last_game["native_roster"]["driver"],
                "revision": current["revision"], "departure_ready": ready}
        if door_name:
            step["door_departure"] = event
        if use_effects:
            step["use_effects"] = use_effects
        runtime.write_json(shared / f"b-stock-scripted-{index}.json", step)
        guest = await message(shared / f"a-stock-scripted-{index}.json", lambda row:
                              (row.get("pid"), row.get("session"), row.get("character"), row.get("kind"),
                               row.get("source"), row.get("map")) ==
                              (guest_pid, identity["session"], character, kind, source, destination)
                              and (row.get("visit") == step["visit"]
                                   or row.get("visit") is None and row.get("verified") is False), timeout=42)
        assert (guest["verified"] is True and guest.get("scope") == guest_scope
                and named_actor(destination, guest.get("pawn"), "Player_FP_C")), guest
        # The guest's local actor name can differ from the host's mirror name.
        await wait_for(lambda: (host.control.generation, host.zone_epoch, host.last_game.get("map"),
                                host.last_game.get("state"), host.last_game.get("save_scope"), bound()) ==
                       (identity["session"], step["visit"], destination, "hosting", identity["scope"], pawn),
                       "the exact host guest binding after the scripted arrival", timeout=6)
        events.append(step)
        arrival_started = started
        if destination == LAB_E206 and source != destination and os.environ.get(STOCK_CRATE_FLAG) == "1":
            from . import _native_stock_crate_live_fixture as crates

            await crates.run_optional(shared, guest, "b", crates.host(
                shared, fixture, engine, host, guest, character, pawn, checkpoint, crate=crates.LAB_CABINET,
                name="lab-cabinet"), name="lab-cabinet", area=LAB_E206)
        if destination == LAB_E206 and source != destination:
            from ._native_stock_door_live_fixture import run_optional

            await run_optional(shared, guest, "b", prove_host_lab_terminal(
                shared, fixture, host, engine, guest, checkpoint), name="lab-terminal", area=LAB_E206)
        if source == LAB_E206 and destination == CISTERN:
            from ._native_stock_door_live_fixture import run_optional

            await run_optional(shared, guest, "b", prove_host_scripted_revive(
                shared, fixture, engine, host, guest, pawn, checkpoint, started),
                name="cistern-revive", area=CISTERN, timeout=44)
        if destination == LAKE:
            from ._native_stock_door_live_fixture import run_optional

            await run_optional(shared, guest, "b", prove_host_stock_mine(shared, fixture, host, guest),
                               name="placed-mine", area=LAKE, timeout=40)
    runtime.write_json(shared / "b-stock-scripted-travel-proof.json", {
        "pid": engine.pid, "guest_pid": guest_pid, "session": identity["session"], "verified": True, "legs": events,
        "guest_pawn": guest["pawn"], "host_guest_pawn": pawn,
    })
    return pawn, guest


UNLISTED_MAP = "/Game/Classes/Maps/Maps_SafeZones/Shop_Default"
ABSENT_MAP = "/Game/CoopFixture/AbsentMap"
MAP_PREFLIGHT_COUNTER = "snapshot_responses_decoded"


async def prove_guest_map_package(shared, client, identity):
    assert client.dynamic_maps and UNLISTED_MAP not in client.allowed_maps
    assert UNLISTED_MAP not in AUTHORED_MAPS | EXPANDED_MAPS
    command = client.bridge.command
    nonces = []
    observed = {}

    async def resolve(action, *arguments, **options):
        if action != "native-map-package" or arguments != (UNLISTED_MAP, "register"):
            return await command(action, *arguments, **options)
        assert options.get("skip_if_busy") is True
        nonce = client.map_package_check[1]
        if not nonces:
            nonces.append(nonce)
        if nonce == nonces[0]:
            reply = await command(action, ABSENT_MAP, "register", **options)
            observed["absent"] = reply["ack"]["message"]
            assert observed["absent"] == "map-package:missing"
            return reply

        if len(nonces) == 1:
            nonces.append(nonce)
            observed["before"] = client.transport.statistics()[MAP_PREFLIGHT_COUNTER]
            # Let the guest retry after its command lane is briefly unavailable.
            raise RuntimeError("Private test command lane busy")
        observed["updates_while_pending"] = (
            client.transport.statistics()[MAP_PREFLIGHT_COUNTER] - observed["before"])
        if observed["updates_while_pending"] < 2:
            raise RuntimeError("Private test command lane busy")
        reply = await command(action, *arguments, **options)
        observed["mounted"] = reply["ack"]["message"]
        assert observed["mounted"] == "map-package:world"
        return reply

    with patch.object(client.bridge, "command", side_effect=resolve):
        runtime.write_json(shared / "a-stock-map-package-ready.json", identity)
        await message(shared / "b-stock-map-package-proof.json", lambda row: quick_slot_match(identity, row), timeout=14)
    assert len(nonces) == 2 and UNLISTED_MAP in client.allowed_maps, (observed, nonces)
    runtime.write_json(shared / "a-stock-map-package-proof.json", {**identity, **observed, "verified": True})


async def prove_host_map_package(shared, engine, host, identity, character, checkpoint):
    await message(shared / "a-stock-map-package-ready.json", lambda row: quick_slot_match(identity, row), timeout=12)
    bridge = engine.bridge
    revision = checkpoint(engine)["revision"]
    initial = fingerprint(engine.profile, engine.session_directory)
    source = host.native_request_visit()
    roles = host.roles()
    assert UNLISTED_MAP not in host.allowed_maps
    missing_here = await host.qualify_discovered_destination(bridge, ABSENT_MAP, roles)
    assert missing_here == {"ok": False, "error": "destination_package_unavailable"}, missing_here
    missing_for_guest = await host.qualify_discovered_destination(bridge, UNLISTED_MAP, roles)
    assert missing_for_guest == {"ok": False, "error": "guest_destination_package_unavailable",
                                 "characters": [character]}, missing_for_guest
    assert UNLISTED_MAP not in host.allowed_maps
    mounted = await host.qualify_discovered_destination(bridge, UNLISTED_MAP, roles)
    assert mounted is None and UNLISTED_MAP in host.allowed_maps, mounted
    assert host.map_preflight is None and host.native_request_visit() == source
    assert checkpoint(engine)["revision"] == revision
    assert fingerprint(engine.profile, engine.session_directory) == initial
    runtime.write_json(shared / "b-stock-map-package-proof.json", {
        **identity, "verified": True, "package": UNLISTED_MAP, "save_revision": revision,
        "missing_here": missing_here, "missing_for_guest": missing_for_guest,
    })


async def rejoin_unlisted_map(client, arrived):
    from ._native_selectable_recovery_fixture import drop_guest_datagrams

    transport = client.transport
    original_link = transport._protocol
    original_runtime = transport.runtime_id
    endpoint = client.invite["host"], client.invite["port"]
    command = client.bridge.command
    probe = {"attempts": 0}

    async def delayed_lookup(*args, **kwargs):
        if args != ("native-map-package", UNLISTED_MAP, "register"):
            return await command(*args, **kwargs)
        probe["attempts"] += 1
        if probe["attempts"] == 1:
            return {"ack": {"message": "map-package:unavailable"}}
        reply = await command(*args, **kwargs)
        probe["verdict"] = reply["ack"]["message"]
        return reply

    with patch.object(client.bridge, "command", side_effect=delayed_lookup):
        with drop_guest_datagrams(transport, endpoint) as dropped:
            await wait_for(lambda: original_link.terminated and not transport.connected,
                           "the existing guest link to time out in the unlisted map", timeout=24)
            # A fresh guest has never verified this map. Keep the real visit and
            # character while exercising that part of initial admission again.
            client.allowed_maps -= {UNLISTED_MAP}
        released = time.monotonic()

        def resumed():
            if (transport._protocol is not original_link and transport.game_access and client.gameplay_seen > released
                    and probe.get("verdict") == "map-package:world"):
                return arrived()
            return None

        frame = await wait_for(resumed, "unlisted-map admission after the registry lookup became available", timeout=24)
    assert dropped["send"] > 0 and transport.runtime_id == original_runtime
    assert probe["attempts"] >= 2 and UNLISTED_MAP in client.allowed_maps
    return frame, {**probe, "same_runtime": True}


async def prove_guest_unlisted_roundtrip(shared, fixture, client, identity, name, role_frame):
    assert identity["map"] == OBSERVATORY
    before = await local_inventory(fixture, name)
    command = client.bridge.command

    async def missing_on_guest(action, *arguments, **options):
        if action == "native-map-package" and arguments == (UNLISTED_MAP, "register"):
            return await command(action, ABSENT_MAP, "register", **options)
        return await command(action, *arguments, **options)

    with patch.object(client.bridge, "command", side_effect=missing_on_guest):
        runtime.write_json(shared / "a-unlisted-travel-ready.json", identity)
        await message(shared / "b-unlisted-travel-refused.json", lambda row: quick_slot_match(identity, row), timeout=14)
        assert client.stock_interaction_scope() == (identity["session"], identity["visit"], OBSERVATORY, identity["pawn"])
    runtime.write_json(shared / "a-unlisted-travel-retry.json", identity)

    for index, destination in enumerate((UNLISTED_MAP, OBSERVATORY), 1):
        source = identity
        notice = await message(shared / f"b-unlisted-travel-{index}.json", lambda row: (
            row["session"], row["source"], row["source_visit"], row["map"]) ==
            (source["session"], source["map"], source["visit"], destination), timeout=38)
        assert notice["visit"] != source["visit"], notice

        def arrived():
            frame = client.last_game
            pawn = frame.get("pawns", {}).get("local", {}).get("name")
            if ((frame.get("save_scope"), frame.get("sequence", 0) > source["sequence"]) != (source["scope"], True)
                    or not named_actor(destination, pawn, "Player_FP_C")
                    or client.stock_interaction_scope() != (source["session"], notice["visit"], destination, pawn)):
                return None
            return frame

        frame = await wait_for(arrived, f"the reconnected guest in {destination}", timeout=20)
        reconnect = {}
        if index == 1:
            frame, probe = await rejoin_unlisted_map(client, arrived)
            reconnect["map_reconnect"] = probe
        assert await local_inventory(fixture, name) == before
        identity = {**source, "map": destination, "visit": notice["visit"], "pawn": frame["pawns"]["local"]["name"],
                    "sequence": role_frame(frame, "guest", client.bridge, area=destination)}
        runtime.write_json(shared / f"a-unlisted-travel-{index}.json", {**identity, **reconnect, "verified": True})
    return identity


async def prove_host_unlisted_roundtrip(shared, fixture, engine, host, character, checkpoint, bound):
    ready = await message(shared / "a-unlisted-travel-ready.json", lambda row: (
        row["session"], row["character"], row["visit"], row["map"]) ==
        (host.control.generation, character, host.zone_epoch, OBSERVATORY), timeout=20)
    revision = checkpoint(engine)["revision"]
    files = fingerprint(engine.profile, engine.session_directory)
    source = host.native_request_visit()

    async def open_door(verb, destination):
        pawn = bound()
        assert pawn and host.travel_refusal(destination, host.roles()) is None
        started = time.time()
        reply = await fixture.action(213, f"{verb}|{pawn}")
        assert reply.startswith(b"stock-discovered-door-interacted\t"), reply
        name = reply.split(b"\t", 1)[1].decode("ascii")
        departure = await wait_for(lambda: next((row for row in worker_events(host.control, since=started)
            if row.get("event") == "native_authored_zone_request" and row.get("actor") == name), None),
            f"the result of using the discovered door to {destination}", timeout=35)
        assert departure["discovered"] and departure["kind"] == "door" and departure["exit_crossing"] > 0, departure
        assert departure["destination"] == destination and departure["travel_time_step"] == 7, departure
        return departure

    if runtime.read_json(shared / SELECTABLE_SETTINGS).get("stock_arrival_candidates") is True:
        reply = await fixture.action(213, f"marker|{bound()}")
        prefix = b"stock-arrival-marker-qualified\t"
        assert reply.startswith(prefix), reply
        assert host.native_request_visit() == source and checkpoint(engine)["revision"] == revision
        assert fingerprint(engine.profile, engine.session_directory) == files
        runtime.write_json(shared / "b-arrival-marker-candidates.json", {
            **ready, "actor": reply.removeprefix(prefix).decode("utf-8"), "revision": revision, "verified": True,
        })

    missed = await open_door("shop", UNLISTED_MAP)
    assert missed["result"] == {"ok": False, "error": "guest_destination_package_unavailable",
                                "characters": [character]}, missed
    assert host.native_request_visit() == source and checkpoint(engine)["revision"] == revision
    assert fingerprint(engine.profile, engine.session_directory) == files
    runtime.write_json(shared / "b-unlisted-travel-refused.json", {
        **ready, "departure": missed, "revision": revision, "no_save": True,
    })
    await message(shared / "a-unlisted-travel-retry.json", lambda row: quick_slot_match(ready, row), timeout=12)

    command = engine.bridge.command
    host_probe = {"unavailable_replies": 0}

    async def wait_for_host_registry(*args, **kwargs):
        if args == ("native-map-package", UNLISTED_MAP, "register"):
            assert kwargs.get("skip_if_busy") is True, kwargs
            assert host.native_request_visit() == source, host_probe
            requests = host.relay.statistics()["snapshot_requests_received"]
            baseline = host_probe.setdefault("requests_at_first_probe", requests)
            if requests - baseline < 2:
                host_probe["unavailable_replies"] += 1
                return {"ack": {"message": "map-package:unavailable"}}
            host_probe["requests_during_retry"] = requests - baseline
            result = await command(*args, **kwargs)
            host_probe["verdict"] = result.get("ack", {}).get("message")
            return result
        return await command(*args, **kwargs)

    for index, (verb, destination) in enumerate((("shop", UNLISTED_MAP), ("return", OBSERVATORY)), 1):
        source_visit, source_map, scope, _ = host.native_request_visit()
        revision = checkpoint(engine)["revision"]
        if index == 1:
            with patch.object(engine.bridge, "command", side_effect=wait_for_host_registry):
                departure = await open_door(verb, destination)
            assert host_probe["unavailable_replies"] > 0 and host_probe["verdict"] == "map-package:world", host_probe
        else:
            departure = await open_door(verb, destination)
        assert departure["source"] == source_map and departure["result"]["ok"], departure
        visit, area, current_scope, _ = host.native_request_visit()
        assert (area, current_scope) == (destination, scope) and visit != source_visit
        current = checkpoint(engine)
        assert current["revision"] > revision and current["world"]["map"] == destination, current["revision"]
        arrival = host.last_game["native_authored_arrival"]
        if destination == UNLISTED_MAP:
            assert arrival["placement"].startswith("stock-spawn:"), arrival
            assert arrival["actor"] == host.last_game["pawns"]["local"]["name"], arrival
            if runtime.read_json(shared / SELECTABLE_SETTINGS).get("unlisted_host_resume") is True:
                record = current["world"]["native_host_save"]
                assert record["map"] == destination
                generation = native_host_save.slot_path(host.native_profile, record["slot"])
                copyfile(generation, shared / "b-unlisted-host-generation.sav")
                runtime.write_json(shared / "b-unlisted-host-generation.json", {
                    "checkpoint_revision": current["revision"], "record": record,
                })
        else:
            assert arrival["placement"] == "arrow", arrival
        notice = {"session": host.control.generation, "source": source_map, "source_visit": source_visit,
                  "map": destination, "visit": visit, "departure": departure, "arrival": arrival,
                  "revision": current["revision"]}
        if index == 1:
            notice["host_package_retry"] = host_probe
        runtime.write_json(shared / f"b-unlisted-travel-{index}.json", notice)
        sighting = await message(shared / f"a-unlisted-travel-{index}.json", lambda row: quick_slot_match(notice, row), timeout=60)
        assert sighting["verified"] and sighting["scope"] == ready["scope"] and sighting["pid"] == ready["pid"]
        await wait_for(bound, "the same character's detached save in the destination", timeout=12)
        assert checkpoint(engine)["revision"] == current["revision"]
    return bound()


async def prove_guest_runtime_exit_wall(shared, fixture, client, identity):
    from tools.silverfish import native_exit_walls

    match = lambda row: quick_slot_match(identity, row)
    for phase in ("present", "removed", "restored", "expired", "renewed"):
        staged = await message(shared / f"b-runtime-guest-wall-{phase}.json", match, timeout=45)
        expected = staged["extent"]
        raw = b""

        async def observe():
            nonlocal raw
            async with asyncio.timeout(8):
                while True:
                    frame = client.gameplay.get(native_exit_walls.KEY, {})
                    if frame.get("epoch") == identity["visit"] and frame.get("shapes") == staged["shapes"]:
                        raw = await fixture.action(227, identity["pawn"])
                        if raw.startswith(b"stock-projected-exit-wall\t"):
                            extent = [float(axis) for axis in raw.split(b"\t")[1:]]
                            if extent == expected:
                                return extent
                    await asyncio.sleep(.08)

        try:
            if phase == "expired":
                with patch.object(client.exit_wall_view, "project", return_value=None):
                    extent = await observe()
            else:
                extent = await observe()
        except TimeoutError as error:
            raise TimeoutError(f"Guest {phase} wall did not reach {expected!r}: {raw!r}") from error
        runtime.write_json(shared / f"a-runtime-guest-wall-{phase}.json", {
            **identity, "extent": extent, "shapes": staged["shapes"], "verified": True,
        })


async def prove_stock_lingering(shared, fixture, identity, *, engine=None, checkpoint=None):
    host = engine is not None
    match = lambda row: quick_slot_match(identity, row)

    async def receive(label):
        return await message(shared / f"stock-lingering-{label}.json", match, timeout=12)

    def record(label, **values):
        runtime.write_json(shared / f"stock-lingering-{label}.json", {**identity, **values})

    async def wait_action(argument, waiting):
        async with asyncio.timeout(10):
            while (reply := await fixture.action(239, argument)) == waiting:
                await asyncio.sleep(.1)
        return reply

    checks = {}
    for mode in ("stock", "named"):
        if host:
            revision = checkpoint(engine)["revision"]
            baseline = fingerprint(engine.profile, engine.session_directory)
            await receive(f"{mode}-guest-suppressed")
            try:
                result = await fixture.action(239, f"lingering-{mode}")
                assert result == b"stock-lingering-spawn\t1\ttrue", (mode, result)
                for position in ("first", "second"):
                    point = await wait_action(f"lingering-stage-{position}", b"lingering_fixture_waiting_publication")
                    coordinates = tuple(map(float, point.decode("ascii").split(",")))
                    assert len(coordinates) == 3 and all(map(math.isfinite, coordinates)), point
                    record(f"{mode}-{position}", point=point.decode("ascii"))
                    observed = await receive(f"{mode}-{position}-observed")
                    assert observed["passive"]
                    if position == "first":
                        initial, replica = coordinates, observed["actor"]
                    else:
                        assert observed["actor"] == replica and math.dist(initial, coordinates) == 700.
            finally:
                assert await fixture.action(239, "lingering-clear") == b"stock-lingering-cleared"
            assert_checkpoint_unchanged(engine, checkpoint, revision, baseline)
        else:
            result = await fixture.action(239, "lingering-reset")
            assert result == b"stock-lingering-reset", result
            result = await fixture.action(239, f"lingering-{mode}")
            assert result == b"stock-lingering-spawn\t0\ttrue", (mode, result)
            record(f"{mode}-guest-suppressed")
            for position in ("first", "second"):
                frame = await receive(f"{mode}-{position}")
                reply = await wait_action(f'lingering-read|{frame["point"]}', b"lingering_fixture_waiting_replica")
                tag, replica, collision, ticking = reply.decode("ascii").split("\t")
                assert tag == "stock-lingering-replica" and collision == ticking == "false", reply
                record(f"{mode}-{position}-observed", actor=replica, passive=True)
        checks[mode] = {"replica": replica, "passive": True}
    record("host-proof" if host else "guest-proof", verified=True, checks=checks)


async def prove_stock_pyro_contact(fixture, *, engine, wait_phase, record):
    async def action(verb):
        return await fixture.action(243, "pyro-" + verb)

    async def await_jet():
        async with asyncio.timeout(10):
            while (reply := await action("jet")) == b"pyro-jet-waiting":
                await asyncio.sleep(.08)
        assert reply == b"pyro-jet-active", reply

    async def vitals():
        row = (await action("vitals")).decode("utf8").split("\t")
        assert len(row) == 5 and row[0] == "pyro-vitals", row
        return float(row[1]), float(row[2]), row[3], row[4]

    if engine:
        await wait_phase("pyrogeist", "guest-ready-for-contact")
        try:
            entered = (await action("enter")).decode("ascii").split("\t")
            assert len(entered) == 3 and entered[0] == "pyro-entered", entered
            before, host_before = map(float, entered[1:])
            record("pyrogeist", "contact-started")
            await await_jet()
            async with asyncio.timeout(9):
                while True:
                    health, host_health, source, hits = await vitals()
                    if health < before:
                        break
                    await asyncio.sleep(.08)
            assert host_health == host_before and 0 < health < before, (health, host_health)
            assert any(hit.split("|")[:2] == ["DealDamage", source] for hit in hits.split(";")), hits
            record("pyrogeist", "contact-damage", before=before, after=health, host_health=host_health,
                   source=source, stock_hits=hits)
            await wait_phase("pyrogeist", "contact-projected")
        finally:
            restored = await action("restore")
            assert restored == b"pyro-restored", restored
    else:
        assert await action("watch") == b"pyro-watching"
        before_local, *_ = await vitals()
        record("pyrogeist", "guest-ready-for-contact")
        await wait_phase("pyrogeist", "contact-started")
        await await_jet()
        report = await wait_phase("pyrogeist", "contact-damage")
        worker = fixture.worker
        recent = minimum = before_local
        published = None
        try:
            async with asyncio.timeout(9):
                while True:
                    health, _, _, hits = await vitals()
                    recent, minimum = health, min(minimum, health)
                    view = worker.gameplay.get("native_guest_health", {})
                    published = view.get("health")
                    # Stock regeneration can advance the current host value after the first hit.
                    if (type(published) in (int, float) and math.isclose(health, published, abs_tol=.02)
                            and 0 < health < before_local - (report["before"] - report["after"]) / 2):
                        break
                    await asyncio.sleep(.08)
        except TimeoutError as error:
            local = worker.last_game.get("pawns", {}).get("local", {})
            guard = worker.last_game.get("native_client_damage", {})
            raise AssertionError(f"Pyrogeist health did not converge. Guest {before_local} -> {minimum}, "
                                 f"last {recent}, published {published}, observed {local.get('health')}, "
                                 f"guard {guard}, receipt {worker.guest_ui.health_receipt}, "
                                 f"projection error {worker.guest_ui.health_error}") from error
        assert math.isclose(before_local, report["before"], abs_tol=.02) and hits == "-", (before_local, report, hits)
        record("pyrogeist", "contact-projected", before=before_local, after=health,
               published=published, stock_hits=hits)


async def prove_stock_observer_offering(fixture, identity, *, engine, wait_phase, record, thrown=False):
    worker = fixture.worker

    async def action(verb, key=None):
        return await fixture.action(243, "observer-" + verb + ("|" + key if key else ""))

    async def await_reply(verb, expected, pending, key=None):
        async with asyncio.timeout(8):
            while (reply := await action(verb, key)) == pending:
                await asyncio.sleep(.08)
        assert reply == expected, (verb, reply)

    def is_artifact(row):
        return row.get("class_path", "").startswith("/Game/Classes/Items/Artifacts/Art_Tesseract_")

    if engine:
        started = time.time()
        if thrown == "inventory":
            from ._native_stock_inventory_drop_proof_fixture import (
                CASES, _action, _drop_delta, _inventory, _menu, _position, _projected, _receipt,
                _settled_world, PUBLISHED,
            )

            case = next(case for case in CASES if case.kind == "rifle")
            seed = uuid.uuid4().hex.upper()
            backpack = await _inventory(fixture, case, seed=seed)
            assert backpack.get(seed) == case.seed_quantity, backpack
            await _menu(fixture, "open")
            try:
                guid, actor, *pose = await _action(fixture, 117, f"{case.kind}|{seed}", "stock-drop-pressed")
                assert guid == seed
                _drop_delta(backpack, await _inventory(fixture, case), seed, case)
            finally:
                await _menu(fixture, "close")
            await _settled_world(fixture, actor, _position(pose))
            drop = await _receipt(worker, PUBLISHED, case, "host", seed)
            assert (await _projected(worker, identity, case, drop["drop_id"]))["actor"] == actor
            record("observer", "inventory-offering", drop=drop)
            await wait_phase("observer", "inventory-offering-visible")
            staged = await action("stage-inventory", actor)
            assert staged == b"observer-inventory-throw-staged", staged
            record("observer", "inventory-offering-staged", actor=actor)
            try:
                await await_reply("grab", b"observer-grab-dispatched", b"observer-fixture-waiting-offering", actor)
                record("observer", "inventory-offering-grabbed", actor=actor)
                released = await action("throw", actor)
                assert released == b"observer-throw-dispatched", released
                record("observer", "inventory-offering-thrown", actor=actor)
            finally:
                assert await action("throw-view-restore") == b"observer-throw-view-restored"
            await await_reply("consumed", b"observer-offering-consumed", b"observer-offering-present")
            retired = await wait_for(
                lambda: [row for row in worker_events(worker.control, since=started)
                         if row.get("event") == "native_resident_inventory_drop_retired"
                         and row.get("drop_id") == drop["drop_id"]],
                "the consumed stock inventory offering to retire", timeout=10,
            )
            assert len(retired) == 1 and retired[0]["guid"] == seed, retired
            assert drop["drop_id"] not in worker.resident_drops.view(worker, "host")
            _drop_delta(backpack, await _inventory(fixture, case), seed, case)
            record("observer", "inventory-offering-consumed", drop_id=drop["drop_id"], guid=seed)
            await wait_phase("observer", "inventory-offering-retired")
        elif thrown:
            staged = (await action("stage-throw")).decode("utf8").split("\t")
            assert len(staged) == 6 and staged[0] == "observer-throw-staged", staged
            actor, position = staged[1], [float(value) for value in staged[2:5]]
            pawn = worker.native_recipients()[identity["character"]]["pawn"]

            def edge(kind, lease=None):
                return next((row for row in worker_events(worker.control, since=started)
                             if row.get("event") == "native_prop_carry_action"
                             and (row.get("actor"), row.get("pawn"), row.get("edge")) == (actor, pawn, kind)
                             and (lease is None or row.get("lease") == lease)), None)

            record("observer", "throw-staged", actor=actor, position=position,
                   target=[float(value) for value in staged[5].split(",")])
            grab = await wait_for(lambda: edge("grab"), "the Observer offering's stock grip", timeout=12)
            record("observer", "grip-confirmed", grab=grab)
            throw = await wait_for(lambda: edge("throw", grab["lease"]), "the Observer offering's stock throw", timeout=12)
            assert throw["sequence"] > grab["sequence"] and throw["release_pose_reported"], throw
            record("observer", "throw-confirmed", throw=throw)
        else:
            assert await action("stage") == b"observer-offering-staged"
            assert await action("impact") == b"observer-offering-contact"
        await await_reply("consumed", b"observer-offering-consumed", b"observer-offering-present")

        def births():
            return [row for row in worker_events(worker.control, since=started)
                    if row.get("event") == "native_resident_inventory_drop_published"
                    and row.get("map") == identity["map"] and is_artifact(row)]

        first = await wait_for(births, "the Observer's stock artifact publication", timeout=12)
        assert len(first) == 1, first
        drop = first[0]
        assert drop["quantity"] == 1, drop
        await await_reply("read", b"observer-reward-visible", b"observer-reward-absent", drop["actor"])
        record("observer", "reward-published", drop=drop)

        def claims():
            return [row for row in worker_events(worker.control, since=started)
                    if row.get("event") == "native_resident_inventory_drop_claimed"
                    and row.get("drop_id") == drop["drop_id"]]

        settled = await wait_for(claims, "the guest's stock claim on the Observer reward", timeout=15)
        assert len(settled) == 1, settled
        claim = settled[0]
        assert (claim["claimed_by"], claim["guid"], claim["class_path"]) == (
            identity["character"], drop["guid"], drop["class_path"]), claim
        assert drop["drop_id"] not in worker.party.get(native_guest_drop_record.STATE, {})
        await await_reply("read", b"observer-reward-absent", b"observer-reward-visible", drop["actor"])
        pawn = worker.native_recipients()[identity["character"]]["pawn"]
        inventory = await engine.bridge.capture_guest_inventory(
            identity["session"], identity["visit"], identity["map"], identity["character"], pawn)
        expected = [claim["inventory_guid"].encode("ascii"), claim["class_path"].encode("ascii")]
        matches = [parts for line in inventory.splitlines() if (parts := line.split(b"\t", 5))[3:5] == expected]
        assert len(matches) == 1 and matches[0][:2] == [b"item", b"backpack"], matches
        record("observer", "reward-claimed", claim=claim)
        projected = await wait_phase("observer", "reward-collected")
        assert projected["guid"] == claim["inventory_guid"] and len(births()) == len(claims()) == 1
    else:
        if thrown == "inventory":
            from ._native_stock_inventory_drop_proof_fixture import CASES, _projected, _retired, _world

            case = next(case for case in CASES if case.kind == "rifle")
            offering = (await wait_phase("observer", "inventory-offering"))["drop"]
            actor = (await _projected(worker, identity, case, offering["drop_id"]))["actor"]
            assert await _world(fixture, actor) is not None
            record("observer", "inventory-offering-visible", drop_id=offering["drop_id"], actor=actor)
            await wait_phase("observer", "inventory-offering-consumed")
            await _retired(fixture, actor)
            record("observer", "inventory-offering-retired", drop_id=offering["drop_id"])
        elif thrown:
            staged = await wait_phase("observer", "throw-staged")
            from ._native_stock_guest_prop_proof_fixture import await_stock_guest_prop_approach

            await await_stock_guest_prop_approach(worker, staged["position"], identity=identity,
                                                  label="the guest's Observer offering approach")
            try:
                await await_reply("grab", b"observer-grab-dispatched", b"observer-fixture-waiting-offering", staged["actor"])
                await wait_phase("observer", "grip-confirmed")
                async with asyncio.timeout(6):
                    while True:
                        target = [float(axis) for axis in (await action("throw-target")).decode("ascii").split(",")]
                        if math.dist(target, staged["target"]) < 50:
                            break
                        await asyncio.sleep(.08)
                pressed = await action("throw", staged["actor"])
                assert pressed == b"observer-throw-dispatched", pressed
                await wait_phase("observer", "throw-confirmed")
            finally:
                assert await action("throw-view-restore") == b"observer-throw-view-restored"
        drop = (await wait_phase("observer", "reward-published"))["drop"]
        item_id = native_world_loot.player_drop_identity(drop["drop_id"])

        def settled_replica():
            row = worker.last_game.get(native_world_loot.KEY, {}).get(item_id)
            if (row and not row.get("moving") and row.get("class_path") == drop["class_path"]
                    and worker.stock_interaction_scope() == (
                        identity["session"], identity["visit"], identity["map"], identity["pawn"])):
                return row

        item = await wait_for(settled_replica, "the exact stock Observer reward on the guest", timeout=10)
        actor = item["actor"]
        await await_reply("read", b"observer-reward-visible", b"observer-reward-absent", actor)
        try:
            pressed = await action("pickup", actor)
            assert pressed == b"stock_interact_pressed", pressed
            claim = (await wait_phase("observer", "reward-claimed"))["claim"]
            guid = claim["inventory_guid"]
            await await_reply("read", b"observer-reward-absent", b"observer-reward-visible", actor)
            async with asyncio.timeout(8):
                while (stock := await action("inventory", guid)) == b"stock_reload_fixture_row_missing":
                    await asyncio.sleep(.08)
            assert stock.split(b"\t", 3)[:3] == [b"stock-reload-row", guid.encode("ascii"),
                                                      claim["class_path"].encode("ascii")], stock[:256]
        finally:
            restored = await action("restore")
            assert restored == b"observer-pickup-restored", restored
        record("observer", "reward-collected", guid=guid, actor=actor)


async def prove_stock_anomaly_map(shared, fixture, identity, *, client=None, engine=None, checkpoint=None):
    settings = runtime.read_json(shared / SELECTABLE_SETTINGS)
    thrown = "inventory" if settings.get("observer_inventory_throw") is True else settings.get("observer_guest_throw") is True

    async def wait_phase(kind, phase):
        return await message(shared / f"anomaly-map-{kind}-{phase}.json",
                             lambda row: quick_slot_match(identity, row), timeout=16)

    def record(kind, phase, **witness):
        runtime.write_json(shared / f"anomaly-map-{kind}-{phase}.json", {**identity, **witness})

    async def invoke(kind, action, result, retry=None):
        async with asyncio.timeout(9):
            while (reply := await fixture.action(243, f"sector-{action}-{kind}")) == retry:
                await asyncio.sleep(.15)
        assert reply == result, (kind, action, reply)

    if engine:
        revision = checkpoint(engine)["revision"]
        baseline = fingerprint(engine.profile, engine.session_directory)
    # Check fire against a fresh health baseline before exposing either seat to the Observer's burst.
    for index, kind in ((0, "angler"), (2, "pyrogeist"), (1, "observer")):
        if engine:
            await wait_phase(kind, "guest-roll-suppressed")
            try:
                await invoke(index, "spawn", b"anomaly-sector-spawn\t1")
                await invoke(index, "publish", b"anomaly-sector-published", b"anomaly_sector_waiting_publication")
                record(kind, "host-published")
                await wait_phase(kind, "guest-replica")
                if kind == "observer":
                    await prove_stock_observer_offering(fixture, identity, engine=engine,
                                                        wait_phase=wait_phase, record=record, thrown=thrown)
                elif kind == "pyrogeist":
                    await prove_stock_pyro_contact(fixture, engine=engine, wait_phase=wait_phase, record=record)
            finally:
                if kind == "observer" and thrown:
                    assert await fixture.action(243, "observer-reset-thrower") == b"observer-thrower-restored"
                await invoke(index, "clear", b"anomaly-sector-cleared")
        else:
            await invoke(index, "spawn", b"anomaly-sector-spawn\t0")
            record(kind, "guest-roll-suppressed")
            await wait_phase(kind, "host-published")
            await invoke(index, "read", b"anomaly-sector-passive", b"anomaly_sector_waiting_replica")
            if kind == "angler":
                await wait_for(lambda: client.angler_playback.applied,
                               "the Observatory guest's Angler color update", timeout=8)
            record(kind, "guest-replica")
            if kind == "observer":
                await prove_stock_observer_offering(fixture, identity, engine=engine,
                                                    wait_phase=wait_phase, record=record, thrown=thrown)
            elif kind == "pyrogeist":
                await prove_stock_pyro_contact(fixture, engine=engine, wait_phase=wait_phase, record=record)
    if engine:
        assert_checkpoint_unchanged(engine, checkpoint, revision, baseline)


async def travel_guest(shared, client, pause_exit, identity, name, role_frame):
    fixture = StockZoneFixture(client, pause_exit, "guest")
    before = expected = await local_inventory(fixture, name)
    identity = {**identity, "map": OBSERVATORY, "inventory": before}
    runtime.write_json(shared / "a-travel-0.json", identity)
    if os.environ.get(STOCK_ANOMALY_MAP_FLAG) == "1":
        from ._native_stock_door_live_fixture import run_optional

        await run_optional(shared, identity, "a", prove_stock_anomaly_map(shared, fixture, identity, client=client),
                           name="anomaly-map", area=OBSERVATORY, timeout=100)
    if os.environ.get(STOCK_MAP_PACKAGE_FLAG) == "1":
        from ._native_stock_door_live_fixture import run_optional

        await run_optional(shared, identity, "a", prove_guest_map_package(shared, client, identity),
                           name="map-package", area=OBSERVATORY, timeout=20)
    if os.environ.get(PARTY_RECOVERY_FLAG) == "1":
        from ._native_stock_door_live_fixture import run_optional
        from ._native_stock_party_proof_fixture import prove_guest_landing

        await run_optional(shared, identity, "a", prove_guest_landing(shared, fixture, client, identity),
                           name="landing", area=OBSERVATORY, timeout=36)
    if os.environ.get(STOCK_AVATAR_FLAG) == "1":
        from ._native_stock_door_live_fixture import run_optional

        await run_optional(shared, identity, "a", prove_remote_avatar(shared, fixture, client, identity, "a", identity["pid"]),
                           name="remote-avatar", area=OBSERVATORY, timeout=23)
    if os.environ.get(STOCK_DOOR_FLAG) == "1":
        from . import _native_stock_door_live_fixture as doors

        await doors.run_optional(shared, identity, "a", doors.observatory_slider(shared, fixture, identity),
                                 name="observatory-slider", area=OBSERVATORY)
    if os.environ.get(STOCK_QUICK_SLOT_FLAG) == "1":
        from ._native_stock_door_live_fixture import run_optional

        await run_optional(shared, identity, "a", prove_guest_quick_slot(shared, fixture, client, identity),
                           name="quick-slot", area=OBSERVATORY)
    if os.environ.get(STOCK_CRATE_FLAG) == "1":
        from . import _native_stock_crate_live_fixture as crates

        initial = {**identity, "map": OBSERVATORY}
        crate = crates.OBSERVATORY_CABINET if os.environ.get(STOCK_OBSERVATORY_CABINET_FLAG) == "1" else crates.CRATE
        await crates.run_optional(shared, initial, "a", crates.guest(shared, fixture, client, initial, crate=crate),
                                  name="crate", area=OBSERVATORY)
        if os.environ.get(crates.CLAIM_FLAG) == "1":
            await crates.run_optional(shared, initial, "a", crates.guest_claim(shared, fixture, client, initial),
                                      name="crate-claim", area=OBSERVATORY)
        if os.environ.get(crates.RUNTIME_FLAG) == "1":
            await crates.run_optional(shared, initial, "a", crates.guest_runtime(shared, fixture, client, initial),
                                      name="runtime-crate", area=OBSERVATORY)
    if os.environ.get(STOCK_PERSONAL_USE_FLAG) == "1":
        from ._native_stock_door_live_fixture import run_optional

        await run_optional(shared, identity, "a", prove_guest_personal_use(shared, fixture, client, identity),
                           name="use", area=OBSERVATORY)
        await run_optional(shared, identity, "a", prove_guest_bandage(shared, fixture, client, identity),
                           name="bandage", area=OBSERVATORY)
        await run_optional(shared, identity, "a", prove_guest_ammo_kit(shared, fixture, client, identity),
                           name="ammo-kit", area=OBSERVATORY)
        await run_optional(shared, identity, "a", prove_guest_packages(shared, fixture, client, identity),
                           name="packages", area=OBSERVATORY)
    if os.environ.get(STOCK_POWER_FLAG) == "1":
        from ._native_stock_door_live_fixture import run_optional

        await run_optional(shared, identity, "a", prove_guest_power(shared, fixture, client, identity),
                           name="power", area=OBSERVATORY)
        if os.environ.get(STOCK_LAMP_RETIREMENT_FLAG) == "1":
            await run_optional(shared, identity, "a", prove_guest_lamp_retirement(shared, fixture, client, identity),
                               name="lamp-retirement", area=OBSERVATORY, timeout=48)
        elif os.environ.get(STOCK_GAS_LAMP_FLAG) == "1":
            await run_optional(shared, identity, "a", prove_guest_gas_lamps(shared, fixture, client, identity),
                               name="gas-lamps", area=OBSERVATORY, timeout=48)
            if runtime.read_json(shared / SELECTABLE_SETTINGS).get("streamed_lamp_reports") is True:
                await run_optional(shared, identity, "a", prove_guest_streamed_lamp_reports(shared, fixture, client, identity),
                                   name="streamed-lamp-reports", area=OBSERVATORY, timeout=145)
    if os.environ.get(STOCK_COOKED_MEAL_FLAG) == "1":
        from ._native_stock_door_live_fixture import run_optional

        await run_optional(shared, identity, "a", prove_guest_cooked_meal(shared, fixture, client, identity),
                           name="cooked-meal", area=OBSERVATORY)
    if os.environ.get(STOCK_MERCHANT_FLAG) == "1":
        from ._native_stock_door_live_fixture import run_optional

        await run_optional(shared, identity, "a", prove_guest_dialogue_shop(shared, fixture, client, identity),
                           name="dialogue-shop", area=OBSERVATORY, timeout=50)
        await run_optional(shared, identity, "a", prove_guest_merchant(shared, fixture, client, identity),
                           name="merchant", area=OBSERVATORY)
        if os.environ.get(STOCK_WORKBENCH_FLAG) == "1":
            from ._native_stock_workbench_proof_fixture import prove_guest_stock_workbench

            await run_optional(shared, identity, "a", prove_guest_stock_workbench(shared, fixture, client, identity),
                               name="workbench", area=OBSERVATORY)
    if os.environ.get(STOCK_BOARD_FLAG) == "1":
        from ._native_stock_door_live_fixture import run_optional

        await run_optional(shared, identity, "a", prove_guest_board(shared, fixture, client, identity),
                           name="board", area=OBSERVATORY)
        await run_optional(shared, identity, "a", prove_guest_simmi(shared, fixture, client, identity),
                           name="simmi", area=OBSERVATORY)
        if os.environ.get(STOCK_QUEST_TRIGGER_FLAG) == "1":
            await run_optional(shared, identity, "a", prove_guest_wall_tape_trigger(shared, fixture, client, identity),
                               name="wall-tape-trigger", area=OBSERVATORY, timeout=120)
            await run_optional(shared, identity, "a", prove_guest_scripted_aggression(shared, fixture, client, identity),
                               name="scripted-aggression", area=OBSERVATORY, timeout=72)
            await run_optional(shared, identity, "a", prove_guest_campaign_counter(shared, fixture, client, identity),
                               name="campaign-counter", area=OBSERVATORY, timeout=72)
            await run_optional(shared, identity, "a", prove_guest_forge_switch(shared, fixture, client, identity),
                               name="scripted-light-switch", area=OBSERVATORY, timeout=96)
            await run_optional(shared, identity, "a", prove_guest_perdition_power(shared, fixture, client, identity),
                               name="perdition-interlock", area=OBSERVATORY, timeout=90)
    if os.environ.get(STOCK_PLACED_PICKUP_FLAG) == "1":
        from ._native_stock_door_live_fixture import run_optional
        from ._native_stock_placed_pickup_proof_fixture import prove_guest_placed_pickup, prove_guest_streamed_quest

        await run_optional(shared, identity, "a", prove_guest_placed_pickup(shared, fixture, client, identity),
                           name="placed-pickup", area=OBSERVATORY, timeout=72)
        await run_optional(shared, identity, "a", prove_guest_streamed_quest(shared, fixture, client, identity),
                           name="streamed-quest", area=OBSERVATORY, timeout=110)
    if os.environ.get(STOCK_INVENTORY_DROP_FLAG) == "1":
        from ._native_stock_door_live_fixture import run_optional
        from ._native_stock_inventory_drop_proof_fixture import prove_guest_inventory_drop

        await run_optional(shared, identity, "a", prove_guest_inventory_drop(shared, fixture, client, identity),
                           name="inventory-drop", area=OBSERVATORY, timeout=345)
    if os.environ.get(STOCK_REST_FLAG) == "1":
        from ._native_stock_door_live_fixture import run_optional
        from ._native_stock_rest_proof_fixture import prove_guest_stock_rest

        await run_optional(shared, identity, "a", prove_guest_stock_rest(shared, fixture, identity, client),
                           name="rest", area=OBSERVATORY)
        await run_optional(shared, identity, "a", prove_guest_stock_rest(shared, fixture, identity, client, spawned=True),
                           name="runtime-rest", area=OBSERVATORY)
        await run_optional(shared, identity, "a", prove_guest_stock_rest(shared, fixture, identity, client, streamed=True),
                           name="streamed-rest", area=OBSERVATORY, timeout=60)
    if os.environ.get(STOCK_NPC_IDENTITY_FLAG) == "1" and os.environ.get(STOCK_SPAWNED_NPC_SHOT_FLAG) != "1":
        from ._native_stock_door_live_fixture import run_optional

        await run_optional(shared, identity, "a", prove_guest_npc_identity(shared, fixture, identity, barter_client=client),
                           name="npc-identity", area=OBSERVATORY)
    if os.environ.get(STOCK_STASH_FLAG) == "1":
        from ._native_stock_door_live_fixture import run_optional

        await run_optional(shared, identity, "a", prove_guest_stash(shared, fixture, client, identity),
                           name="stash", area=OBSERVATORY, timeout=65)
    if os.environ.get(STOCK_LOCKPICK_FLAG) == "1":
        from ._native_stock_door_live_fixture import run_optional

        await run_optional(shared, identity, "a", prove_guest_stock_lockpick(shared, fixture, client, identity),
                           name="lockpick", area=OBSERVATORY, timeout=95)
    if all(os.environ.get(flag) == "1" for flag in (STOCK_INVENTORY_FLAG, STOCK_RELOAD_FLAG)):
        from ._native_stock_door_live_fixture import run_optional

        await run_optional(shared, identity, "a", prove_guest_backpack_merge(shared, fixture, client, identity),
                           name="backpack-merge", area=OBSERVATORY)
    if runtime.read_json(shared / SELECTABLE_SETTINGS).get("guest_runtime_exit_wall") is True:
        await prove_guest_runtime_exit_wall(shared, fixture, client, identity)

    for index, route in enumerate(ROUTES, 1):
        old = identity
        started = time.time()
        downed_travel = index == 1 and os.environ.get(PARTY_RECOVERY_FLAG) == "1"
        if downed_travel:
            from ._native_stock_door_live_fixture import run_optional
            from ._native_stock_party_proof_fixture import prove_guest_downed_travel_source

            await run_optional(shared, old, "a", prove_guest_downed_travel_source(shared, fixture, client, old),
                               name="downed-travel-source", area=OBSERVATORY, timeout=55)
        if index == 2 and os.environ.get(WIPE_TRAVEL_FLAG) == "1":
            from ._native_stock_party_proof_fixture import prove_guest_wipe_travel

            await wipe_travel_return(shared, old, "a", prove_guest_wipe_travel(shared, fixture, client, old))
            fixture.reset_wipe_token()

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
        if frame.get("native_zone_loading_support") is True:
            presentation = next((event for event in worker_events(client.control, since=started)
                                 if event.get("event") == "native_zone_loading_transition"
                                 and event.get("destination") == route.destination), {})
            unavailable = next((event.get("reason") for event in worker_events(client.control, since=started)
                                if event.get("event") == "native_guest_travel_cover_unavailable"
                                and event.get("destination") == route.destination), None)
            identity["travel_presentation"] = {
                "unavailable": unavailable,
                "title_covered": presentation.get("covered") is True,
                "stock_cue_dispatched": presentation.get("cue") is True,
                "cover_released": frame.get("native_zone_loading_cover") is None,
            }
        if os.environ.get(STOCK_QUICK_SLOT_FLAG) == "1" and (seed := quick_slot_proof(shared)):
            try:
                old_selection = old.get("quick_slot", {}).get("selection_sequence", seed["guest"]["selection_sequence"])
                identity["quick_slot"] = await observe_guest_sidearm(fixture, client, identity, seed["guest"]["guid"],
                                                                    after=old_selection)
            except (AssertionError, RuntimeError, TimeoutError) as error:
                identity["quick_slot"] = {"error": repr(error)}
        runtime.write_json(shared / f"a-travel-{index}.json", identity)
        if index == 1 and os.environ.get(STOCK_LINGERING_FLAG) == "1":
            from ._native_stock_door_live_fixture import run_optional

            await run_optional(shared, identity, "a", prove_stock_lingering(shared, fixture, identity),
                               name="lingering", area=CROSSROADS, timeout=85)
        if downed_travel:
            from ._native_stock_party_proof_fixture import prove_guest_downed_travel_arrival

            await run_optional(shared, identity, "a",
                               prove_guest_downed_travel_arrival(shared, fixture, client, old, identity),
                               name="downed-travel", timeout=75)
        if route.destination == OBSERVATORY and os.environ.get(STOCK_STASH_FLAG) == "1":
            if (stash_proof := shared / "b-stock-stash-proof.json").is_file():
                prior = runtime.read_json(stash_proof)
                assert prior["session"] == identity["session"] and prior["visit"] != identity["visit"]
                state = await fixture.action(173, prior["guid"])
                assert state.split(b"\t")[:3] == [b"stock-stash-state", b"0", b"1"], state
                _, backpack = await guest_reload_row(fixture, prior["source"])
                assert "Ammo_6_4B455DAC4579E0B5AA2B1794FFE3E788=3" in backpack
                runtime.write_json(shared / "a-stock-stash-proof.json",
                                   {**identity, "guid": prior["guid"], "verified": True, "restored_after_travel": True})
        if index == 1 and os.environ.get(CROSSROADS_TRANSPORT_FLAG) == "1":
            from ._native_stock_door_live_fixture import run_optional

            await run_optional(shared, identity, "a", sample_crossroads_transport(shared, fixture, client, identity, "a"),
                               name="crossroads-transport", timeout=CROSSROADS_TIMING_TIMEOUT)
        if index == 1 and os.environ.get(PARTY_RECOVERY_FLAG) == "1":
            from ._native_stock_door_live_fixture import run_optional
            from ._native_stock_party_proof_fixture import prove_guest_crossroads_fall

            await run_optional(shared, identity, "a", prove_guest_crossroads_fall(shared, fixture, client, identity),
                               name="crossroads-fall", timeout=60)
        if index == 1 and os.environ.get(STOCK_CRATE_FLAG) == "1" and (
                os.environ.get(STOCK_OBSERVATORY_CABINET_FLAG) != "1" or os.environ.get(STOCK_SCRIPTED_TRAVEL_FLAG) == "1"):
            from . import _native_stock_crate_live_fixture as crates

            discovered = os.environ.get(STOCK_OBSERVATORY_CABINET_FLAG) == "1"
            crate_case = "discovered-crate" if discovered else "crossroads-crate"
            crate = crates.DISCOVERED_CRATE if discovered else crates.CROSSROADS_CRATE
            await crates.run_optional(shared, identity, "a", crates.guest(
                shared, fixture, client, identity, crate=crate, name=crate_case), name=crate_case, area=CROSSROADS)
            if AUTHORED_TRUNK_TRIAL:
                from ._native_stock_door_live_fixture import run_optional

                await run_optional(shared, identity, "a", crates.guest_host_trunk(
                    shared, fixture, client, identity), name="host-trunk", area=CROSSROADS, timeout=85)
        if index == 1 and os.environ.get(STOCK_DIG_FLAG) == "1":
            from ._native_stock_door_live_fixture import run_optional

            await run_optional(shared, identity, "a", prove_guest_dig_recovery(shared, fixture, client, identity),
                               name="dig-recovery", area=CROSSROADS, timeout=60)
            await run_optional(shared, identity, "a", prove_guest_dig_recovery(
                shared, fixture, client, identity, farmhouse=True),
                name="farmhouse-excavation", area=CROSSROADS, timeout=95, requires="dig-recovery")
        if index == 1 and os.environ.get(STOCK_POWER_FLAG) == "1":
            from ._native_stock_door_live_fixture import run_optional

            await run_optional(shared, identity, "a",
                               prove_guest_power(shared, fixture, client, identity, label="warehouse-latch"),
                               name="warehouse-latch", area=CROSSROADS)
        if index == 1 and os.environ.get(STOCK_JAMMER_FLAG) == "1":
            from ._native_stock_door_live_fixture import run_optional

            await run_optional(shared, identity, "a", prove_stock_jammer_projection(shared, fixture, client, identity, "a"),
                               name="jammer", timeout=42)
        if index == 1 and os.environ.get(STOCK_AUTHORED_CONTAINERS_FLAG) == "1":
            await prove_stock_authored_containers(shared, fixture, client, client.bridge.process.profile, identity, "a")
        if index == 1 and os.environ.get(STOCK_GUEST_CLOCK_FLAG) == "1":
            from ._native_stock_door_live_fixture import run_optional

            await run_optional(shared, identity, "a", prove_stock_guest_clock(shared, client, identity, "a"),
                               name="guest-clock", timeout=23)
        if index == 1 and os.environ.get(STOCK_MUSHROOM_FLAG) == "1":
            from ._native_stock_door_live_fixture import run_optional

            await run_optional(shared, identity, "a", prove_guest_stock_mushroom(shared, fixture, client, identity),
                               name="mushroom", timeout=90)
        if index == 1 and os.environ.get(STOCK_WEATHER_FLAG) == "1":
            from ._native_stock_door_live_fixture import run_optional

            await run_optional(shared, identity, "a", prove_guest_weather(shared, fixture, client, identity),
                               name="weather")
            await run_optional(shared, identity, "a", prove_guest_rain(shared, client, identity), name="rain")
            for kind in ("siren", "lightning"):
                await run_optional(shared, identity, "a", prove_guest_weather_cue(shared, client, identity, kind),
                                   name=kind)
        if index == 1 and os.environ.get(STOCK_STORM_FLAG) == "1":
            from ._native_stock_door_live_fixture import run_optional

            await run_optional(shared, identity, "a", prove_guest_storm(shared, fixture, client, identity),
                               name="storm")
        if index == 1 and os.environ.get(STOCK_DOOR_FLAG) == "1":
            from . import _native_stock_door_live_fixture as doors

            await doors.run_optional(shared, identity, "a", doors.guest(shared, fixture, client, identity))
            if doors.guest_presses_verified(shared, identity):
                await doors.run_optional(shared, identity, "a", doors.observe_host_local(shared, fixture, client, identity),
                                         name="door-host")
            if os.environ.get(doors.STREAM_FLAG) == "1":
                await doors.run_optional(shared, identity, "a", doors.guest_streamed(shared, fixture, client, identity),
                                         name="door-stream", timeout=120)
                await doors.require_streamed_cabinet_ground(shared, identity)
        if index == 1 and os.environ.get(STOCK_HOST_PROP_FLAG) == "1":
            from ._native_stock_door_live_fixture import run_optional

            await run_optional(shared, identity, "a", prove_guest_host_prop(shared, fixture, client, identity),
                               name="host-prop", timeout=75)
        if index == 1 and os.environ.get(STOCK_TIMED_CRATE_FLAG) == "1":
            from ._native_stock_crate_live_fixture import guest_timed_streamed_crate
            from ._native_stock_door_live_fixture import run_optional

            await run_optional(shared, identity, "a", guest_timed_streamed_crate(shared, fixture, client, identity),
                               name="timed-crate", timeout=150)
        if index == 1 and os.environ.get(STOCK_GUEST_PROP_FLAG) == "1":
            from ._native_stock_door_live_fixture import run_optional
            from ._native_stock_guest_prop_proof_fixture import prove_guest_stock_prop, prove_guest_stock_prop_impact

            await run_optional(shared, identity, "a", prove_guest_stock_prop(shared, fixture, client, identity),
                               name="guest-prop")
            await run_optional(shared, identity, "a", prove_guest_stock_prop_impact(shared, fixture, client, identity),
                               name="guest-prop-impact", timeout=65, requires="guest-prop")
            await run_optional(shared, identity, "a", prove_guest_stock_ladder(shared, fixture, client, identity),
                               name="ladder", timeout=55)
        if index == 1 and os.environ.get(STOCK_FLAYER_FLAG) == "1":
            from ._native_stock_door_live_fixture import run_optional

            await run_optional(shared, identity, "a", prove_stock_flayer_defeat(shared, fixture, identity, client=client),
                               name="flayer-defeat", area=CROSSROADS, timeout=110)
    complete = await message(shared / COMPLETE, lambda row: row.get("session") == identity["session"], timeout=45)
    assert complete["legs"][-1]["arrival_visit"] == identity["visit"], complete
    combat_ready = os.environ.get(STOCK_RELOAD_FLAG) == "1" and quick_slot_proof(shared)
    if combat_ready:
        from ._native_stock_door_live_fixture import run_optional

        await run_optional(shared, identity, "a", prove_guest_reload(shared, fixture, client, identity),
                           name="reload", area=OBSERVATORY)
        if (shared / "b-stock-reload-proof.json").is_file():
            await run_optional(shared, identity, "a", prove_guest_reload_switch(shared, fixture, client, identity),
                               name="reload-switch", area=OBSERVATORY)
        if os.environ.get(STOCK_FIRE_FLAG) == "1":
            await run_optional(shared, identity, "a", prove_guest_shot(shared, fixture, client, identity),
                               name="shot", area=OBSERVATORY, requires="reload")
            await run_optional(shared, identity, "a", prove_guest_shot_contact(shared, fixture, client, identity),
                               name="shot-contact", area=OBSERVATORY, requires="shot")
    if os.environ.get(STOCK_NPC_IDENTITY_FLAG) == "1" and os.environ.get(STOCK_SPAWNED_NPC_SHOT_FLAG) == "1":
        from ._native_stock_door_live_fixture import run_optional

        await run_optional(shared, identity, "a", prove_guest_npc_identity(shared, fixture, identity, client),
                           name="npc-identity", area=OBSERVATORY, timeout=130)
    if os.environ.get(STOCK_SCRIPTED_TRAVEL_FLAG) == "1":
        identity = await scripted_stock_guest(shared, fixture, client, identity, name, role_frame)
    if os.environ.get(PARTY_RECOVERY_FLAG) == "1":
        from ._native_stock_door_live_fixture import run_optional
        from ._native_stock_party_proof_fixture import prove_guest_party

        await run_optional(shared, identity, "a", prove_guest_party(shared, fixture, client, identity),
                           name="party", area=OBSERVATORY)
        if os.environ.get("SILVERFISH_COOP_NATIVE_PARTY_WIPE_PROOF") == "1":
            from ._native_stock_party_proof_fixture import party_wipe_blocked, prove_guest_wipe

            if blocked := await party_wipe_blocked(shared, identity):
                runtime.write_json(shared / "a-stock-wipe-outcome.json", {**identity, **blocked})
            else:
                await run_optional(shared, identity, "a", prove_guest_wipe(shared, fixture, client, identity),
                                   name="wipe", area=OBSERVATORY, timeout=85)
    if os.environ.get(STOCK_MELEE_FLAG) == "1" or (combat_ready and os.environ.get(STOCK_FIRE_FLAG) == "1"):
        from ._native_stock_door_live_fixture import run_optional

        async def late_melee():
            # Complete the other proofs before a stock sweep can anger a nearby NPC.
            assert identity["map"] == OBSERVATORY, identity
            assert (client.bridge.process.pid, client.invite["character_id"]) == (
                identity["pid"], identity["character"]), identity
            previous = client.last_game.get("sequence", 0)

            def ready():
                frame = client.last_game
                pawn = frame.get("pawns", {}).get("local", {}).get("name")
                if ((client.host_session, client.zone_epoch, frame.get("map"), frame.get("save_scope"),
                     frame.get("state"), frame.get("mode"), frame.get("server_connection")) ==
                        (identity["session"], identity["visit"], OBSERVATORY, identity["scope"],
                         "connected", "client", True)
                        and frame.get("sequence", 0) > previous and named_actor(OBSERVATORY, pawn, "Player_FP_C")):
                    return frame
                return None

            frame = await wait_for(ready, "a fresh admitted guest pawn before the final melee check", timeout=8)
            identity.update(pawn=frame["pawns"]["local"]["name"],
                            sequence=role_frame(frame, "guest", client.bridge))
            runtime.write_json(shared / "a-stock-melee-ready.json",
                               {key: identity[key] for key in ("pid", "session", "visit", "map", "scope",
                                                              "character", "pawn", "sequence")})
            await message(shared / "b-stock-melee-bound.json", lambda row: quick_slot_match(identity, row)
                          and (row.get("guest_pid"), row.get("character"), row.get("guest_pawn")) ==
                          (identity["pid"], identity["character"], identity["pawn"])
                          and named_actor(OBSERVATORY, row.get("host_guest_pawn"), "Player_FP_C"), timeout=14)
            await prove_guest_melee_contact(shared, fixture, client, identity)
            collect = client.bridge.resident_personal_inputs

            def report_guest_player_component(*, limit=None):
                records = collect(limit=limit)
                for index, record in enumerate(records):
                    if record.action != native_resident_combat.MELEE:
                        continue
                    guid, payload = record.body.split("|", 1)
                    target, _, geometry = payload.split(";", 2)
                    if target.startswith("player:"):
                        # Keep the actual local strike but name a component the host lacks.
                        body = f"{guid}|{target};{GUEST_ONLY_MELEE_COMPONENT};{geometry}"
                        records[index] = replace(record, body=body)
                return records

            with patch.object(client.bridge, "resident_personal_inputs", report_guest_player_component):
                await run_optional(shared, identity, "a", prove_guest_melee_friendly_fire(shared, fixture, client, identity),
                                   name="melee-friendly-fire", area=OBSERVATORY, timeout=80)

        await run_optional(shared, identity, "a", late_melee(), name="melee", area=identity["map"], timeout=140)
        assert_stock_melee_player_cleanup(shared, "a")
    if os.environ.get("SILVERFISH_COOP_NATIVE_STOCK_DOCK_COMBAT_PROOF") == "1":
        from ._native_stock_dock_combat_proof_fixture import guest as prove_dock_combat

        identity = await prove_dock_combat(shared, fixture, client, identity, role_frame)
    if os.environ.get(STOCK_MAP_PACKAGE_FLAG) == "1":
        identity = await prove_guest_unlisted_roundtrip(shared, fixture, client, identity, name, role_frame)
    return identity


async def _stock_melee_fixture(fixture, action, argument, tag, columns):
    latest = b""
    try:
        async with asyncio.timeout(8):
            while True:
                latest = await fixture.action(action, argument)
                waiting = (latest == b"zone_fixture_pause_lease_unavailable"
                           or action == 89 and latest == b"stock_melee_waiting_guest_equipped"
                           or action == 90 and latest.startswith(b"stock_melee_waiting_guest_approach")
                           or action == 91 and latest == b"stock_melee_waiting_host_stow"
                           or action == 91 and latest == b"stock_melee_waiting_npc_contact"
                           or action == 92 and latest.startswith(b"stock_melee_waiting_cleanup_selection\t"))
                if not waiting:
                    break
                await asyncio.sleep(.12)
    except TimeoutError as error:
        raise TimeoutError(f"Stock melee action {action} stalled with {latest!r}") from error
    row = latest.decode("utf-8").split("\t")
    assert len(row) == columns and row[0] == tag, (action, latest)
    return row[1:]


async def _stock_melee_cleanup(fixture, owner, guid, original):
    try:
        result = await _stock_melee_fixture(fixture, 92, owner, "stock-melee-clean", 2)
        assert result == [guid], result
    except Exception as error:
        if original is None:
            raise
        original.add_note(f"Stock melee cleanup also reported {error}")


async def prove_guest_melee_npc_identity(shared, fixture, client, identity, key):
    match = lambda row: quick_slot_match(identity, row) and row.get("key") == key
    owner = f"local|npc:{key}"
    start = await message(shared / "b-stock-npc-melee-staged.json", match, timeout=10)
    guid, target = start["guid"], start["target"]
    staged = await _stock_melee_fixture(fixture, 89, owner, "stock-melee-guest-staged", 3)
    assert staged == [guid, target], staged
    failure = None
    try:
        since = time.time()
        for lane in range(4):
            approach = await message(shared / f"b-stock-npc-melee-approach-{lane}.json", match, timeout=8)

            def positioned():
                point = client.last_game.get("pawns", {}).get("local", {}).get("location")
                return point and math.dist(point, approach["position"]) < 35

            await wait_for(positioned, "the guest to reach the spawned NPC", timeout=6)
            used = await _stock_melee_fixture(fixture, 90, owner, "stock-melee-guest-attempt", 5)
            assert used[:2] == [guid, target] and used[2] in ("tapped", "blocked"), used
            runtime.write_json(shared / f"a-stock-npc-melee-attempt-{lane}.json",
                               {**identity, "key": key, "result": used[2], "detail": used[3]})
            if used[2] == "tapped":
                break
        else:
            raise AssertionError(f"No stock melee sweep hit the exact spawned NPC: {used!r}")
        pending = await _stock_melee_fixture(fixture, 91, owner, "stock-melee-npc-contact-deferred", 3)
        assert pending == [guid, target], pending
        event = await wait_for(lambda: next((row for row in worker_events(client.control)
                                            if row.get("event") == "native_melee_contact_relayed"
                                            and row.get("time_unix", 0) >= since), None),
                               "the deferred stock melee relay", timeout=8)
        runtime.write_json(shared / "a-stock-npc-melee-relayed.json", {
            **identity, "key": key, "sequence": event["sequence"], "operation_id": event["operation_id"],
        })
        applied = await message(shared / "b-stock-npc-melee-applied.json", match, timeout=10)
        proof = applied["contact"]
        request = f"{identity['session']}@{identity['visit']}@{proof['sequence']}@{proof['contact']}"
        replay = await client.gameplay_action(native_resident_combat.MELEE, proof["operation_id"], request)
        assert replay[native_resident_combat.MeleeContactInput.result_key] == proof, replay
        runtime.write_json(shared / "a-stock-npc-melee-replayed.json", {**identity, "key": key, "contact": proof})
    except BaseException as error:
        failure = error
        raise
    finally:
        await _stock_melee_cleanup(fixture, owner, guid, failure)
    runtime.write_json(shared / "a-stock-npc-melee-cleaned.json", {**identity, "key": key, "guid": guid})


async def prove_host_melee_npc_identity(shared, fixture, host, identity, pawn, key):
    match = lambda row: quick_slot_match(identity, row) and row.get("key") == key
    character = identity["character"]
    owner = f"{host.last_game['save_scope']}|{character}|{pawn}|npc:{key}"
    guid, target, health, *position = await _stock_melee_fixture(fixture, 88, owner, "stock-melee-host-staged", 7)
    before = float(health)
    assert target.startswith("npc:") and before > 0

    async def readback():
        row = await _stock_melee_fixture(fixture, 91, owner, "stock-melee-host-readback", 8)
        assert row[:2] == [guid, target] and float(row[2]) == before, row
        return float(row[3]), row[6] == "1"

    failure = None
    try:
        runtime.write_json(shared / "b-stock-npc-melee-staged.json", {**identity, "key": key, "guid": guid, "target": target})
        async with asyncio.timeout(8):
            while not (await readback())[1]:
                await asyncio.sleep(.12)
        for lane in range(4):
            if lane:
                new_guid, new_target, new_health, *position = await _stock_melee_fixture(
                    fixture, 88, owner, "stock-melee-host-staged", 7)
                assert (new_guid, new_target, float(new_health)) == (guid, target, before)
            runtime.write_json(shared / f"b-stock-npc-melee-approach-{lane}.json",
                               {**identity, "key": key, "position": list(map(float, position))})
            attempt = await message(shared / f"a-stock-npc-melee-attempt-{lane}.json", match, timeout=8)
            if attempt["result"] == "tapped":
                break
        else:
            raise AssertionError(f"Guest's stock sweeps were blocked: {attempt!r}")
        event = await message(shared / "a-stock-npc-melee-relayed.json", match, timeout=10)
        (visit, _, _), receipts = host.resident_combat.melee_completed[character]
        assert (visit.session, visit.epoch, visit.area, visit.pawn) == (identity["session"], identity["visit"], OBSERVATORY, pawn)
        _, result = receipts[event["sequence"]]
        contact = result[native_resident_combat.MeleeContactInput.result_key]
        assert contact["operation_id"] == event["operation_id"] and contact["contact"].startswith(f"{guid}|{target};"), contact
        assert contact["effect"] == "hit", contact
        after, _ = await readback()
        assert 0 < after < before, (before, after, contact)
        runtime.write_json(shared / "b-stock-npc-melee-applied.json", {**identity, "key": key, "contact": contact})
        repeated = await message(shared / "a-stock-npc-melee-replayed.json", match, timeout=8)
        assert repeated["contact"] == contact and (await readback())[0] == after, repeated
        cleaned = await message(shared / "a-stock-npc-melee-cleaned.json", match, timeout=8)
        assert cleaned["guid"] == guid, cleaned
        runtime.write_json(shared / "b-stock-npc-melee-proof.json", {
            **identity, "key": key, "verified": True, "deferred": True, "before": before, "after": after, "contact": contact,
        })
    except BaseException as error:
        failure = error
        raise
    finally:
        await _stock_melee_cleanup(fixture, owner, guid, failure)


async def prove_guest_melee_contact(shared, fixture, client, identity):
    match = lambda row: quick_slot_match(identity, row)
    initial = fingerprint(client.bridge.process.profile)
    prepared = await message(shared / "b-stock-melee-staged.json", match, timeout=10)
    guid, target = prepared["guid"], prepared["target"]
    relay = client.guest_personal_actions
    send = relay._send
    local_motion = {}
    contacts = asyncio.Queue()

    async def observe_send(worker, record):
        if (worker is not client or not isinstance(record, native_resident_combat.MeleeContactInput)
                or not record.body.startswith(f"{guid}|")):
            return await send(worker, record)
        actor = record.body.split("|", 1)[1].split(";", 1)[0]
        if actor != target:
            # The stock contact runs after the approach trace. Keep unexpected
            # hits out of the isolated world while the pair moves to a new lane.
            contacts.put_nowait((record.sequence, actor))
            return False
        if not local_motion:
            contacts.put_nowait((record.sequence, actor))
            row = await _stock_melee_fixture(fixture, 91, "local", "stock-melee-guest-motion", 8)
            assert row[:2] == [guid, target], row
            speed, displacement = map(float, row[2:4])
            role, awake_before, awake = map(int, row[4:])
            local_motion.update(speed=speed, displacement=displacement, role=role, awake_before=awake_before, awake=awake)
            feedback = await _stock_melee_fixture(fixture, 91, "local|impact-fx", "stock-melee-impact-fx", 8)
            assert feedback[:4] == [guid, target, "1", "0"], feedback
            local_motion.update(impulses=int(feedback[4]), movement_notifications=int(feedback[5]),
                                swept_moves=int(feedback[6]))
            runtime.write_json(shared / "a-stock-melee-before-relay.json", {
                **identity, **local_motion, "report": record.body,
            })
            await message(shared / "b-stock-melee-stowed.json", match, timeout=10)
        return await send(worker, record)

    async def stage():
        staged = await _stock_melee_fixture(fixture, 89, "local", "stock-melee-guest-staged", 3)
        assert staged == [guid, target], staged

    observer = patch.object(relay, "_send", observe_send)
    observer.start()
    failure = None
    try:
        await stage()
        await message(shared / "b-stock-melee-held.json", match, timeout=10)
        started = time.time()
        for lane in range(4):
            approach = await message(shared / f"b-stock-melee-approach-{lane}.json", match, timeout=8)

            def positioned():
                point = client.last_game.get("pawns", {}).get("local", {}).get("location")
                return point and math.dist(point, approach["position"]) < 35

            await wait_for(positioned, "the guest to reach the stock toolbox approach", timeout=6)
            used = await _stock_melee_fixture(fixture, 90, "local", "stock-melee-guest-attempt", 5)
            assert used[:2] == [guid, target] and used[2] in {"blocked", "tapped"}, used
            result, detail = used[2:4]
            if result == "tapped":
                assert 0 < float(detail) < 1000, used
                try:
                    async with asyncio.timeout(5):
                        sequence, actor = await contacts.get()
                except TimeoutError as error:
                    raise AssertionError("No stock contact after the toolbox swing") from error
                if actor != target:
                    result, detail = "intercepted", actor
                    if lane != 3:
                        await _stock_melee_cleanup(fixture, "local", guid, None)
                        await stage()
            runtime.write_json(shared / f"a-stock-melee-attempt-{lane}.json",
                               {**identity, "result": result, "detail": detail})
            if result == "tapped":
                break
        else:
            raise AssertionError(f"No stock swing contacted the toolbox on four approaches: {result} {detail}")
        contact = await wait_for(lambda: next((event for event in worker_events(client.control)
                                               if event.get("time_unix", 0) >= started
                                               and event.get("sequence") == sequence
                                               and event.get("event", "").startswith("native_melee_contact_")), None),
                                 "the guest's stock melee contact relay", timeout=10)
        assert contact["event"] == "native_melee_contact_relayed", contact
        assert local_motion and (local_motion["role"], local_motion["awake_before"], local_motion["awake"]) == (1, 0, 1), local_motion
        assert max(local_motion["speed"], local_motion["displacement"]) > .1, local_motion
        runtime.write_json(shared / "a-stock-melee-contact.json",
                           {**identity, "operation_id": contact["operation_id"], "sequence": contact["sequence"]})
        applied = await message(shared / "b-stock-melee-applied.json", match, timeout=22)
        proof = applied["contact"]
        assert (proof["sequence"], proof["operation_id"]) == (contact["sequence"], contact["operation_id"]), contact
        requested = f"{identity['session']}@{identity['visit']}@{proof['sequence']}@{proof['contact']}"
        replay = await client.gameplay_action(native_resident_combat.MELEE, proof["operation_id"], requested)
        assert replay[native_resident_combat.MeleeContactInput.result_key] == proof, replay
        assert fingerprint(client.bridge.process.profile) == initial
        runtime.write_json(shared / "a-stock-melee-replayed.json", {
            **identity, "verified": True, "contact": proof, "local_motion_before_relay": local_motion,
        })
    except BaseException as error:
        failure = error
        raise
    finally:
        observer.stop()
        await _stock_melee_cleanup(fixture, "local", guid, failure)
    runtime.write_json(shared / "a-stock-melee-cleaned.json", {**identity, "guid": guid})


async def prove_host_melee_contact(shared, fixture, engine, host, identity, character, pawn, checkpoint):
    match = lambda row: quick_slot_match(identity, row)
    owner = f"{host.last_game['save_scope']}|{character}|{pawn}"
    revision = checkpoint(engine)["revision"]
    initial = fingerprint(engine.profile, engine.session_directory)
    async def stage():
        guid, target, health, *position = await _stock_melee_fixture(fixture, 88, owner, "stock-melee-host-staged", 7)
        return guid, target, float(health), list(map(float, position))

    guid, target, before, position = await stage()

    async def readback():
        row = await _stock_melee_fixture(fixture, 91, owner, "stock-melee-host-readback", 8)
        assert row[:2] == [guid, target] and float(row[2]) == before and row[6] in ("0", "1"), row
        return float(row[3]), float(row[4]), float(row[5]), row[6] == "1"

    def outcome(operation):
        (visit, _, _), receipts = host.resident_combat.melee_completed.get(character, ((None, None, None), {}))
        if visit is None or (visit.session, visit.epoch, visit.area, visit.pawn) != (
                identity["session"], identity["visit"], OBSERVATORY, pawn):
            return None
        _, result = receipts.get(operation["sequence"], (None, {}))
        proof = result.get(native_resident_combat.MeleeContactInput.result_key)
        return proof if proof and proof["operation_id"] == operation["operation_id"] else None

    failure = None
    try:
        assert before > 0
        runtime.write_json(shared / "b-stock-melee-staged.json",
                           {**identity, "guid": guid, "target": target, "health": before})
        async with asyncio.timeout(10):
            while not (await readback())[3]:
                await asyncio.sleep(.12)
        def admitted():
            rows = host.last_game.get(native_footsteps.PLAYER_ROWS, {})
            return (rows[pawn],) if pawn in rows else None

        player, = await wait_for(admitted, "the guest's admitted avatar identity", timeout=5)
        since = time.time()
        with lose_stock_combat_reply(engine.bridge, native_resident_combat.MELEE,
                                     lambda body: body.startswith(f"{guid}|{target};")):
            runtime.write_json(shared / "b-stock-melee-held.json", {**identity, "guid": guid})
            for lane in range(4):
                if lane:
                    next_guid, next_target, next_health, position = await stage()
                    assert (next_guid, next_target, next_health) == (guid, target, before)
                runtime.write_json(shared / f"b-stock-melee-approach-{lane}.json", {**identity, "position": position})
                attempt = await message(shared / f"a-stock-melee-attempt-{lane}.json", match, timeout=14)
                if attempt["result"] == "tapped":
                    break
            else:
                raise AssertionError(f"Guest could not reach the toolbox with a stock sweep: {attempt!r}")
            predicted = await message(shared / "a-stock-melee-before-relay.json", match, timeout=10)
            assert predicted["report"].startswith(f"{guid}|{target};"), predicted
            stowed = await _stock_melee_fixture(fixture, 91, f"{owner}|stow", "stock-melee-host-stowed", 3)
            assert stowed == [guid, target] and not (await readback())[3], stowed
            runtime.write_json(shared / "b-stock-melee-stowed.json", {**identity, "guid": guid})
            operation = await message(shared / "a-stock-melee-contact.json", match, timeout=12)
            contact = await wait_for(lambda: outcome(operation), "the host's melee receipt for the guest's action", timeout=10)
        runtime.write_json(shared / "b-stock-melee-receipt.json", {**identity, "contact": contact})
        assert contact["contact"].startswith(f"{guid}|{target};"), contact
        latest = None
        try:
            async with asyncio.timeout(5):
                while True:
                    latest = await readback()
                    after, displacement, speed, _held = latest
                    if 0 <= after < before and (displacement > .1 or speed > .1):
                        break
                    await asyncio.sleep(.10)
        except TimeoutError as error:
            raise AssertionError(f"Stock toolbox damage and motion were not verified: {latest!r}") from error
        runtime.write_json(shared / "b-stock-melee-applied.json", {**identity, "contact": contact})
        replay = await message(shared / "a-stock-melee-replayed.json", match, timeout=8)
        assert replay["contact"] == contact and (await readback())[0] == after
        feedback = await _stock_melee_fixture(fixture, 91, f"{owner}|impact-fx", "stock-melee-impact-fx", 8)
        assert feedback[:4] == [guid, target, "1", "1"], feedback
        cleaned = await message(shared / "a-stock-melee-cleaned.json", match, timeout=8)
        assert cleaned["guid"] == guid, cleaned
        cue = await wait_for(lambda: next((row for row in worker_events(host.control)
                                          if row.get("event") == "native_avatar_melee_played"
                                          and row.get("player_id") == player
                                          and row.get("time_unix", 0) >= since), None),
                             "the guest's stock swing on the host avatar", timeout=4)
        mirror = assert_checkpoint_unchanged(engine, checkpoint, revision, initial)
        runtime.write_json(shared / "b-stock-melee-proof.json", {
            **identity, "verified": True, "target": target, "guid": guid, "before": before, "after": after,
            "displacement_cm": displacement, "speed_cm_s": speed, "contact": contact, "avatar_clip": cue["clip"],
            "stowed_before_relay": True,
            "stock_impact_fx_after_stow": int(feedback[2]),
            "stock_impulses": int(feedback[4]),
            "prior_checkpoint_mirror": mirror,
            "read_only_recovery": True,
        })
    except BaseException as error:
        failure = error
        raise
    finally:
        await _stock_melee_cleanup(fixture, owner, guid, failure)


async def prove_guest_melee_friendly_fire(shared, fixture, client, identity):
    match = lambda row: quick_slot_match(identity, row)
    initial = fingerprint(client.bridge.process.profile)
    results = {}
    for enabled in (False, True):
        stem = f"stock-melee-player-{'on' if enabled else 'off'}"
        ready = await message(shared / f"b-{stem}-ready.json", match, timeout=12)
        guid, target = ready["guid"], ready["target"]
        assert re.fullmatch(r"player:[0-9]+", target), ready
        argument = f"local|{target}|" + ",".join(f"{axis:.4f}" for axis in ready["aim"])
        runtime.write_json(shared / f"a-{stem}-started.json", identity)
        try:
            assert await _stock_melee_fixture(fixture, 89, argument, "stock-melee-guest-staged", 3) == [guid, target]
            runtime.write_json(shared / f"a-{stem}-held.json", {**identity, "guid": guid, "target": target})
            for lane in range(4):
                approach = await message(shared / f"b-{stem}-approach-{lane}.json", match, timeout=9)
                assert (approach["guid"], approach["target"], approach["aim"]) == (guid, target, ready["aim"])

                def stance_sample():
                    game = client.last_game
                    pawn = game.get("pawns", {}).get("local", {})
                    point = pawn.get("location")
                    return game.get("sequence"), point if pawn.get("name") == identity["pawn"] else None

                waiting_since = time.monotonic()
                previous = None

                def settled_stance():
                    nonlocal previous
                    frame, point = stance_sample()
                    if type(frame) is not int or not point or math.dist(point, approach["position"]) > 5:
                        previous = None
                        return None
                    if previous is not None and frame <= previous[0]:
                        return None
                    stable = previous is not None and math.dist(previous[1], point) <= 2.5
                    previous = frame, point
                    return point if stable else None

                try:
                    before = await wait_for(settled_stance, "the guest's replicated stationary melee stance", timeout=6)
                except AssertionError as error:
                    frame, point = stance_sample()
                    distance = math.dist(point, approach["position"]) if point else None
                    elapsed = time.monotonic() - waiting_since
                    raise AssertionError(
                        f"{stem} lane {lane} did not settle in {elapsed:.3f}s. "
                        f"Frame={frame}, staged={approach['position']}, guest={point}, distance_cm={distance}"
                    ) from error
                stance_wait_ms = round((time.monotonic() - waiting_since) * 1000, 1)
                since = time.time()
                reply = await _stock_melee_fixture(fixture, 90, argument, "stock-melee-guest-attempt", 5)
                assert reply[:2] == [guid, target] and reply[2] in {"blocked", "tapped"}, reply
                runtime.write_json(shared / f"a-{stem}-attempt-{lane}.json", {
                    **identity, "result": reply[2], "detail": reply[3], "position": before,
                    "staged_position": approach["position"], "stance_wait_ms": stance_wait_ms,
                    "stance_error_cm": math.dist(before, approach["position"]),
                })
                if reply[2] == "tapped":
                    break
            else:
                raise AssertionError(f"No guest sweep selected the exact host player: {reply!r}")

            event = await wait_for(lambda: next((row for row in worker_events(client.control)
                                   if row.get("time_unix", 0) >= since and row.get("event", "").startswith(
                                       "native_melee_contact_")), None),
                                   "the guest's stock melee contact to settle", timeout=10)
            if enabled:
                assert event["event"] == "native_melee_contact_relayed", event
            else:
                assert event["event"] == "native_melee_contact_rejected" and event.get("reason") == (
                    "reported_contact_friendly_fire_disabled"), event
            _, after = stance_sample()
            assert after and math.dist(before, after) <= 10, (before, after, approach["position"], stance_wait_ms)
            runtime.write_json(shared / f"a-{stem}-contact.json", {**identity, "event": event, "target": target})
            settled = await message(shared / f"b-{stem}-settled.json", match, timeout=14)
            if enabled:
                proof = settled["contact"]
                assert (proof["sequence"], proof["operation_id"]) == (event["sequence"], event["operation_id"])
                request = f"{identity['session']}@{identity['visit']}@{event['sequence']}@{proof['contact']}"
                duplicate = await client.gameplay_action(native_resident_combat.MELEE, event["operation_id"], request)
                assert duplicate[native_resident_combat.MeleeContactInput.result_key] == proof
            runtime.write_json(shared / f"a-{stem}-checked.json", {**identity, "operation": event["operation_id"]})
            results[stem] = {"event": event, "stationary_cm": math.dist(before, after), "host": settled["vitals"]}
        finally:
            try:
                await _stock_melee_cleanup(fixture, argument, guid, None)
            except Exception:
                runtime.write_json(shared / "a-stock-melee-player-cleanup-failed.json", identity)
                raise
            runtime.write_json(shared / f"a-{stem}-cleaned.json", {**identity, "guid": guid})
    assert fingerprint(client.bridge.process.profile) == initial
    runtime.write_json(shared / "a-stock-melee-friendly-fire-proof.json", {**identity, "verified": True, "modes": results})


def stock_damage_rows(value):
    hits = []
    if value == "-":
        return hits
    for row in value.split(";"):
        method, source, before, after = row.split("|")
        before, after = float(before), float(after)
        assert method and source and math.isfinite(before) and math.isfinite(after) and before > after, row
        hits.append({"method": method, "source": source, "before": before, "after": after})
    return hits


async def prove_host_melee_friendly_fire(shared, fixture, engine, host, identity, character, pawn, checkpoint):
    match = lambda row: quick_slot_match(identity, row)
    scope = host.last_game["save_scope"]
    owner = f"{scope}|{character}|{pawn}|player"
    guest_source = pawn.split(" ", 1)[1]
    revision = checkpoint(engine)["revision"]
    initial = fingerprint(engine.profile, engine.session_directory)
    results = {}

    async def rule(enabled):
        result = await engine.bridge.command("native-resident-host-friendly-fire", scope, "1" if enabled else "0")
        action = "enabled" if enabled else "disabled"
        assert result.get("ack", {}).get("message") == f"native_friendly_fire_{action}", result.get("ack")

    def receipt(event):
        (visit, _, _), receipts = host.resident_combat.melee_completed.get(character, ((None, None, None), {}))
        if visit is None or (visit.session, visit.epoch, visit.area, visit.pawn) != (
                identity["session"], identity["visit"], OBSERVATORY, pawn):
            return None
        _, result = receipts.get(event["sequence"], (None, {}))
        proof = result.get(native_resident_combat.MeleeContactInput.result_key)
        return proof if proof and proof["operation_id"] == event["operation_id"] else None

    async def stage():
        guid, target, hp, regen, *coords = await _stock_melee_fixture(
            fixture, 88, owner, "stock-melee-player-staged", 11)
        position, aim = list(map(float, coords[:3])), list(map(float, coords[3:]))
        return {**identity, "guid": guid, "target": target, "vitals": [float(hp), float(regen)],
                "position": position, "aim": aim}

    guid = "EBD502C901224172B283C30AF740991E"
    try:
        for enabled in (False, True):
            stem = f"stock-melee-player-{'on' if enabled else 'off'}"
            await rule(enabled)
            runtime.write_json(shared / f"b-{stem}-started.json", identity)
            try:
                ready = await stage()
                assert ready["guid"] == guid and re.fullmatch(r"player:[0-9]+", ready["target"]), ready
                runtime.write_json(shared / f"b-{stem}-ready.json", ready)

                async def vitals():
                    item, player, hp, regen, held, trace = await _stock_melee_fixture(
                        fixture, 91, owner, "stock-melee-player-readback", 7)
                    assert (item, player) == (guid, ready["target"]) and held in {"0", "1"}
                    return [float(hp), float(regen)], held == "1", stock_damage_rows(trace)

                await message(shared / f"a-{stem}-held.json", match)
                async with asyncio.timeout(8):
                    while not (await vitals())[1]:
                        await asyncio.sleep(.08)
                player = host.last_game.get(native_footsteps.PLAYER_ROWS, {}).get(pawn)
                assert type(player) is int, player
                since = time.time()
                for lane in range(4):
                    approach = ready if lane == 0 else await stage()
                    assert all(approach[key] == ready[key] for key in ("guid", "target", "vitals", "aim")), approach
                    runtime.write_json(shared / f"b-{stem}-approach-{lane}.json", approach)
                    attempt = await message(shared / f"a-{stem}-attempt-{lane}.json", match, timeout=12)
                    if attempt["result"] == "tapped":
                        break
                else:
                    raise AssertionError(f"Stock melee never swept the exact host player: {attempt!r}")
                report = await message(shared / f"a-{stem}-contact.json", match, timeout=12)
                event, target = report["event"], ready["target"]
                assert report["target"] == target
                contact = None
                if enabled:
                    contact = await wait_for(lambda: receipt(event), "the exact enrolled guest's player hit", timeout=5)
                    assert contact["contact"].startswith(f"{guid}|{target};{GUEST_ONLY_MELEE_COMPONENT};"), contact
                    assert contact["effect"] == "hit", contact
                after, _, damage = await vitals()
                runtime.write_json(shared / f"b-{stem}-damage.json",
                                   {**identity, "vitals": after, "damage": damage, "contact": contact})
                guest_hits = [hit for hit in damage if hit["source"] == guest_source]
                if enabled:
                    assert len(guest_hits) == 1, (guest_source, damage, after, contact)
                    hit = guest_hits[0]
                    assert 0 < hit["before"] - hit["after"] < 80 and after[0] > 1, (hit, damage, after)
                else:
                    assert receipt(event) is None and not guest_hits, (ready, after, event, damage)
                assert ready["vitals"][0] - after[0] <= sum(hit["before"] - hit["after"] for hit in damage) + .01, (
                    ready, after, damage)
                cue = await wait_for(lambda: next((row for row in worker_events(host.control)
                                      if row.get("event") == "native_avatar_melee_played" and row.get("player_id") == player
                                      and row.get("time_unix", 0) >= since), None),
                                     "the observer's real guest melee cue", timeout=5)
                settled = {**identity, "contact": contact, "vitals": after, "avatar_clip": cue["clip"]}
                runtime.write_json(shared / f"b-{stem}-settled.json", settled)
                checked = await message(shared / f"a-{stem}-checked.json", match, timeout=10)
                assert checked["operation"] == event["operation_id"]
                replayed, _, replay_damage = await vitals()
                assert [hit for hit in replay_damage if hit["source"] == guest_source] == guest_hits, replay_damage
                assert after[0] - replayed[0] <= sum(
                    hit["before"] - hit["after"] for hit in replay_damage[len(damage):]) + .01, (after, replayed, replay_damage)
                results[stem] = {"before": ready["vitals"], "after": after, "target": target,
                                 "contact": contact, "avatar_clip": cue["clip"], "damage": damage}
            finally:
                try:
                    await _stock_melee_cleanup(fixture, owner, guid, None)
                except Exception:
                    runtime.write_json(shared / "b-stock-melee-player-cleanup-failed.json", identity)
                    raise
                runtime.write_json(shared / f"b-{stem}-cleaned.json", {**identity, "guid": guid})
            await message(shared / f"a-{stem}-cleaned.json", match, timeout=9)
    finally:
        try:
            await rule(False)
            runtime.write_json(shared / "b-stock-melee-player-rule-restored.json", identity)
        except Exception:
            runtime.write_json(shared / "b-stock-melee-player-cleanup-failed.json", identity)
            raise
    mirror = assert_checkpoint_unchanged(engine, checkpoint, revision, initial)
    runtime.write_json(shared / "b-stock-melee-friendly-fire-proof.json", {
        **identity, "verified": True, "modes": results, "prior_checkpoint_mirror": mirror,
    })


def assert_stock_melee_player_cleanup(shared, side):
    assert not (shared / f"{side}-stock-melee-player-cleanup-failed.json").is_file()
    started = False
    for mode in ("off", "on"):
        stem = f"{side}-stock-melee-player-{mode}"
        if (shared / f"{stem}-started.json").is_file():
            started = True
            assert (shared / f"{stem}-cleaned.json").is_file(), "The stock melee fixture left staged inventory or vitals"
    if side == "b" and started:
        assert (shared / "b-stock-melee-player-rule-restored.json").is_file(), "The stock melee rule was not restored"


async def prove_stock_exit_wall_lifecycle(shared, fixture, host, engine, pawn, checkpoint):
    prior = fingerprint(engine.profile, engine.session_directory)
    visit = host.native_request_visit()
    revision = checkpoint(engine)["revision"]

    async def wait_for_wall(step, pending):
        reply = b""
        try:
            async with asyncio.timeout(5):
                while (reply := await fixture.action(step, pawn)) in pending:
                    await asyncio.sleep(.08)
                return reply
        except TimeoutError as error:
            raise TimeoutError(f"Wall probe {step} did not settle after {reply!r}") from error

    outcomes = []
    for source in ("actor", "overlap", "query"):
        try:
            disabled = await fixture.action(219, f"{source}|{pawn}")
            assert disabled == f"stock-wall-source-disabled\t{source}".encode(), disabled
            passed = await wait_for_wall(220, (b"stock-wall-fixture-waiting-for-removal",))
            assert passed == b"stock-wall-disabled-pawn-passed", (source, passed)
        finally:
            restored = await fixture.action(221, pawn)
        assert restored == b"stock-wall-source-restored", (source, restored)
        blocked = await wait_for_wall(199, (b"zone_fixture_wall_no_blocker_hit",
                                           b"zone_fixture_wall_separated_pawn_crossed"))
        assert blocked == b"stock_wall_blocked_separated_host", (source, blocked)
        assert host.native_request_visit() == visit and checkpoint(engine)["revision"] == revision
        outcomes.append(source)
    runtime.write_json(shared / "b-wall-source-collision-modes.json", {
        "verified": True, "map": visit[1], "visit": visit[0], "revision": revision, "modes": outcomes,
    })

    async def read_shape():
        reply = await wait_for_wall(222, (b"stock-wall-fixture-waiting-for-resize",
                                          b"zone_fixture_wall_no_blocker_hit",
                                          b"zone_fixture_wall_separated_pawn_crossed"))
        fields = reply.split(b"\t")
        assert len(fields) == 3 and fields[0] == b"stock-wall-fixture-sized", reply
        return [float(value) for value in fields[1:]]

    original = await read_shape()
    try:
        assert await fixture.action(219, f"resize|{pawn}") == b"stock-wall-source-resized"
        enlarged = await read_shape()
        assert all(abs(after - before - 60) < .15 for before, after in zip(original, enlarged)), (original, enlarged)
    finally:
        restored = await fixture.action(221, pawn)
    assert restored == b"stock-wall-source-restored", restored
    assert await read_shape() == original
    assert host.native_request_visit() == visit and checkpoint(engine)["revision"] == revision
    assert fingerprint(engine.profile, engine.session_directory) == prior
    runtime.write_json(shared / "b-wall-source-lifecycle.json", {
        "verified": True, "map": visit[1], "visit": visit[0], "revision": revision, "modes": outcomes,
        "original_extent": original, "enlarged_extent": enlarged,
    })


async def prove_host_runtime_exit_wall_guest(shared, fixture, host, guest, pawn, extent, stock_extent):
    from tools.silverfish import native_exit_walls

    async def settle(phase, target):
        def shape_ready():
            game = host.last_game
            shapes = game.get(native_exit_walls.KEY)
            if phase == "removed":
                return (shapes,) if shapes == "-" else None
            if shapes and shapes != "-":
                return (shapes,)
            return None

        shapes, = await wait_for(shape_ready, f"the host {phase} runtime exit shape", timeout=8)
        runtime.write_json(shared / f"b-runtime-guest-wall-{phase}.json", {
            **guest, "extent": target, "shapes": shapes,
        })
        applied = await message(shared / f"a-runtime-guest-wall-{phase}.json",
                                lambda row: quick_slot_match(guest, row), timeout=12)
        assert applied["verified"] and applied["extent"] == target and applied["shapes"] == shapes, applied

    await settle("present", extent)
    try:
        disabled = await fixture.action(228, pawn)
        assert disabled == b"stock-runtime-exit-disabled", disabled
        await settle("removed", stock_extent)
    finally:
        enabled = await fixture.action(229, pawn)
    assert enabled == b"stock-runtime-exit-enabled", enabled
    await settle("restored", extent)
    await settle("expired", stock_extent)
    await settle("renewed", extent)


async def travel_host(shared, engine, host, pause_exit, identity, character, pawn, name, checkpoint, bound):
    fixture = StockZoneFixture(host, pause_exit, "host")
    session = identity["session"]
    guest = await message(shared / "a-travel-0.json", lambda row: row.get("session") == session, timeout=28)
    expected = await detached_inventory(engine.bridge, host, name, character, pawn)
    assert guest["inventory"] == expected
    if os.environ.get(STOCK_ANOMALY_MAP_FLAG) == "1":
        from ._native_stock_door_live_fixture import run_optional

        await run_optional(shared, guest, "b", prove_stock_anomaly_map(shared, fixture, guest, engine=engine,
                           checkpoint=checkpoint), name="anomaly-map", area=OBSERVATORY, timeout=100)
    if os.environ.get(STOCK_MAP_PACKAGE_FLAG) == "1":
        from ._native_stock_door_live_fixture import run_optional

        await run_optional(shared, guest, "b", prove_host_map_package(shared, engine, host, guest, character, checkpoint),
                           name="map-package", area=OBSERVATORY, timeout=20)
    if os.environ.get(PARTY_RECOVERY_FLAG) == "1":
        from ._native_stock_door_live_fixture import run_optional
        from ._native_stock_party_proof_fixture import prove_host_landing

        await run_optional(shared, guest, "b", prove_host_landing(shared, fixture, engine, host, guest, pawn, checkpoint),
                           name="landing", area=OBSERVATORY, timeout=36)
    if os.environ.get(STOCK_AVATAR_FLAG) == "1":
        from ._native_stock_door_live_fixture import run_optional

        await run_optional(shared, guest, "b", prove_remote_avatar(shared, fixture, host, guest, "b", engine.pid),
                           name="remote-avatar", area=OBSERVATORY, timeout=23)
    if os.environ.get(STOCK_DOOR_FLAG) == "1":
        from . import _native_stock_door_live_fixture as doors

        await doors.run_optional(
            shared, guest, "b", doors.observatory_slider(
                shared, fixture, guest, host_roster={"a": pawn, "b": identity["pawn"]}),
            name="observatory-slider", area=OBSERVATORY,
        )
    if os.environ.get(STOCK_QUICK_SLOT_FLAG) == "1":
        from ._native_stock_door_live_fixture import run_optional

        await run_optional(shared, guest, "b", prove_host_quick_slot(shared, fixture, engine, host, guest,
                                                                     character, pawn, checkpoint),
                           name="quick-slot", area=OBSERVATORY)
    if os.environ.get(STOCK_CRATE_FLAG) == "1":
        from . import _native_stock_crate_live_fixture as crates

        crate = crates.OBSERVATORY_CABINET if os.environ.get(STOCK_OBSERVATORY_CABINET_FLAG) == "1" else crates.CRATE
        await crates.run_optional(shared, guest, "b", crates.host(shared, fixture, engine, host, guest,
                                                                 character, pawn, checkpoint, crate=crate),
                                  name="crate", area=OBSERVATORY)
        if os.environ.get(crates.CLAIM_FLAG) == "1":
            await crates.run_optional(shared, guest, "b", crates.host_claim(shared, fixture, engine, host, guest,
                                                                            character, pawn, checkpoint),
                                      name="crate-claim", area=OBSERVATORY)
        if os.environ.get(crates.RUNTIME_FLAG) == "1":
            await crates.run_optional(shared, guest, "b", crates.host_runtime(shared, fixture, engine, host, guest,
                                                                              character, pawn, checkpoint),
                                      name="runtime-crate", area=OBSERVATORY)
    if os.environ.get(STOCK_PERSONAL_USE_FLAG) == "1":
        from ._native_stock_door_live_fixture import run_optional

        await run_optional(shared, guest, "b", prove_host_personal_use(shared, fixture, engine, host, guest,
                                                                        character, pawn, checkpoint),
                           name="use", area=OBSERVATORY)
        await run_optional(shared, guest, "b", prove_host_bandage(shared, fixture, engine, host, guest,
                                                                  character, pawn, checkpoint),
                           name="bandage", area=OBSERVATORY)
        await run_optional(shared, guest, "b", prove_host_ammo_kit(shared, fixture, engine, host, guest,
                                                                  character, pawn, checkpoint),
                           name="ammo-kit", area=OBSERVATORY)
        await run_optional(shared, guest, "b", prove_host_packages(shared, fixture, engine, host, guest,
                                                                  character, pawn, checkpoint),
                           name="packages", area=OBSERVATORY)
    if os.environ.get(STOCK_POWER_FLAG) == "1":
        from ._native_stock_door_live_fixture import run_optional

        await run_optional(shared, guest, "b", prove_host_power(shared, fixture, engine, host, guest, checkpoint),
                           name="power", area=OBSERVATORY)
        if os.environ.get(STOCK_LAMP_RETIREMENT_FLAG) == "1":
            await run_optional(shared, guest, "b", prove_host_lamp_retirement(shared, fixture, engine, host, guest, checkpoint),
                               name="lamp-retirement", area=OBSERVATORY, timeout=48)
        elif os.environ.get(STOCK_GAS_LAMP_FLAG) == "1":
            await run_optional(shared, guest, "b", prove_host_gas_lamps(shared, fixture, engine, guest, checkpoint),
                               name="gas-lamps", area=OBSERVATORY, timeout=48)
            if runtime.read_json(shared / SELECTABLE_SETTINGS).get("streamed_lamp_reports") is True:
                await run_optional(shared, guest, "b",
                                   prove_host_streamed_lamp_reports(shared, fixture, engine, host, guest, checkpoint),
                                   name="streamed-lamp-reports", area=OBSERVATORY, timeout=145)
    if os.environ.get(STOCK_COOKED_MEAL_FLAG) == "1":
        from ._native_stock_door_live_fixture import run_optional

        await run_optional(shared, guest, "b", prove_host_cooked_meal(shared, fixture, host, guest, pawn,
                                                                      checkpoint, engine),
                           name="cooked-meal", area=OBSERVATORY)
    if os.environ.get(STOCK_MERCHANT_FLAG) == "1":
        from ._native_stock_door_live_fixture import run_optional

        await run_optional(shared, guest, "b", prove_host_dialogue_shop(shared, fixture, engine, guest, pawn, checkpoint),
                           name="dialogue-shop", area=OBSERVATORY, timeout=50)
        await run_optional(shared, guest, "b", prove_host_merchant(shared, fixture, host, guest, character, pawn,
                                                                   checkpoint, engine),
                           name="merchant", area=OBSERVATORY)
        if os.environ.get(STOCK_WORKBENCH_FLAG) == "1":
            from ._native_stock_workbench_proof_fixture import prove_host_stock_workbench

            await run_optional(shared, guest, "b",
                               prove_host_stock_workbench(shared, fixture, engine, guest, pawn, checkpoint),
                               name="workbench", area=OBSERVATORY)
    if os.environ.get(STOCK_BOARD_FLAG) == "1":
        from ._native_stock_door_live_fixture import run_optional

        await run_optional(shared, guest, "b", prove_host_board(shared, fixture, host, guest, character, pawn,
                                                                checkpoint, engine), name="board", area=OBSERVATORY)
        await run_optional(shared, guest, "b", prove_host_simmi(shared, fixture, host, guest, character, pawn,
                                                                checkpoint, engine), name="simmi", area=OBSERVATORY)
        if os.environ.get(STOCK_QUEST_TRIGGER_FLAG) == "1":
            await run_optional(shared, guest, "b",
                               prove_host_wall_tape_trigger(shared, fixture, host, guest, checkpoint, engine),
                               name="wall-tape-trigger", area=OBSERVATORY, timeout=120)
            await run_optional(shared, guest, "b", prove_host_scripted_aggression(shared, fixture, guest, pawn, checkpoint, engine),
                               name="scripted-aggression", area=OBSERVATORY, timeout=72)
            await run_optional(shared, guest, "b",
                               prove_host_campaign_counter(shared, fixture, guest, checkpoint, engine),
                               name="campaign-counter", area=OBSERVATORY, timeout=72)
            await run_optional(shared, guest, "b", prove_host_forge_switch(shared, fixture, guest, checkpoint, engine),
                               name="scripted-light-switch", area=OBSERVATORY, timeout=96)
            await run_optional(shared, guest, "b", prove_host_perdition_power(shared, fixture, guest, checkpoint, engine),
                               name="perdition-interlock", area=OBSERVATORY, timeout=90)
    if os.environ.get(STOCK_PLACED_PICKUP_FLAG) == "1":
        from ._native_stock_door_live_fixture import run_optional
        from ._native_stock_placed_pickup_proof_fixture import prove_host_placed_pickup, prove_host_streamed_quest

        await run_optional(shared, guest, "b",
                           prove_host_placed_pickup(shared, fixture, engine, host, guest, character, pawn, checkpoint),
                           name="placed-pickup", area=OBSERVATORY, timeout=72)
        await run_optional(shared, guest, "b",
                           prove_host_streamed_quest(shared, fixture, engine, host, guest, checkpoint),
                           name="streamed-quest", area=OBSERVATORY, timeout=110)
    if os.environ.get(STOCK_INVENTORY_DROP_FLAG) == "1":
        from ._native_stock_door_live_fixture import run_optional
        from ._native_stock_inventory_drop_proof_fixture import prove_host_inventory_drop

        await run_optional(shared, guest, "b",
                           prove_host_inventory_drop(shared, fixture, engine, host, guest, character, pawn, checkpoint,
                                                     assert_checkpoint_unchanged),
                           name="inventory-drop", area=OBSERVATORY, timeout=345)
    if os.environ.get(STOCK_REST_FLAG) == "1":
        from ._native_stock_door_live_fixture import run_optional
        from ._native_stock_rest_proof_fixture import prove_host_stock_rest

        await run_optional(shared, guest, "b", prove_host_stock_rest(shared, fixture, guest, pawn, checkpoint, engine, host),
                           name="rest", area=OBSERVATORY)
        await run_optional(shared, guest, "b",
                           prove_host_stock_rest(shared, fixture, guest, pawn, checkpoint, engine, host, spawned=True),
                           name="runtime-rest", area=OBSERVATORY)
        await run_optional(shared, guest, "b",
                           prove_host_stock_rest(shared, fixture, guest, pawn, checkpoint, engine, host, streamed=True),
                           name="streamed-rest", area=OBSERVATORY, timeout=60)
    if os.environ.get(STOCK_NPC_IDENTITY_FLAG) == "1" and os.environ.get(STOCK_SPAWNED_NPC_SHOT_FLAG) != "1":
        from ._native_stock_door_live_fixture import run_optional

        await run_optional(shared, guest, "b", prove_host_npc_identity(shared, fixture, guest, checkpoint, engine),
                           name="npc-identity", area=OBSERVATORY)
    if os.environ.get(STOCK_STASH_FLAG) == "1":
        from ._native_stock_door_live_fixture import run_optional

        await run_optional(shared, guest, "b", prove_host_stash(shared, fixture, engine, host, guest,
                                                                character, pawn, checkpoint),
                           name="stash", area=OBSERVATORY, timeout=65)
    if os.environ.get(STOCK_LOCKPICK_FLAG) == "1":
        from ._native_stock_door_live_fixture import run_optional

        await run_optional(shared, guest, "b", prove_host_stock_lockpick(shared, fixture, engine, host, guest,
                                                                        character, pawn, checkpoint),
                           name="lockpick", area=OBSERVATORY, timeout=95)
    if all(os.environ.get(flag) == "1" for flag in (STOCK_INVENTORY_FLAG, STOCK_RELOAD_FLAG)):
        from ._native_stock_door_live_fixture import run_optional

        await run_optional(shared, guest, "b", prove_host_backpack_merge(shared, fixture, engine, host, guest,
                                                                         character, pawn, checkpoint),
                           name="backpack-merge", area=OBSERVATORY)
    old_driver = None
    legs = []

    def prior_event(route, actor):
        matches = [row for row in worker_events(host.control) if
                   row.get("event") == "native_authored_zone_request" and row.get("source") == route.source
                   and row.get("destination") == route.destination and row.get("actor") == actor
                   and row.get("entrance") == route.entrance]
        assert len(matches) <= 1, matches
        return matches[0] if matches else None

    for index, route in enumerate(ROUTES, 1):
        source_guest = guest
        downed_travel = index == 1 and os.environ.get(PARTY_RECOVERY_FLAG) == "1"
        start = host.last_game
        driver = start["native_roster"]["driver"]
        assert start["map"] == route.source and start["save_scope"] == identity["scope"]
        assert host.zone_epoch == guest["visit"] and (old_driver is None or old_driver == driver)
        revision = checkpoint(engine)["revision"]
        quick_slot_departure = None
        departure_item = {}
        if os.environ.get(STOCK_QUICK_SLOT_FLAG) == "1" and (seed := quick_slot_proof(shared)):
            guid = seed["host"]["guid"]
            rounds = rounds_after_crossroads(shared) if index > 1 else 7
            try:
                quick_slot_departure = await quick_slot_canonical(engine, host, character, pawn, guid, route.source, rounds,
                                                                  captured=departure_item)
            except (AssertionError, KeyError, RuntimeError, TimeoutError) as error:
                quick_slot_departure = {"error": repr(error)}
        recovered = False
        if index == 2 and os.environ.get(WIPE_TRAVEL_FLAG) == "1":
            from ._native_stock_party_proof_fixture import prove_host_wipe_travel

            recovered = await wipe_travel_return(
                shared, guest, "b", prove_host_wipe_travel(shared, fixture, engine, host, guest,
                                                             character, pawn, checkpoint), host=host,
            )
            fixture.reset_wipe_token()
        if recovered:
            wipe_proof = runtime.read_json(shared / "b-stock-wipe-travel-proof.json")
            assert wipe_proof["verified"] and wipe_proof["map"] == route.destination
            assert (wipe_proof["session"], wipe_proof["source_driver"]) == (session, driver)
            visit = wipe_proof["visit"]
            event = {"kind": "party_wipe", "source": route.source, "destination": route.destination,
                     "receipt": wipe_proof["departure"]}
            assert checkpoint(engine)["revision"] > revision
        else:
            actor = route.actor
            assert prior_event(route, actor) is None
            for step, result in ((2, b"stock_approach_positioned"), (3, b"stock_approach_positioned")):
                actual = await fixture.action(step, pawn)
                assert actual == result, (route, step, actual)
            if downed_travel:
                from ._native_stock_door_live_fixture import run_optional
                from ._native_stock_party_proof_fixture import prove_host_downed_travel_source

                await run_optional(shared, guest, "b", prove_host_downed_travel_source(
                    shared, fixture, engine, host, guest, pawn, checkpoint, identity["scope"]),
                    name="downed-travel-source", area=OBSERVATORY, timeout=55)
            lifecycle = index == 1 and runtime.read_json(shared / SELECTABLE_SETTINGS).get("stock_wall_lifecycle") is True
            runtime_exit = lifecycle and runtime.read_json(shared / SELECTABLE_SETTINGS).get("stock_runtime_exit") is True
            sweep = lifecycle or index == 1 and os.environ.get("SILVERFISH_COOP_NATIVE_STOCK_EXIT_WALL_PROOF") == "1"
            if sweep:
                actual = await fixture.action(198, pawn)
                assert actual == b"stock_wall_party_separated", (route, actual)
                # The pair approached together before this test. Wait for that approach to expire.
                await asyncio.sleep(1)
                actual = await fixture.action(199, pawn)
                assert actual == b"stock_wall_blocked_separated_host", (route, actual)
                if lifecycle:
                    await prove_stock_exit_wall_lifecycle(shared, fixture, host, engine, pawn, checkpoint)
            staged, blocker = None, None
            try:
                if runtime_exit:
                    actual = await fixture.action(223, pawn)
                    prefix = b"stock-runtime-exit-staged\t"
                    assert actual.startswith(prefix), actual
                    staged = actor = actual.removeprefix(prefix).decode("ascii")
                    pending = (b"stock-wall-fixture-waiting-for-resize", b"zone_fixture_wall_separated_pawn_crossed",
                               b"zone_fixture_wall_no_blocker_hit")
                    try:
                        async with asyncio.timeout(5):
                            while True:
                                actual = await fixture.action(224, pawn)
                                if actual not in pending and not actual.startswith(b"zone_fixture_wall_hit_wrong_actor:"):
                                    break
                                await asyncio.sleep(.08)
                    except TimeoutError as error:
                        raise TimeoutError(f"Runtime exit blocker did not settle after {actual!r}") from error
                    assert actual.startswith(b"stock-wall-fixture-sized\t"), actual
                    blocker = [float(value) for value in actual.split(b"\t")[1:]]
                    assert prior_event(route, actor) is None and checkpoint(engine)["revision"] == revision
                if sweep:
                    actual = await fixture.action(2, pawn)
                    assert actual == b"stock_approach_positioned", (route, actual)
                if runtime_exit and runtime.read_json(shared / SELECTABLE_SETTINGS).get("guest_runtime_exit_wall") is True:
                    lifecycle_proof = runtime.read_json(shared / "b-wall-source-lifecycle.json")
                    await prove_host_runtime_exit_wall_guest(shared, fixture, host, guest, pawn, blocker,
                                                            lifecycle_proof["original_extent"])
                    assert checkpoint(engine)["revision"] == revision
                crossing = 225 if runtime_exit else 200 if sweep else 4
                async with asyncio.timeout(5):
                    while True:
                        actual = await fixture.action(crossing, pawn)
                        if actual != b"zone_fixture_wall_waiting_for_regroup":
                            break
                        await asyncio.sleep(.075)
                assert actual == b"stock_overlap_entered", (route, crossing, actual)
                event = await wait_for(lambda: prior_event(route, actor),
                                       f"the exact stock overlap result on leg {index}", timeout=42)
            except Exception as error:
                if staged and host.native_request_visit()[:2] == (source_guest["visit"], route.source):
                    try:
                        removed = await fixture.action(226, pawn)
                        if removed != b"stock-runtime-exit-removed":
                            error.add_note(f"Runtime exit fixture cleanup returned {removed!r}")
                    except Exception as cleanup:
                        error.add_note(f"Runtime exit fixture cleanup failed: {cleanup}")
                raise
            assert event.get("kind") == "overlap" and type(event.get("exit_crossing")) is int and event["exit_crossing"] > 0
            if runtime_exit:
                assert event["discovered"] and event["travel_time_step"] == 7, event
                runtime.write_json(shared / "b-runtime-overlap-exit.json", {
                    "verified": True, "source_visit": source_guest["visit"], "revision": revision,
                    "actor": staged, "blocker_extent": blocker, "departure": event,
                })
            result = event["result"]
            assert result["ok"] and result["map"] == route.destination and result["entrance"] == route.entrance, event
            visit = result["travel_epoch"]
            ready, = (row for row in worker_events(host.control) if row.get("event") == "native_departure_reports_checked"
                      and row.get("epoch") == source_guest["visit"] and row.get("kind") == "exit")
            assert ready["awaiting"] == 0 and ready["time_unix"] <= event["time_unix"], (ready, event)
            assert checkpoint(engine)["revision"] == result["revision"] > revision, result
        assert visit != guest["visit"] and visit == host.zone_epoch
        committed = checkpoint(engine)
        if index == 2 and os.environ.get(STOCK_AUTHORED_CONTAINERS_FLAG) == "1":
            retained = committed["world"]["party"].get(native_loot.STATE_KEY, {})
            for path in shared.glob("b-stock-container-*-proof.json"):
                proof = runtime.read_json(path)
                assert proof["session"] == session and proof["map"] == route.source
                roll = proof["roll"]
                assert native_loot.public_roll(retained[roll["crate"]]) == roll, retained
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
        if recovered:
            arrival = wipe_proof["arrival"]
            assert (wipe_proof["destination_driver"], wipe_proof["guest_pawn"], wipe_proof["guest_save"]) == (
                old_driver, target, guest_save,
            )
        else:
            arrival = frame.get("native_authored_arrival", {})
            assert arrival.get("destination") == route.destination and arrival.get("placement") == "arrow", arrival
            assert arrival.get("actor", "").endswith("." + route.arrival_actor), arrival
        assert guest["inventory"] == expected, (route, guest["inventory"], expected)
        inventory = await detached_inventory(engine.bridge, host, name, character, target)
        assert inventory == expected, (route, inventory, expected)
        legs.append({"departure": event, "arrival": arrival, "arrival_visit": visit, "source_driver": driver,
                     "destination_driver": old_driver, "guest_pawn": target, "guest_save": guest_save,
                     "verified_inventory": inventory})
        if os.environ.get(STOCK_QUICK_SLOT_FLAG) == "1" and (seed := quick_slot_proof(shared)):
            arrival_item = {}
            try:
                guid = seed["host"]["guid"]
                rounds = rounds_after_crossroads(shared) if index > 1 else 7
                payload = await quick_slot_canonical(engine, host, character, target, guid, route.destination, rounds,
                                                     captured=arrival_item)
                local = guest["quick_slot"]
                assert local["guid"] == guid and local["selected"] == 1 and local["actor"] != seed["guest"]["actor"]
                assert payload == quick_slot_departure, (payload, quick_slot_departure)
                legs[-1]["quick_slot"] = {"verified": True, "guid": guid, "guest": local, "canonical_slot": 1,
                                          "payload_sha256": payload}
            except (AssertionError, KeyError, RuntimeError, TimeoutError) as error:
                legs[-1]["quick_slot"] = {"verified": False, "error": repr(error),
                    "departure_item": departure_item, "arrival_item": arrival_item}
                runtime.write_json(shared / f"b-stock-quick-slot-crossing-{index}.json", {
                    "session": session, "visit": visit, "source": route.source, "destination": route.destination,
                    **legs[-1]["quick_slot"],
                })
        pawn = target
        if index == 1 and os.environ.get(STOCK_LINGERING_FLAG) == "1":
            from ._native_stock_door_live_fixture import run_optional

            await run_optional(shared, guest, "b", prove_stock_lingering(shared, fixture, guest,
                               engine=engine, checkpoint=checkpoint), name="lingering", area=CROSSROADS, timeout=85)
        if downed_travel:
            from ._native_stock_party_proof_fixture import prove_host_downed_travel_arrival

            await run_optional(shared, guest, "b", prove_host_downed_travel_arrival(
                shared, fixture, engine, host, source_guest, guest, pawn, checkpoint, identity["scope"]),
                name="downed-travel", timeout=75)
        if index == 1 and os.environ.get(CROSSROADS_TRANSPORT_FLAG) == "1":
            from ._native_stock_door_live_fixture import run_optional

            await run_optional(shared, guest, "b", sample_crossroads_transport(shared, fixture, host, guest, "b"),
                               name="crossroads-transport", timeout=CROSSROADS_TIMING_TIMEOUT)
        if index == 1 and os.environ.get(PARTY_RECOVERY_FLAG) == "1":
            from ._native_stock_door_live_fixture import run_optional
            from ._native_stock_party_proof_fixture import prove_host_crossroads_fall

            await run_optional(shared, guest, "b",
                               prove_host_crossroads_fall(shared, fixture, engine, host, guest, character, pawn, checkpoint,
                                                          host_scope=identity["scope"]),
                               name="crossroads-fall", timeout=60)
        if index == 1 and os.environ.get(STOCK_CRATE_FLAG) == "1" and (
                os.environ.get(STOCK_OBSERVATORY_CABINET_FLAG) != "1" or os.environ.get(STOCK_SCRIPTED_TRAVEL_FLAG) == "1"):
            from . import _native_stock_crate_live_fixture as crates

            discovered = os.environ.get(STOCK_OBSERVATORY_CABINET_FLAG) == "1"
            crate_case = "discovered-crate" if discovered else "crossroads-crate"
            crate = crates.DISCOVERED_CRATE if discovered else crates.CROSSROADS_CRATE
            await crates.run_optional(shared, guest, "b", crates.host(
                shared, fixture, engine, host, guest, character, pawn, checkpoint,
                crate=crate, name=crate_case), name=crate_case, area=CROSSROADS)
            if AUTHORED_TRUNK_TRIAL:
                from ._native_stock_door_live_fixture import run_optional

                await run_optional(shared, guest, "b", crates.host_stock_trunk(
                    shared, fixture, engine, host, guest, pawn, checkpoint), name="host-trunk", area=CROSSROADS, timeout=85)
        if index == 1 and os.environ.get(STOCK_DIG_FLAG) == "1":
            from ._native_stock_door_live_fixture import run_optional

            await run_optional(shared, guest, "b", prove_host_dig_recovery(
                shared, fixture, engine, host, guest, character, pawn, checkpoint),
                name="dig-recovery", area=CROSSROADS, timeout=60)
            await run_optional(shared, guest, "b", prove_host_dig_recovery(
                shared, fixture, engine, host, guest, character, pawn, checkpoint, farmhouse=True),
                name="farmhouse-excavation", area=CROSSROADS, timeout=95, requires="dig-recovery")
        if index == 1 and os.environ.get(STOCK_POWER_FLAG) == "1":
            from ._native_stock_door_live_fixture import run_optional

            await run_optional(shared, guest, "b", prove_host_power(
                shared, fixture, engine, host, guest, checkpoint, label="warehouse-latch", actor=WAREHOUSE_LATCH),
                name="warehouse-latch", area=CROSSROADS)
        if index == 1 and os.environ.get(STOCK_JAMMER_FLAG) == "1":
            from ._native_stock_door_live_fixture import run_optional

            await run_optional(shared, guest, "b", prove_stock_jammer_projection(
                shared, fixture, host, guest, "b", engine=engine, host_pawn=pawn), name="jammer", timeout=42)
        if index == 1 and os.environ.get(STOCK_AUTHORED_CONTAINERS_FLAG) == "1":
            await prove_stock_authored_containers(shared, fixture, host, engine.profile, guest, "b", host_guest_pawn=pawn)
        if index == 1 and os.environ.get(STOCK_GUEST_CLOCK_FLAG) == "1":
            from ._native_stock_door_live_fixture import run_optional

            await run_optional(shared, guest, "b", prove_stock_guest_clock(shared, host, guest, "b"),
                               name="guest-clock", timeout=23)
        if index == 1 and os.environ.get(STOCK_MUSHROOM_FLAG) == "1":
            from ._native_stock_door_live_fixture import run_optional

            await run_optional(shared, guest, "b", prove_host_stock_mushroom(shared, fixture, engine, host, guest,
                                                                             character, pawn, checkpoint),
                               name="mushroom", timeout=90)
        if index == 1 and os.environ.get(STOCK_WEATHER_FLAG) == "1":
            from ._native_stock_door_live_fixture import run_optional

            await run_optional(shared, guest, "b", prove_host_weather(shared, fixture, engine, host, guest, checkpoint),
                               name="weather")
            await run_optional(shared, guest, "b", prove_host_rain(shared, fixture, engine, host, guest, checkpoint),
                               name="rain")
            for kind in ("siren", "lightning"):
                await run_optional(shared, guest, "b",
                                   prove_host_weather_cue(shared, fixture, engine, host, guest, checkpoint, kind), name=kind)
        if index == 1 and os.environ.get(STOCK_STORM_FLAG) == "1":
            from ._native_stock_door_live_fixture import run_optional

            await run_optional(shared, guest, "b", prove_host_storm(shared, fixture, engine, host, guest, checkpoint),
                               name="storm")
        if index == 1 and os.environ.get(STOCK_DOOR_FLAG) == "1":
            from . import _native_stock_door_live_fixture as doors

            await doors.run_optional(shared, guest, "b", doors.host(shared, fixture, engine, host, guest,
                                                                   character, pawn, checkpoint))
            if doors.guest_presses_verified(shared, guest):
                await doors.run_optional(shared, guest, "b",
                                         doors.press_host_local(shared, fixture, engine, host, guest, character, checkpoint),
                                         name="door-host")
            if os.environ.get(doors.STREAM_FLAG) == "1":
                await doors.run_optional(shared, guest, "b",
                                         doors.host_streamed(shared, fixture, engine, host, guest, character, pawn, checkpoint),
                                         name="door-stream", timeout=120)
                await doors.require_streamed_cabinet_ground(shared, guest)
        if index == 1 and os.environ.get(STOCK_HOST_PROP_FLAG) == "1":
            from ._native_stock_door_live_fixture import run_optional

            await run_optional(shared, guest, "b", prove_host_local_prop(shared, fixture, engine, guest, pawn, checkpoint),
                               name="host-prop", timeout=75)
        if index == 1 and os.environ.get(STOCK_TIMED_CRATE_FLAG) == "1":
            from ._native_stock_crate_live_fixture import host_timed_streamed_crate
            from ._native_stock_door_live_fixture import run_optional

            await run_optional(shared, guest, "b",
                               host_timed_streamed_crate(shared, fixture, engine, host, guest, character, pawn, checkpoint),
                               name="timed-crate", timeout=150)
        if index == 1 and os.environ.get(STOCK_GUEST_PROP_FLAG) == "1":
            from ._native_stock_door_live_fixture import run_optional
            from ._native_stock_guest_prop_proof_fixture import prove_host_stock_guest_prop, prove_host_stock_guest_prop_impact

            await run_optional(shared, guest, "b", prove_host_stock_guest_prop(shared, fixture, engine, guest, pawn, checkpoint),
                               name="guest-prop")
            await run_optional(shared, guest, "b",
                               prove_host_stock_guest_prop_impact(shared, fixture, engine, guest, pawn, checkpoint),
                               name="guest-prop-impact", timeout=65, requires="guest-prop")
            await run_optional(shared, guest, "b", prove_host_stock_ladder(shared, fixture, engine, guest, pawn, checkpoint),
                               name="ladder", timeout=55)
        if index == 1 and os.environ.get(STOCK_FLAYER_FLAG) == "1":
            from ._native_stock_door_live_fixture import run_optional

            await run_optional(shared, guest, "b", prove_stock_flayer_defeat(
                shared, fixture, guest, engine=engine, host=host, pawn=pawn, checkpoint=checkpoint),
                name="flayer-defeat", area=CROSSROADS, timeout=110)
    runtime.write_json(shared / COMPLETE, {"pid": engine.pid, "session": session, "legs": legs,
                                         "verified": True, "character": character})
    combat_ready = os.environ.get(STOCK_RELOAD_FLAG) == "1" and quick_slot_proof(shared)
    if combat_ready:
        from ._native_stock_door_live_fixture import run_optional

        await run_optional(shared, guest, "b", prove_host_reload(shared, fixture, engine, host, guest,
                                                                  character, pawn, checkpoint),
                           name="reload", area=OBSERVATORY)
        if (shared / "b-stock-reload-proof.json").is_file():
            await run_optional(shared, guest, "b",
                               prove_host_reload_switch(shared, fixture, engine, host, guest, character, pawn, checkpoint),
                               name="reload-switch", area=OBSERVATORY)
        if os.environ.get(STOCK_FIRE_FLAG) == "1":
            await run_optional(shared, guest, "b", prove_host_shot(shared, engine, host, guest, character, pawn, checkpoint),
                               name="shot", area=OBSERVATORY, requires="reload")
            await run_optional(shared, guest, "b",
                               prove_host_shot_contact(shared, fixture, engine, host, guest, character, pawn, checkpoint),
                               name="shot-contact", area=OBSERVATORY, requires="shot")
    if os.environ.get(STOCK_NPC_IDENTITY_FLAG) == "1" and os.environ.get(STOCK_SPAWNED_NPC_SHOT_FLAG) == "1":
        from ._native_stock_door_live_fixture import run_optional

        await run_optional(shared, guest, "b", prove_host_npc_identity(shared, fixture, guest, checkpoint, engine,
                                                                      host, pawn),
                           name="npc-identity", area=OBSERVATORY, timeout=130)
    if os.environ.get(STOCK_SCRIPTED_TRAVEL_FLAG) == "1":
        pawn, guest = await scripted_stock_host(shared, fixture, engine, host, identity, guest,
                                                character, checkpoint, bound)
    if os.environ.get(PARTY_RECOVERY_FLAG) == "1":
        from ._native_stock_door_live_fixture import run_optional
        from ._native_stock_party_proof_fixture import prove_host_party

        await run_optional(shared, guest, "b", prove_host_party(shared, fixture, engine, host, guest, character, pawn, checkpoint),
                           name="party", area=OBSERVATORY)
        if os.environ.get("SILVERFISH_COOP_NATIVE_PARTY_WIPE_PROOF") == "1":
            from ._native_stock_party_proof_fixture import party_wipe_blocked, prove_host_wipe

            if blocked := await party_wipe_blocked(shared, guest):
                runtime.write_json(shared / "b-stock-wipe-outcome.json", {**guest, **blocked})
            else:
                await run_optional(
                    shared, guest, "b", prove_host_wipe(shared, fixture, engine, host, guest, character, pawn, checkpoint),
                    name="wipe", area=OBSERVATORY, timeout=85,
                )
    if os.environ.get(STOCK_MELEE_FLAG) == "1" or (combat_ready and os.environ.get(STOCK_FIRE_FLAG) == "1"):
        from ._native_stock_door_live_fixture import run_optional

        async def late_melee():
            nonlocal pawn
            assert guest["map"] == OBSERVATORY and engine.pid == identity["pid"] != guest["pid"], guest
            guest_ready = await message(
                shared / "a-stock-melee-ready.json",
                lambda row: quick_slot_match(guest, row)
                and (row.get("pid"), row.get("character"), row.get("scope")) == (
                    guest["pid"], character, guest["scope"])
                and row.get("sequence", 0) >= guest["sequence"]
                and named_actor(OBSERVATORY, row.get("pawn"), "Player_FP_C"),
                timeout=12,
            )
            previous = host.last_game.get("sequence", 0)

            def ready():
                frame = host.last_game
                target = bound()
                if ((host.control.generation, host.zone_epoch, frame.get("map"), frame.get("save_scope"),
                     frame.get("state"), frame.get("mode"), frame.get("server_connection"), frame.get("remote_clients")) ==
                        (session, guest["visit"], OBSERVATORY, identity["scope"], "hosting", "host", False, 1)
                        and not host.transitioning and frame.get("sequence", 0) > previous
                        and named_actor(OBSERVATORY, target, "Player_FP_C")
                        and target != frame.get("pawns", {}).get("local", {}).get("name")):
                    return target
                return None

            pawn = await wait_for(ready, "the fresh detached guest mirror before the final melee check", timeout=8)
            guest.update(pawn=guest_ready["pawn"], sequence=guest_ready["sequence"], host_guest_pawn=pawn)
            downed = {owner: host.party["players"].get(owner, {}).get("downed") for owner in ("host", character)}
            assert (downed == {"host": False, character: False} and host.party["wipe"] is None
                    and not host.party["pending_spawns"]), ("unsafe melee after party recovery", downed,
                                                          bool(host.party["wipe"]), bool(host.party["pending_spawns"]))
            runtime.write_json(shared / "b-stock-melee-bound.json",
                               {**guest_ready, "pid": engine.pid, "guest_pid": guest_ready["pid"],
                                "guest_pawn": guest_ready["pawn"], "host_guest_pawn": pawn})
            await prove_host_melee_contact(shared, fixture, engine, host, guest, character, pawn, checkpoint)
            await run_optional(shared, guest, "b",
                               prove_host_melee_friendly_fire(shared, fixture, engine, host, guest, character, pawn, checkpoint),
                               name="melee-friendly-fire", area=OBSERVATORY, timeout=80)

        await run_optional(shared, guest, "b", late_melee(), name="melee", area=guest["map"], timeout=140)
        assert_stock_melee_player_cleanup(shared, "b")
    if os.environ.get("SILVERFISH_COOP_NATIVE_STOCK_DOCK_COMBAT_PROOF") == "1":
        from ._native_stock_dock_combat_proof_fixture import host as prove_dock_combat

        pawn = await prove_dock_combat(shared, fixture, engine, host, identity, guest, pawn, checkpoint, bound)
    if os.environ.get(STOCK_MAP_PACKAGE_FLAG) == "1":
        pawn = await prove_host_unlisted_roundtrip(shared, fixture, engine, host, character, checkpoint, bound)
    return pawn

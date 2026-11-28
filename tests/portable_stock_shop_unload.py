"""Verify stock package opening and Take Ammo in the stock merchant backpack."""

import asyncio
import math
import time

from live_multi_smoke import campaign_save_hashes, saved_hashes
from portable_guest_world_start import resident_events, wait_resident_status
from tools.silverfish import native_finite_shop, native_guest_consumable, native_inventory
from tools.silverfish.control import submit
from tools.silverfish.guest_weapon_profiles import NINE_MM_AP, NINE_MM_BALL, THIRTY_06_FMJ
from tools.silverfish.native_gold import valid_guid


def checkpoints(host, guest):
    return (campaign_save_hashes(host.campaign),
            saved_hashes(host.profile / "Saved" / "SaveGames"),
            saved_hashes(guest.profile / "Saved" / "SaveGames"))


async def inventory(run):
    outcome = await submit(run, "native-inventory-list")
    assert outcome["ok"], outcome
    return outcome["native_inventory"]


async def seed(host, guest, pawn, kind, quantity):
    snapshot = await host.bridge.command("fixture-stock-take-ammo-seed", pawn, kind, str(quantity))
    guid = snapshot["ack"]["message"]
    assert valid_guid(guid), snapshot["ack"]
    async with asyncio.timeout(15):
        while True:
            try:
                snapshot = await guest.bridge.command("fixture-stock-take-ammo-backpack", guid, timeout=2)
            except TimeoutError:
                pass
            else:
                if snapshot["ack"]["message"] != "waiting":
                    return guid
            await asyncio.sleep(.15)


async def event_after(run, frame, started, accepted, refused, key, guid, identity_field):
    async with asyncio.timeout(15):
        while True:
            for outcome in await resident_events(run, frame):
                if outcome["time_unix"] >= started:
                    if outcome["event"] in refused:
                        raise AssertionError(outcome)
                    if outcome["event"] == accepted and outcome.get(key, {}).get(identity_field) == guid:
                        return outcome
            await asyncio.sleep(.1)


async def verify_stock_shop_unload(host, guest, pawn):
    host_run, guest_run = host.campaign / "run", guest.client / "run"
    area = native_finite_shop.OBSERVATORY
    actor = native_finite_shop.MERCHANTS[area]
    frame = await wait_resident_status(guest_run, lambda row: row.get("state") == "connected")
    local_pawn = frame["game"]["pawns"]["local"]["name"]

    def shop_screen(row):
        return row.get("game", {}).get("native_shop_view", {})

    host_before = await inventory(host_run)
    before_checkpoints = checkpoints(host, guest)
    rifle_guid = await seed(host, guest, pawn, "obrez", 4)

    approached = await host.bridge.command("native-finite-shop-approach", pawn, timeout=5)
    assert approached["ack"]["message"] == "exact stock merchant approach verified", approached["ack"]
    position, = [row["location"] for row in approached["pawns"].values() if row.get("name") == pawn]

    def arrived(row):
        player = row.get("game", {}).get("pawns", {}).get("local", {})
        return player.get("name") == local_pawn and player.get("location") and math.dist(player["location"], position) < 50

    await wait_resident_status(guest_run, arrived)
    opened = await submit(guest_run, "native-shop-view-fixture", target="open")
    assert opened["ok"], opened

    def shop_ready(row):
        panel = shop_screen(row)
        return (panel.get("state"), panel.get("stock"), panel.get("map"), panel.get("pawn"), panel.get("actor")) == (
            "ready", True, area, local_pawn, actor)

    ready = await wait_resident_status(guest_run, shop_ready)
    shop_before = shop_screen(ready)
    render_event = ready["game"]["native_shop_view_request"]["render_event"]
    started = time.time()
    requested = await submit(guest_run, "native-shop-view-fixture", target=f"stock-unload:{rifle_guid}")
    assert requested["ok"], requested
    key = native_inventory.TAKE_AMMO_KEY
    outcome = await event_after(guest_run, frame, started, "native_shop_view_unloaded",
                                {"native_shop_view_unload_refused", "native_shop_view_rejected"}, key, rifle_guid, "source_guid")
    unload = outcome[key]
    assert (unload["state"], unload["quantity_before"], unload["split"], unload["remaining"], unload["class_path"]) == (
        "unloaded", 4, 4, 0, THIRTY_06_FMJ.item_path), unload
    after = await wait_resident_status(guest_run, shop_ready)
    assert after["game"]["native_shop_view_request"]["render_event"] == render_event, after["game"]["native_shop_view_request"]
    assert all(shop_screen(after)[key] == shop_before[key] for key in ("sequence", "wallet", "total", "visible"))
    rows = {row["guid"]: row for row in (await inventory(guest_run))["items"]}
    assert rows[rifle_guid]["source"] == "backpack" and rows[unload["new_guid"]]["quantity"] == 4, rows
    assert (await submit(guest_run, "native-guest-weapon-inspect", target=rifle_guid))["native_guest_weapon"]["stored_ammo"] == 0
    assert (await submit(guest_run, "native-shop-view-fixture", target="back"))["ok"]
    await wait_resident_status(guest_run, lambda row: shop_screen(row).get("state") in (None, "closed"))
    assert await inventory(host_run) == host_before
    assert checkpoints(host, guest) == before_checkpoints
    return {"stock_shop_unload": unload, "verified_unchanged_vendor_catalog": True,
            "verified_unchanged_saves": True}


async def verify_stock_ammo_kit(host, guest, pawn):
    host_run, guest_run = host.campaign / "run", guest.client / "run"
    frame = await wait_resident_status(guest_run, lambda row: row.get("state") == "connected")
    host_before = await inventory(host_run)
    before_checkpoints = checkpoints(host, guest)

    def backpack_screen(row):
        return row.get("game", {}).get("native_inventory_view", {}).get("state")

    starting = await inventory(guest_run)
    assert all(row["class_path"] != NINE_MM_AP.item_path for row in starting["items"]), starting
    reserve = next((row for row in starting["items"] if row["source"] == "backpack"
                    and row["class_path"] == NINE_MM_BALL.item_path), None)
    ball_guid, ball_before = (reserve["guid"], reserve["quantity"]) if reserve else (await seed(host, guest, pawn, "ammo-9mm-ball", 10), 10)
    kit_guid = await seed(host, guest, pawn, "ammo-kit-9mm", 1)
    assert (await submit(guest_run, "native-inventory-view-fixture"))["ok"]
    await wait_resident_status(guest_run, lambda row: backpack_screen(row) == "stock")
    started = time.time()
    requested = await submit(guest_run, "native-inventory-stock-use-click-fixture", target=kit_guid)
    assert requested["ok"], requested
    assert (requested["stock_action"]["entry"], requested["stock_action"]["guid"]) == ("use-stock-container", kit_guid), requested
    action = native_guest_consumable.STOCK_CONTAINER
    key = native_guest_consumable.RESULT[action]
    outcome = await event_after(guest_run, frame, started, "native_stock_inventory_action", {"native_stock_inventory_rejected"}, key, kit_guid, "guid")
    kit = outcome[key]
    assert (kit["state"], kit["pawn"], kit["quantity_before"], kit["quantity_after"]) == ("used", pawn, 1, 0), kit
    assert len(kit["rewards"]) == 2, kit
    rewards = {item["guid"]: item for item in kit["rewards"]}
    assert rewards.pop(ball_guid) == {"guid": ball_guid, "quantity_before": ball_before, "quantity_after": ball_before + 54}, kit
    ap_guid, = rewards
    assert rewards[ap_guid] == {"guid": ap_guid, "quantity_before": 0, "quantity_after": 48}, kit
    rows = {row["guid"]: row for row in (await inventory(guest_run))["items"]}
    assert kit_guid not in rows, rows
    assert (rows[ball_guid]["class_path"], rows[ball_guid]["quantity"]) == (NINE_MM_BALL.item_path, ball_before + 54), rows
    assert (rows[ap_guid]["class_path"], rows[ap_guid]["quantity"]) == (NINE_MM_AP.item_path, 48), rows
    replay = await submit(guest_run, action, target=kit_guid, operation_id=outcome["operation_id"])
    assert replay["ok"] and replay[key] == kit, replay
    assert (await submit(guest_run, "native-inventory-view-fixture"))["ok"]
    await wait_resident_status(guest_run, lambda row: backpack_screen(row) == "closed")
    assert await inventory(host_run) == host_before
    assert checkpoints(host, guest) == before_checkpoints
    return {"stock_container": kit, "verified_unchanged_saves": True}

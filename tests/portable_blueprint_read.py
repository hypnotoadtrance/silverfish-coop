"""Verify stock Blueprint Read on a paired private portable session."""

import asyncio
import re
import time

from live_multi_smoke import campaign_save_hashes, saved_hashes
from portable_guest_world_start import resident_events, wait_resident_status
from tools.silverfish.control import current_status, submit


async def verify_stock_blueprint_read(host, guest, pawn, probe):
    host_run, guest_run = host.campaign / "run", guest.client / "run"

    async def command(seat, action):
        return await probe(seat.bridge, "portable-blueprint-read", action)

    def inventory_state(frame):
        return frame.get("game", {}).get("native_inventory_view", {}).get("state")

    def checkpoints():
        return (campaign_save_hashes(host.campaign),
                saved_hashes(host.profile / "Saved" / "SaveGames"),
                saved_hashes(guest.profile / "Saved" / "SaveGames"))

    ids = (await command(host, f"host-seed\t{pawn}")).split(",")
    assert len(set(ids)) == len(ids) == 2 and all(re.fullmatch(r"[0-9A-F]{32}", guid) for guid in ids), ids
    authority = await command(host, "host-state")
    counts = authority.split(",")[:2]

    async with asyncio.timeout(25):
        for guid, count in zip(ids, counts, strict=True):
            while await command(guest, f"guest-item\t{guid}") != count:
                await asyncio.sleep(.15)

    opened = await submit(guest_run, "native-inventory-view-fixture")
    assert opened["ok"], opened
    await wait_resident_status(guest_run, lambda frame: inventory_state(frame) == "stock")
    save_hashes = checkpoints()
    started = time.time()
    result = {}
    for label, action, guid, count in zip(("context", "drag"), ("guest-read", "guest-drag"), ids, counts, strict=True):
        opened = await command(guest, f"{action}\t{guid}")
        retained, row_count, recipe, ingredients, products = opened.split(",")
        assert retained == guid and row_count == count and int(recipe) >= 0, opened
        assert int(ingredients) > 0 and int(products) > 0, opened
        assert await command(guest, f"guest-close\t{guid}") == "backpack"
        assert await command(guest, f"guest-item\t{guid}") == count
        assert await command(host, "host-state") == authority
        result[label] = {"guid": guid, "raw_count": int(count), "recipe_index": int(recipe),
                         "ingredients": int(ingredients), "products": int(products)}

    assert (await submit(guest_run, "native-inventory-view-fixture"))["ok"]
    await wait_resident_status(guest_run, lambda frame: inventory_state(frame) == "closed")
    host_status, guest_status = await asyncio.gather(
        current_status(host_run), current_status(guest_run))
    for run, frame in ((host_run, host_status), (guest_run, guest_status)):
        actions = [event for event in await resident_events(run, frame)
                   if event["time_unix"] >= started
                   and event["event"] in {"native_stock_inventory_action", "native_stock_inventory_rejected"}]
        assert not actions, actions
    assert checkpoints() == save_hashes
    return {"stock_blueprint_read": {**result, "host_inventory_and_journal_unchanged": True,
                                     "save_hashes_unchanged": True}}

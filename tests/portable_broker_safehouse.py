"""Turn in the stock Safe-House contract through the Broker's dialogue menu."""

import asyncio
import math
import time

from live_multi_smoke import campaign_save_hashes
from portable_guest_world_start import resident_events, wait_resident_status
from tools.silverfish import native_board_contract
from tools.silverfish.authored_routes import AUTHORED_ROUTES
from tools.silverfish.control import submit
from tools.silverfish.travel import BLACK_MARKET, CROSSROADS, LAKE, OBSERVATORY


QUEST = "SH_Lake"
BOARD = f"BountyBoard_BP_C {BLACK_MARKET}.Shop_BlackMarket_01:PersistentLevel.BountyBoard_BP_C_0"
PROBE = "broker-safehouse"


async def verify_stock_broker_safehouse(host, guest, _pawn, probe):
    host_run, guest_run = host.campaign / "run", guest.client / "run"

    async def command(seat, request):
        return await probe(seat.bridge, PROBE, request)

    async def authority(area):
        return await wait_resident_status(host_run, lambda frame: frame.get("state") == "hosting"
            and frame.get("game", {}).get("map") == area and not frame.get("awaiting_zone_guest")
            and frame["game"].get("native_zone", {}).get("state") == "ready"
            and frame["game"].get("native_guest_save", {}).get("state") == "bound", timeout=65)

    async def visitor(authoritative):
        return await wait_resident_status(guest_run, lambda frame: frame.get("state") == "connected"
            and frame.get("game", {}).get("map") == authoritative["game"]["map"]
            and frame.get("zone_epoch") == authoritative["zone_epoch"], timeout=35)

    path = (OBSERVATORY, CROSSROADS, LAKE, BLACK_MARKET)
    start = await wait_resident_status(host_run, lambda frame: frame.get("game", {}).get("map") in path)
    remaining = path[path.index(start["game"]["map"]):]
    visits = []
    for source, destination in zip(remaining, remaining[1:]):
        before = await authority(source)
        await visitor(before)
        pawn = before["game"]["native_guest_save"]["pawn"]
        route, = (row for row in AUTHORED_ROUTES if (row.source, row.destination) == (source, destination))
        if route.kind == "door":
            for actor in (pawn, "local"):
                await host.bridge.command("native-door-position", actor, "near", route.entrance)
            await host.bridge.command("native-door-probe", "local", route.entrance)
        else:
            for actor, placement in ((pawn, "near"), ("local", "near"), ("local", "inside")):
                await host.bridge.command("native-exit-position", actor, placement, route.entrance, route.actor)
        arrived = await authority(destination)
        await visitor(arrived)
        assert arrived["zone_epoch"] != before["zone_epoch"]
        visits.append(arrived["zone_epoch"])

    arrived = await authority(BLACK_MARKET)
    enrolled = await visitor(arrived)
    character = enrolled["character_id"]
    assert await asyncio.gather(*(command(seat, "journal") for seat in (host, guest))) == ["-", "-"]
    checkpoint = campaign_save_hashes(host.campaign)
    wallet = (await wait_resident_status(host_run, lambda frame:
        type(frame.get("game", {}).get("native_wallet")) is int))["game"]["native_wallet"]
    assert await command(host, "stage") == "2"
    point = tuple(map(float, (await command(host, "position")).split(",")))
    await wait_resident_status(guest_run, lambda frame: frame.get("zone_epoch") == arrived["zone_epoch"]
        and (location := frame.get("game", {}).get("pawns", {}).get("local", {}).get("location"))
        and math.dist(point, location) < 45, timeout=12)

    async def open_board():
        opened = time.time()
        widget = await command(guest, "talk")
        try:
            await wait_resident_status(guest_run, lambda frame:
                (menu := frame.get("game", {}).get("native_wire_board_stock", {})).get("board") == BOARD
                and menu.get("state") == "visible", timeout=12)
        except TimeoutError as error:
            observed = [row for row in await resident_events(guest_run, enrolled) if row["time_unix"] >= opened
                        and row["event"].startswith("native_wire_board_stock_")]
            raise AssertionError(f"The Broker's actual stock board did not project: {observed}") from error
        return widget

    try:
        widget = await open_board()
        assert await command(guest, "ready") == widget
        started = time.time()
        assert await command(guest, "turnin") == "clicked"

        def quest(frame):
            return frame.get("gameplay", {}).get("native_quests", {}).get(QUEST, {})

        results = await asyncio.gather(*(wait_resident_status(run, lambda frame:
            quest(frame).get("step") == -10 and frame.get("game", {}).get("native_wallet") == wallet + 650, timeout=12)
            for run in (host_run, guest_run)))
        receipt, observed = map(quest, results)
        assert receipt == observed and receipt["actor"] == character and set(receipt["recipients"]) == {"host", character}
        assert (receipt["cash"], receipt["xp"], receipt["wallet"]) == (650, 1, wallet + 650), receipt
        async with asyncio.timeout(8):
            while await asyncio.gather(*(command(seat, "journal") for seat in (host, guest))) != ["-10", "-10"]:
                await asyncio.sleep(.1)
        replay = await submit(guest_run, "native-quest-turnin",
                              target=native_board_contract.menu_target(arrived["zone_epoch"], BOARD, QUEST))
        assert replay["ok"] and replay["effect"] == "native_quest_already_settled" and replay["wallet"] == wallet + 650, replay
        applied = [event for event in await resident_events(host_run, results[0]) if event["time_unix"] >= started
                   and event["event"] == "native_board_contract_applied" and event.get("quest_id") == QUEST]
        assert len(applied) == 1 and applied[0]["board"] == BOARD, applied
    finally:
        assert await command(guest, "close") == "closed"
    assert campaign_save_hashes(host.campaign) == checkpoint, "The Broker turn-in wrote a gameplay checkpoint"
    return {"stock_broker_safehouse": {"board": BOARD, "quest": QUEST, "outside_physical_board_reach": True,
        "broker_stock_dialogue": True, "host_and_guest_journals": [-10, -10], "wallet_before": wallet,
        "paid_once": receipt, "visit_epochs": visits, "campaign_unchanged": True}}

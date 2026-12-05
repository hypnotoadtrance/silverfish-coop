"""Recover a stock menu request while the same guest remains in the same world."""

import asyncio

from .link import LinkError


async def wait_for_visit(client, visit, save, *, screen=None):
    session, epoch, area, pawn = visit
    async with asyncio.timeout(8):
        while client.last_game.get("save_scope") == save and (screen is None or screen()):
            authenticated = client.stock_interaction_scope()
            if authenticated == visit:
                return
            if authenticated is not None or not save or client.last_game.get("map") != area:
                break
            bound = client.native_bound_visit_scope()
            if bound is None or bound[1:] != (session, epoch, pawn):
                break
            await asyncio.sleep(.15)
    raise RuntimeError("The guest action belongs to another visit")


async def request(client, visit, save, send, *, screen=None):
    """Retry a read or an idempotent mutation using the original request closure."""
    await wait_for_visit(client, visit, save, screen=screen)
    try:
        result = await send()
    except LinkError:
        await wait_for_visit(client, visit, save, screen=screen)
        result = await send()
    await wait_for_visit(client, visit, save, screen=screen)
    return result

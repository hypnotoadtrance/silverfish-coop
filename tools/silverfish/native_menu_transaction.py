"""Recover a stock menu request while the same guest remains in the same world."""

import asyncio

from .link import LinkError


_BUSY_DELAYS = (.05, .1, .2)


async def wait_for_visit(client, visit, save, *, screen=None, timeout=8):
    session, epoch, area, pawn = visit
    async with asyncio.timeout(timeout):
        while (not getattr(client, "stopping", False) and client.last_game.get("save_scope") == save
               and (screen is None or screen())):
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


async def request(client, visit, save, send, *, screen=None, pending=None, keep_pending=False):
    """Retry a read or an idempotent mutation using the original request closure."""
    deadline = None if keep_pending else 8

    async def wait_current():
        await wait_for_visit(client, visit, save, screen=screen, timeout=deadline)

    async def send_current():
        while True:
            await wait_current()
            try:
                return await send()
            except LinkError:
                if not keep_pending:
                    await wait_current()
                    return await send()
                await asyncio.sleep(.25)

    try:
        result = await send_current()
    except ValueError as error:
        refusal = error
        queue_delays = iter(_BUSY_DELAYS)
        async with asyncio.timeout(deadline):
            while True:
                reason = str(refusal)
                if reason == "native_actions_busy":
                    # Admission was refused. Give the host a gameplay pass to drain its queue.
                    delay = next(queue_delays, .25 if keep_pending else None)
                elif reason == pending:
                    delay = .25
                else:
                    delay = None
                if delay is None:
                    await wait_current()
                    raise refusal
                await asyncio.sleep(delay)
                try:
                    result = await send_current()
                except ValueError as retry:
                    refusal = retry
                else:
                    break
    await wait_current()
    return result

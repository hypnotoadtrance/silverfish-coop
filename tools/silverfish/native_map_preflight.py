"""Check that a proposed campaign map is installed before leaving the source."""
from __future__ import annotations

import asyncio
import re
import uuid


CHALLENGE = "map_package_challenge"
VOTE = "map_package_vote"
STOCK_REPLY = "native-map-package-reply"
_PACKAGE = re.compile(r"/(?:[A-Za-z0-9_]+/)+[A-Za-z0-9_]+")
_TITLE = "/Game/Classes/Maps/MainMenu_P"
_VOTE_WINDOW = 4.0


def valid_campaign_package(package: object) -> bool:
    return (isinstance(package, str) and len(package) <= 180 and package != _TITLE
            and _PACKAGE.fullmatch(package) is not None and len(package) + 1 + len(package.rsplit("/", 1)[-1]) <= 180)


def parse_stock_reply(raw: str, request: tuple[str, ...]) -> dict:
    fields = raw[:-1].split("\t") if raw.endswith("\n") and len(raw) <= 300 else []
    if (len(request) != 4 or len(fields) != 5 or fields[:4] != [STOCK_REPLY, "1", request[0], request[2]]
            or request[3] != "register" or fields[4] not in ("world", "missing", "unavailable")):
        raise RuntimeError("The game did not verify the requested stock map package")
    return {"ack": {"id": request[0], "message": f"map-package:{fields[4]}"}}


async def _probe(bridge, package: str, *, skip_if_busy: bool = False) -> bool | None:
    if not valid_campaign_package(package):
        return False
    try:
        options = {"skip_if_busy": True} if skip_if_busy else {}
        frame = await bridge.command("native-map-package", package, "register", timeout=3, **options)
    except (OSError, RuntimeError, ValueError):
        return None
    verdict = frame.get("ack", {}).get("message")
    if verdict in ("map-package:world", "map-package:missing"):
        return verdict == "map-package:world"
    return None


async def register(bridge, package: str) -> bool:
    """Resolve the canonical World asset locally before enabling the stock route."""
    return await _probe(bridge, package) is True


async def wait_for_package(bridge, package: str, *, source_current=None, service_source=None) -> bool | None:
    """Retry inconclusive package probes while the current level remains playable."""
    loop = asyncio.get_running_loop()
    deadline = loop.time() + _VOTE_WINDOW
    while loop.time() < deadline and (source_current is None or source_current()):
        try:
            async with asyncio.timeout_at(deadline):
                verdict = await _probe(bridge, package, skip_if_busy=True)
        except TimeoutError:
            return None
        if verdict is not None:
            return verdict
        if source_current is not None and not source_current():
            return None
        # Let any source interaction finish without cancelling its receipt.
        if service_source is not None:
            await service_source()
        remaining = deadline - loop.time()
        if remaining > 0:
            await asyncio.sleep(min(.1, remaining))
    return None


def challenge(value: object) -> tuple[str, str] | None:
    if isinstance(value, list) and len(value) == 2:
        nonce, package = value
        if isinstance(nonce, str) and re.fullmatch(r"[0-9a-f]{32}", nonce) and valid_campaign_package(package):
            return nonce, package
    return None


class Preflight:
    def __init__(self, package: str, epoch: str, characters: set[str]):
        self.package = package
        self.epoch = epoch
        self.pending = set(characters)
        self.missing: set[str] = set()
        self.nonce = uuid.uuid4().hex
        self.done = asyncio.Event()

    def offer(self, character: str) -> list[str] | None:
        if character in self.pending:
            return [self.nonce, self.package]
        return None

    def receive(self, character: str, epoch: object, value: object) -> None:
        if (epoch != self.epoch or character not in self.pending or not isinstance(value, list)
                or len(value) != 2 or value[0] != self.nonce or type(value[1]) is not bool):
            return
        self.pending.remove(character)
        if not value[1]:
            self.missing.add(character)
        if self.missing or not self.pending:
            self.done.set()

    async def wait(self, source_current, service_source) -> bool:
        deadline = asyncio.get_running_loop().time() + _VOTE_WINDOW
        while self.pending and not self.done.is_set():
            if not source_current():
                return False
            # Finish any stock report already sent to the game before checking
            # the deadline. Cancelling a mutation here can lose its receipt.
            await service_source()
            remaining = deadline - asyncio.get_running_loop().time()
            if remaining <= 0:
                return False
            try:
                await asyncio.wait_for(self.done.wait(), timeout=min(.05, remaining))
            except TimeoutError:
                continue
        return not self.pending and not self.missing

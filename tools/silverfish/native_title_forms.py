"""Native title forms and their bounded process-local transport."""

import asyncio
import ctypes
from dataclasses import dataclass, field
import re

from . import native_title_entry
from .local_bridge import _loaded_bridge_library
from .steam_transport import SteamBuildMismatch
from .title_form_model import Choice, Page, Selection
from .title_handoff import _isolated_stock_title


_ACTION_LIMIT = 132 * 1024
_PAGE_LIMIT = 140 * 1024
_KEY = re.compile(r"[A-Za-z0-9_-]{1,48}")
_CHOICES = {"host": 1, "join": 2}


@dataclass(frozen=True, slots=True)
class Action:
    serial: int
    page: str
    key: str
    values: dict[str, str] = field(repr=False)


def _line(value, limit):
    if not isinstance(value, str) or len(value.encode("utf-8")) > limit or any(
            ord(char) < 32 or ord(char) == 127 for char in value):
        raise ValueError("A title form field exceeded its display bounds")
    return value


def _encode(page):
    if not 1 <= len(page.choices) <= 12 or len(page.fields) > 4:
        raise ValueError("A title form exceeded its control bounds")
    keys = [control.key for control in (*page.choices, *page.fields)]
    if (not _KEY.fullmatch(page.name) or any(not _KEY.fullmatch(key) for key in keys)
            or len(set(keys)) != len(keys) or page.focus and page.focus not in keys):
        raise ValueError("A title form contains invalid control keys")
    rows = [("page", page.name, _line(page.heading, 160), _line(page.note, 300), page.focus)]
    rows.extend(("choice", item.key, _line(item.label, 120)) for item in page.choices)
    rows.extend(("field", item.key, _line(item.label, 120),
                 "" if item.password else _line(item.value, 32 * 1024),
                 str(int(item.password))) for item in page.fields)
    result = ("\n".join("\t".join(row) for row in rows) + "\n").encode("utf-8")
    if len(result) > _PAGE_LIMIT:
        raise ValueError("A title form exceeded its content bounds")
    return result


def _decode_action(data, serial):
    rows = data.decode("utf-8").split("\n")
    if not rows or rows[-1] != "" or len(rows) > 6 or serial <= 0:
        raise ValueError("The native title action report was incomplete")
    header = rows[0].split("\t")
    if len(header) != 3 or header[0] != "1" or any(not _KEY.fullmatch(token) for token in header[1:]):
        raise ValueError("The native title action report did not match")
    values = {}
    for row in rows[1:-1]:
        key, tab, value = row.partition("\t")
        if not tab or not _KEY.fullmatch(key) or key in values:
            raise ValueError("The native title action contained an invalid input")
        values[key] = _line(value, 32 * 1024)
    return Action(serial, *header[1:], values)


class NativeTitleFormWire:
    def __init__(self, library):
        self._lease = library.SilverfishTitleFormLeaseV1
        self._lease.argtypes, self._lease.restype = [], ctypes.c_uint64
        self._offer = library.SilverfishTitleFormOfferV1
        self._offer.argtypes, self._offer.restype = [ctypes.c_uint64, ctypes.c_uint], ctypes.c_int
        self._action = library.SilverfishTitleFormActionV1
        self._action.argtypes = [ctypes.c_uint64, ctypes.c_void_p, ctypes.c_uint32, ctypes.POINTER(ctypes.c_uint64)]
        self._action.restype = ctypes.c_uint32
        self._reply = library.SilverfishTitleFormReplyV1
        self._reply.argtypes = [ctypes.c_uint64, ctypes.c_uint64, ctypes.c_char_p, ctypes.c_uint32]
        self._reply.restype = ctypes.c_int
        self._buffer = ctypes.create_string_buffer(_ACTION_LIMIT)

    @classmethod
    def connect(cls, image):
        try:
            library = _loaded_bridge_library(image)
            return cls(library) if library is not None else None
        except (AttributeError, OSError):
            return None

    @property
    def lease(self):
        return self._lease()

    def offer(self, lease, actions):
        return bool(self._offer(lease, actions))

    def action(self, lease):
        serial = ctypes.c_uint64()
        size = self._action(lease, self._buffer, _ACTION_LIMIT, ctypes.byref(serial))
        if not size:
            return None
        if size > _ACTION_LIMIT:
            raise ValueError("The native title action exceeded its content bounds")
        try:
            return _decode_action(self._buffer[:size], serial.value)
        finally:
            ctypes.memset(self._buffer, 0, size)

    def reply(self, lease, serial, result):
        body = _encode(result) if isinstance(result, Page) else {"back": b"back\n", "launch": b"launch\n"}[result]
        return bool(self._reply(lease, serial, body, len(body)))


class NativeTitleForms:
    """Render forms without taking the resident gameplay command attachment."""

    def __init__(self, wire, read_title, saved, *, host=None, settings=None, steam=None, port=7777):
        from .title_join_forms import JoinForms

        self._wire = wire
        self._read_title = read_title
        self._saved = saved
        self._host = host
        self._settings = settings
        self._steam = steam
        self._generation = None
        self._lease = 0
        self._side = None
        self._page = None
        self._actions = ()
        self._task = None
        self._join = JoinForms(settings, lambda: self._generation,
                               default_port=port, steam=steam) if settings is not None else None

    def snapshot(self):
        lease = self._wire.lease
        if not lease:
            return None
        raw = self._read_title()
        if not raw or self._wire.lease != lease:
            return None
        frame = native_title_entry.parse_native_startup(*raw)
        menu = frame.get(native_title_entry.MENU_KEY)
        if menu is not None and menu["page"] not in ("unavailable", "scripted") and _isolated_stock_title(frame, self._saved):
            return {**frame, "save_scope": None}

    async def offer(self, generation, actions, snapshot):
        lease = self._wire.lease
        if self._lease and (lease != self._lease or generation != self._generation):
            await self.close()
        if not generation or not lease:
            return False
        if snapshot is None:
            return self._lease == lease and self._generation == generation
        self._generation, self._lease, self._actions = generation, lease, tuple(actions)
        bits = sum(_CHOICES[action] for action in actions)
        if self._steam is not None and "join" in actions:
            bits |= 4
        return self._wire.offer(lease, bits)

    def contains_campaign(self, name):
        return self._host is not None and self._host.contains(name)

    async def _back(self):
        self._side = self._page = None
        if self._host is not None:
            await self._host.close()
        if self._join is not None:
            await self._join.close(discard_selection=True)
            self._settings.disarm_native()

    async def close(self):
        previous, self._lease = self._lease, 0
        self._generation = None
        self._actions = ()
        if previous:
            self._wire.offer(previous, 0)
        task, self._task = self._task, None
        if task is not None:
            task.cancel()
            await asyncio.gather(task, return_exceptions=True)
        await self._back()

    async def _present(self, serial, page):
        if self._wire.reply(self._lease, serial, page):
            self._page = page
        else:
            await self._back()

    async def service(self, handoff):
        if self._task is not None:
            if not self._task.done():
                return
            task, self._task = self._task, None
            await task
        event = self._wire.action(self._lease)
        if event is not None:
            self._task = asyncio.create_task(self._handle(event, handoff))
        elif self._steam is not None and self._join is not None and "join" in self._actions and self._steam.poll_invite():
            self._task = asyncio.create_task(self._invite())

    async def _invite(self):
        await self._back()
        self._side = "join"
        try:
            result = await self._join.open("steam-invite")
        except SteamBuildMismatch:
            result = Page("steam-invite-error", "Join through Steam", (Choice("back", "Back"),),
                          note="This lobby is running a different co-op build.")
        except (OSError, RuntimeError, ValueError):
            result = Page("steam-invite-error", "Join through Steam", (Choice("back", "Back"),),
                          note="The Steam invitation could not be opened.")
        await self._present(0, result)

    async def _handle(self, event, handoff):
        try:
            if (not self._page and event.page == "multiplayer" and not event.values and
                    (event.key in self._actions or event.key == "steam-public" and "join" in self._actions
                     and self._steam is not None)):
                if event.key == "host" and self._host is not None:
                    self._side = "host"
                    result = await self._host.open()
                elif self._join is not None:
                    self._side = "join"
                    result = await self._join.open(event.key)
                else:
                    result = None
            elif event.page in {"steam-invite-error", "unavailable"} and event.key == "back":
                result = None
            elif (self._page and event.page == self._page.name
                  and event.key in {item.key for item in self._page.choices}
                  and set(event.values) == {item.key for item in self._page.fields}):
                handler = self._host if self._side == "host" else self._join
                result = await handler.handle(event.key, event.values)
            else:
                result = None

            if isinstance(result, Selection):
                latest = self.snapshot()
                if not handoff.queue_form(latest, result):
                    if self._wire.reply(self._lease, event.serial, "launch"):
                        return
                    handoff.discard_form()
                result = Page("unavailable", "Multiplayer", (Choice("back", "Back"),),
                              note="The title selection is no longer available.")
            if isinstance(result, Page):
                await self._present(event.serial, result)
            else:
                self._wire.reply(self._lease, event.serial, "back")
                await self._back()
        except (OSError, TypeError, ValueError, RuntimeError):
            self._wire.reply(self._lease, event.serial, "back")
            await self._back()

"""Native title forms and their bounded process-local transport."""

import asyncio
import ctypes
import logging
from dataclasses import dataclass, field
from pathlib import Path
import re
import time
import uuid

from . import native_host_save, native_title_entry
from .join_admission import REFUSAL_MESSAGES
from .local_bridge import _loaded_bridge_library
from .steam_transport import SteamBuildMismatch
from .title_form_model import Choice, GuestCharacter, GuestCreation, Page, Selection
from .title_handoff import _isolated_stock_title


_ACTION_LIMIT = 132 * 1024
_PAGE_LIMIT = 140 * 1024
_CREATOR_LIMIT = 8192
_KEY = re.compile(r"[A-Za-z0-9_-]{1,48}")
_TOKEN = re.compile(r"[0-9a-f]{32}")
_AVATAR_PREFIX = "89504e470d0a1a0a0000000d494844520000002000000020"
_AVATAR_HEX = re.compile(r"[0-9a-f]+")
_CHOICES = {"host": 1, "join": 2}
_MULTIPLAYER = (
    Choice("host", "Host Game"),
    Choice("join", "Join by Direct IP"),
    Choice("steam-public", "Public Steam Lobbies"),
    Choice("release-update", "Update Available"),
)
_NOTICE_TEXT = {
    "recover-host": "Session ended unexpectedly. Load your campaign to resume from the last save.",
    "retry-recover-host": "Could not resume the campaign. Try Resume Last Save again.",
    "recover-join": "The session ended unexpectedly. Rejoin after the host resumes the campaign.",
    "reconnect-join": "Could not reconnect to the host. Rejoin when the session is available.",
    "retry-guest-join": "Your game returned to the main menu during reconnect. Rejoin from Multiplayer.",
    "retry-initial-join": "Your game returned to the main menu before joining. Try joining again.",
    "steam-closed-join": "The Steam lobby closed before the game could start. Rejoin when the host is ready.",
    "start-host": "Could not start the campaign. Review the Host settings and try again.",
    "start-join": "Could not join the campaign. Check the connection and try again.",
    **{f"refusal-{reason}-join": message for reason, message in REFUSAL_MESSAGES.items()},
}
_NOTICE_PAGE = "multiplayer-recovery"
_LOADING_PAGE = "multiplayer-loading"
_UPDATE_PAGE = "release-update"
_LOADING_NOTES = {
    ("multiplayer", "steam-public"): "Finding public Steam lobbies...",
    (_NOTICE_PAGE, "steam-public"): "Finding public Steam lobbies...",
    ("join-steam-public", "refresh"): "Finding public Steam lobbies...",
    ("join-address", "connect"): "Connecting to the host...",
    ("join-password", "connect"): "Connecting to the host...",
    ("join-trust", "trust"): "Connecting to the host...",
    ("join-steam-retry", "connect"): "Connecting to the host...",
    ("join-steam-invite-retry", "retry-invite"): "Opening the Steam invitation...",
    ("join-catalogue", "retry-create"): "Checking your character with the host...",
    ("host-menu", "browse"): "Loading co-op saves...",
    ("host-menu", "manage"): "Loading co-op saves...",
    ("host-browse", "retry"): "Loading co-op saves...",
    ("host-manage", "retry"): "Loading co-op saves...",
    ("host-save", "characters"): "Loading guest characters...",
}
_CREATOR_STAGES = {"opening", "creating", "returning", "captured", "cancelled", "failed"}
_CREATOR_COMPLETE = {"captured", "cancelled", "failed"}
_CREATOR_STATUS_WAIT = 20.0
_LOG = logging.getLogger(__name__)


@dataclass(frozen=True, slots=True)
class Action:
    serial: int
    page: str
    key: str
    values: dict[str, str] = field(repr=False)


@dataclass(frozen=True, slots=True)
class GuestCreatorStatus:
    attempt: str
    stage: str
    diagnostic: str
    fixture_result: str
    revision: int
    character: GuestCharacter | None = field(default=None, repr=False)


@dataclass(slots=True)
class _CreatorVisit:
    attempt: str
    directory: Path
    missing_since: float | None = None
    page: Page | None = None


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
    rows.extend(("detail", item.key, _line(item.detail, 100)) for item in page.choices if item.detail)
    rows.extend(("avatar", item.key, image) for item in page.choices
                if isinstance(image := item.avatar, str) and len(_AVATAR_PREFIX) < len(image) <= 8500
                and len(image) % 2 == 0 and image.startswith(_AVATAR_PREFIX) and _AVATAR_HEX.fullmatch(image))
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


def _decode_creator(data, attempt, revision):
    rows = data.decode("utf-8").split("\n")
    if not 2 <= len(rows) <= 3 or rows[-1] or not revision:
        raise ValueError("The native guest creator report was incomplete")
    fields = rows[0].split("\t")
    if len(fields) != 5 or fields[:2] != ["1", attempt] or fields[2] not in _CREATOR_STAGES:
        raise ValueError("The native guest creator report did not match")
    _, _, stage, diagnostic, fixture = fields
    character = None
    if stage == "captured":
        captured = rows[1].split("\t")
        if len(captured) != 4 or captured[0] != "character" or any(not value for value in captured[1:]):
            raise ValueError("The native guest creator capture was incomplete")
        character = GuestCharacter(_line(captured[1], 256), _line(captured[2], 1280), _line(captured[3], 1000))
    elif len(rows) != 2:
        raise ValueError("The native guest creator emitted an unexpected capture")
    return GuestCreatorStatus(attempt, stage, _line(diagnostic, 300), _line(fixture, 160), revision, character)


def _creator_directory(saved):
    from .embedded_engine import assert_private_saved_tree

    profile = saved.parent
    assert_private_saved_tree(profile)
    scope = native_host_save.SaveScope(profile, uuid.uuid4().hex)
    directory = native_host_save.directory(scope)
    directory.mkdir(parents=True, exist_ok=False)
    return directory


def _remove_empty_scope(directory):
    try:
        directory.rmdir()
    except OSError:
        # An interrupted stock editor can leave its own scoped working data.
        # Never remove anything within the scope without the native save lease.
        pass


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
        self._creator_status = library.SilverfishTitleGuestCreatorStatusV1
        self._creator_status.argtypes = [ctypes.c_char_p, ctypes.c_uint32, ctypes.c_void_p, ctypes.c_uint32,
                                        ctypes.POINTER(ctypes.c_uint64)]
        self._creator_status.restype = ctypes.c_uint32
        self._creator_fixture = library.SilverfishTitleGuestCreatorFixtureV1
        self._creator_fixture.argtypes = [ctypes.c_char_p, ctypes.c_uint32, ctypes.c_char_p, ctypes.c_uint32,
                                          ctypes.c_char_p, ctypes.c_uint32]
        self._creator_fixture.restype = ctypes.c_int
        self._creator_buffer = ctypes.create_string_buffer(_CREATOR_LIMIT)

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

    def begin_creator(self, lease, serial, scope, attempt):
        if not _TOKEN.fullmatch(scope) or not _TOKEN.fullmatch(attempt):
            raise ValueError("The native guest creator scope did not match")
        body = f"guest\t{scope}\t{attempt}\n".encode("ascii")
        return bool(self._reply(lease, serial, body, len(body)))

    def creator_status(self, attempt):
        if not _TOKEN.fullmatch(attempt):
            raise ValueError("The native guest creator attempt did not match")
        mark = attempt.encode("ascii")
        sequence = ctypes.c_uint64()
        size = self._creator_status(mark, len(mark), self._creator_buffer, _CREATOR_LIMIT, ctypes.byref(sequence))
        if not size:
            return None
        if size > _CREATOR_LIMIT:
            raise ValueError("The native guest creator emitted an oversized report")
        return _decode_creator(self._creator_buffer[:size], attempt, sequence.value)

    def creator_fixture(self, attempt, action, value=""):
        if not _TOKEN.fullmatch(attempt) or not _KEY.fullmatch(action):
            raise ValueError("The native guest creator fixture request did not match")
        mark, key, text = attempt.encode("ascii"), action.encode("ascii"), _line(value, 256).encode("utf-8")
        return bool(self._creator_fixture(mark, len(mark), key, len(key), text, len(text)))


class NativeTitleForms:
    """Render forms without taking the resident gameplay command attachment."""

    def __init__(self, wire, read_title, saved, *, host=None, settings=None, steam=None, port=7777, release_check=None):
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
        self._notice = self._shown_notice = None
        self._can_resume_host = False
        self._task = None
        self._creator = None
        self._release_check = release_check
        self._release_task = None
        self._join = JoinForms(settings, lambda: self._generation,
                               default_port=port, steam=steam) if settings is not None else None

    @property
    def creator_attempt(self):
        return self._creator.attempt if self._creator is not None else None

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

    async def offer(self, generation, actions, snapshot, *, notice=None, can_resume_host=False):
        lease = self._wire.lease
        if self._creator is None and self._lease and (lease != self._lease or generation != self._generation):
            await self.close()
        if not generation or not lease:
            return False
        if snapshot is None:
            return self._lease == lease and self._generation == generation
        self._generation, self._lease, self._actions = generation, lease, tuple(actions)
        self._notice = notice
        self._can_resume_host = can_resume_host and notice in ("recover-host", "retry-recover-host") and "host" in actions
        bits = sum(_CHOICES[action] for action in actions)
        if self._steam is not None and "join" in actions:
            bits |= 4
        if self._release_check is not None and self._release_task is None:
            if snapshot.get(native_title_entry.MENU_KEY, {}).get("page") == "multiplayer":
                self._release_task = asyncio.create_task(self._check_for_release())
        if self._available_release() is not None:
            bits |= 8
        return self._wire.offer(lease, bits)

    def selected_campaign(self, name):
        return self._host.selected_campaign(name) if self._host is not None else None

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
        self._notice = self._shown_notice = None
        self._can_resume_host = False
        if previous:
            self._wire.offer(previous, 0)
        task, self._task = self._task, None
        if task is not None:
            task.cancel()
            await asyncio.gather(task, return_exceptions=True)
        self._creator = None
        await self._back()

    async def _present(self, serial, page):
        if self._wire.reply(self._lease, serial, page):
            self._page = page
        else:
            await self._back()

    def _multiplayer_routes(self):
        routes = self._actions
        if self._steam is not None and "join" in routes:
            routes = (*routes, "steam-public")
        if self._available_release() is not None:
            routes = (*routes, "release-update")
        return routes

    def _multiplayer_choices(self):
        routes = self._multiplayer_routes()
        return tuple(choice for choice in _MULTIPLAYER if choice.key in routes)

    async def _check_for_release(self):
        try:
            return await asyncio.to_thread(self._release_check)
        except Exception:
            _LOG.warning("The optional co-op release check failed", exc_info=True)
            return None

    def _available_release(self):
        task = self._release_task
        if task is not None and task.done() and not task.cancelled():
            return task.result()

    def _update_page(self, release, *, note=""):
        return Page(_UPDATE_PAGE, "Co-op Update", (Choice("open-release", "Open on GitHub"), Choice("back", "Back")),
                    note=note or f"{release.version} is available.", focus="open-release")

    def _show_loading(self, serial, note):
        page = Page(_LOADING_PAGE, "Multiplayer", (Choice("cancel", "Cancel"),), note=note, focus="cancel")
        if not self._wire.reply(self._lease, serial, page):
            return False
        self._page = page
        return True

    async def _read_failed(self):
        await self._back()
        await self._present(0, Page(_NOTICE_PAGE, "Multiplayer", (*self._multiplayer_choices(), Choice("back", "Back")),
                                    note="Could not finish this request. Try again."))

    def _show_notice(self):
        if self._page is not None or self._notice not in _NOTICE_TEXT or self._notice == self._shown_notice:
            return False
        focus = self._notice.rsplit("-", 1)[1]
        if focus not in self._actions:
            return False
        choices = self._multiplayer_choices()
        if self._can_resume_host:
            choices = (Choice("resume-host", "Resume Last Save"), *choices)
            focus = "resume-host"
        page = Page(_NOTICE_PAGE, "Multiplayer", (*choices, Choice("back", "Back")),
                    note=_NOTICE_TEXT[self._notice], focus=focus)
        if not self._wire.reply(self._lease, 0, page):
            return False
        self._shown_notice, self._page = self._notice, page
        return True

    async def service(self, handoff):
        if self._task is not None:
            if not self._task.done():
                if self._page is not None and self._page.name == _LOADING_PAGE:
                    event = self._wire.action(self._lease)
                    if event and (event.page, event.key) == (_LOADING_PAGE, "cancel") and not event.values:
                        task, self._task = self._task, None
                        task.cancel()
                        await asyncio.gather(task, return_exceptions=True)
                        await self._back()
                        self._wire.reply(self._lease, event.serial, "back")
                return
            task, self._task = self._task, None
            await task
        if self._creator is not None:
            visit = self._creator
            if visit.page is not None:
                await self._present_creator(visit)
                return
            try:
                receipt = self._wire.creator_status(visit.attempt)
            except ValueError:
                receipt = None
            if receipt is not None:
                visit.missing_since = None
                if receipt.stage in _CREATOR_COMPLETE:
                    self._task = asyncio.create_task(self._resume_creator(visit, receipt))
            else:
                now = time.monotonic()
                if visit.missing_since is None:
                    visit.missing_since = now
                elif now - visit.missing_since >= _CREATOR_STATUS_WAIT:
                    _LOG.warning("The stock guest editor did not publish its return receipt")
                    self._task = asyncio.create_task(self._resume_creator(visit, None))
            return
        event = self._wire.action(self._lease)
        if event is not None:
            self._task = asyncio.create_task(self._handle(event, handoff))
        elif (not self._show_notice() and self._steam is not None and self._join is not None
              and "join" in self._actions and self._steam.poll_invite()):
            self._task = asyncio.create_task(self._invite())
        else:
            handler = self._host if self._side == "host" else self._join if self._side == "join" else None
            page = handler.portrait_refresh(self._page) if handler is not None else None
            if page is not None and self._wire.reply(self._lease, 0, page):
                self._page = page

    async def _invite(self):
        await self._back()
        self._side = "join"
        if not self._show_loading(0, "Opening the Steam invitation..."):
            await self._back()
            return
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
        serial = event.serial
        try:
            entry = self._page.name if self._page is not None else "multiplayer"
            route = (entry in ("multiplayer", _NOTICE_PAGE) and event.page == entry and not event.values
                     and event.key in self._multiplayer_routes())
            choice = (self._page is not None and event.page == entry
                      and event.key in {item.key for item in self._page.choices}
                      and set(event.values) == {item.key for item in self._page.fields})
            if route or choice:
                note = _LOADING_NOTES.get((entry, event.key))
                if entry == "join-steam-public" and event.key.startswith("lobby-"):
                    note = "Connecting to the Steam lobby..."
                if note:
                    if not self._show_loading(serial, note):
                        return
                    serial = 0
            if (entry == event.page == _NOTICE_PAGE and event.key == "resume-host" and not event.values
                    and self._can_resume_host):
                result = Selection("host", recover_host=True)
            elif route and event.key == "release-update":
                result = self._update_page(self._available_release())
            elif choice and entry == _UPDATE_PAGE:
                result = None
                if event.key == "open-release":
                    release = self._available_release()
                    try:
                        release.open()
                    except OSError:
                        result = self._update_page(release, note="Could not open GitHub in your browser.")
                    else:
                        result = self._update_page(release)
            elif route:
                if event.key == "host" and self._host is not None:
                    self._side = "host"
                    result = await self._host.open()
                elif self._join is not None:
                    self._side = "join"
                    result = await self._join.open(event.key)
                else:
                    result = None
            elif event.page in {"steam-invite-error", "unavailable", _NOTICE_PAGE} and event.key == "back":
                result = None
            elif choice:
                handler = self._host if self._side == "host" else self._join
                result = await handler.handle(event.key, event.values)
            else:
                result = None

            if isinstance(result, GuestCreation):
                await self._open_creator(serial)
                return
            if isinstance(result, Selection):
                latest = self.snapshot()
                if not handoff.queue_form(latest, result):
                    if self._wire.reply(self._lease, serial, "launch"):
                        return
                    handoff.discard_form()
                result = Page("unavailable", "Multiplayer", (Choice("back", "Back"),),
                              note="The title selection is no longer available.")
            if isinstance(result, Page):
                await self._present(serial, result)
            elif serial:
                self._wire.reply(self._lease, serial, "back")
                await self._back()
            else:
                await self._read_failed()
        except (OSError, TypeError, ValueError, RuntimeError):
            if serial:
                self._wire.reply(self._lease, serial, "back")
                await self._back()
            else:
                await self._read_failed()

    async def _open_creator(self, serial):
        directory = await asyncio.to_thread(_creator_directory, self._saved)
        visit = _CreatorVisit(uuid.uuid4().hex, directory)
        if not self._wire.begin_creator(self._lease, serial, directory.name, visit.attempt):
            await asyncio.to_thread(_remove_empty_scope, directory)
            await self._back()
            return
        self._creator = visit
        self._page = None

    async def _resume_creator(self, visit, receipt):
        try:
            await asyncio.to_thread(_remove_empty_scope, visit.directory)
            character = receipt.character if receipt is not None else None
            visit.page = await self._join.resume_creator(self._generation, visit.attempt, character,
                                                         failed=receipt is None or receipt.stage == "failed")
        except (OSError, TypeError, ValueError, RuntimeError) as error:
            await self._creator_return_failed(visit, error)
        await self._present_creator(visit)

    async def _creator_return_failed(self, visit, error):
        _LOG.warning("Could not resume multiplayer after character creation (%s)", type(error).__name__)
        await self._back()
        visit.page = Page(_NOTICE_PAGE, "Multiplayer", (*self._multiplayer_choices(), Choice("back", "Back")),
                          note="Could not return to the character list. Reopen the lobby to check your character.")

    async def _present_creator(self, visit):
        # The title can still be mounting after the editor's return. Keep the
        # outcome across a rejected UI reply without reissuing character creation.
        try:
            self._join.rebind_returned_title()
        except (OSError, TypeError, ValueError, RuntimeError) as error:
            await self._creator_return_failed(visit, error)
        if self._wire.reply(self._lease, 0, visit.page):
            self._page = visit.page
            self._creator = None

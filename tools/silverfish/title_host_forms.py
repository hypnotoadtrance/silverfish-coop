"""Host setup and save management for the native title form bridge."""

import asyncio
from dataclasses import dataclass, replace
from ipaddress import ip_address
import re

from .campaign import CampaignError, CampaignRevisionChanged, StoreBusyError
from .control import NAME
from .direct_ip import _password_bytes
from .runtime import STOCK_MISMATCH_MESSAGE, network_stock_ready
from .title_form_model import Choice, Field, Page, Selection, paged_heading
from .title_host_campaigns import CampaignEntry, character_profile_images


_PAGE_SIZE = 4
_STEAM_ACCESS = {
    "invite": "Invite Only",
    "friends": "Friends Only",
    "public": "Public",
}
_AUTOMATIC_NAME = re.compile(r"campaign-[0-9a-f]{32}\Z")
_RESERVED_NAME = re.compile(r"(?:CON|PRN|AUX|NUL|COM[0-9]|LPT[0-9])\Z", re.IGNORECASE)
_PORT = re.compile(r"[1-9][0-9]{0,4}\Z")
_BUSY = "Close the hosted campaign before changing this save."
_SAVE_ERROR = "Could not complete the save request. Reopen the save and try again."
_SAVE_CHANGED = "This co-op save changed. Review it and try again."


def _clip(value, limit):
    text = "".join(character if ord(character) >= 32 and ord(character) != 127 else " " for character in value)
    raw = text.encode("utf-8", errors="replace")
    if len(raw) <= limit:
        return raw.decode("utf-8")
    return raw[:limit - len("…".encode())].decode("utf-8", errors="ignore").rstrip() + "…"


def _campaign_label(entry):
    return entry.map_label if _AUTOMATIC_NAME.fullmatch(entry.name) else entry.name


def _campaign_summary(entry):
    return "Previously deleted" if entry.deleted else f"{entry.map_label} · {entry.saved_at}"


@dataclass
class _Draft:
    campaign: str
    bind: str
    port: str
    password: str = ""
    require_password: bool = False
    friendly_fire: bool = False
    steam_access: str | None = None


@dataclass(frozen=True)
class _Character:
    id: str
    name: str
    creator: str
    account: str


@dataclass(frozen=True)
class _Confirmation:
    key: str
    campaign: CampaignEntry
    character: _Character | None


class HostForms:
    """Build pages using the same verified scan and manage operations as the title."""

    def __init__(self, defaults, scan, manage, *, steam_available=False, profile_avatars=None):
        self._defaults = defaults
        self._scan = scan
        self._manage = manage
        self._steam_available = steam_available
        self._profile_avatars = profile_avatars
        self._lock = asyncio.Lock()
        self._confirmation_serial = 0
        self._portrait_work = None
        self._reset()

    def _reset(self):
        self._cancel_portraits()
        self._page = None
        self._campaigns = ()
        self._campaign_choices = {}
        self._characters = ()
        self._selected = self._character = self._confirmation = None
        self._resume = False
        self._campaign_page = self._character_page = 0
        self._catalogue_error = False
        self._draft = _Draft("", self._defaults.bind, str(self._defaults.port))

    def selected_campaign(self, name: str) -> CampaignEntry | None:
        entry = self._selected
        if self._resume and entry is not None and entry.name == name and not entry.deleted and entry in self._campaigns:
            return entry
        return None

    async def open(self) -> Page:
        async with self._lock:
            self._reset()
            return self._menu()

    async def close(self):
        async with self._lock:
            self._reset()

    def _show(self, name, heading, choices, *, fields=(), note="", focus=""):
        self._cancel_portraits()
        self._page = Page(name, heading, tuple(choices), tuple(fields), note, focus)
        return self._page

    def _menu(self, focus=""):
        choices = [Choice("new", "New Game"), Choice("browse", "Load Game")]
        if self._manage is not None:
            choices.append(Choice("manage", "Manage Saves"))
        choices.append(Choice("back", "Back"))
        return self._show("host-menu", "Host Game", choices, focus=focus)

    def _fields(self):
        draft = self._draft
        fields = [] if self._resume else [Field("campaign", "Save Name (optional)", draft.campaign)]
        if draft.steam_access is None:
            fields.extend((Field("bind", "Listening IP", draft.bind), Field("port", "UDP Port", draft.port)))
        if draft.require_password:
            label = "Password (set)" if draft.password else "Password"
            fields.append(Field("password", label, password=True))
        return fields

    def _settings(self, note="", focus=""):
        draft = self._draft
        network = f"Steam: {_STEAM_ACCESS[draft.steam_access]}" if draft.steam_access else "Network: Direct IP"
        name = "Load Game" if self._resume else "New Game"
        choices = (
            Choice("network", network),
            Choice("password-mode", "Password: " + ("On" if draft.require_password else "Off")),
            Choice("friendly-fire", "Friendly Fire: " + ("On" if draft.friendly_fire else "Off")),
            Choice("submit", "Load Game" if self._resume else "Start Game"),
            Choice("back", "Back"),
        )
        if self._resume and not note:
            note = f"{_clip(_campaign_label(self._selected), 40)} · {_campaign_summary(self._selected)}"
        return self._show("host-settings", name, choices, fields=self._fields(), note=note, focus=focus)

    def _steam_enabled(self):
        return self._steam_available() if callable(self._steam_available) else self._steam_available

    def _network(self, note="", focus=""):
        return self._show("host-network", "Host Networking", (
            Choice("direct", "Direct IP"), Choice("steam", "Steam Networking"), Choice("back", "Back"),
        ), note=note, focus=focus or ("steam" if self._draft.steam_access else "direct"))

    def _steam_access(self):
        choices = tuple(Choice(key, label) for key, label in _STEAM_ACCESS.items()) + (Choice("back", "Back"),)
        return self._show("host-steam-access", "Steam Lobby Access", choices,
                          focus=self._draft.steam_access or "invite")

    @staticmethod
    def _window(entries, page):
        page = min(max(0, page), max(0, (len(entries) - 1) // _PAGE_SIZE))
        first = page * _PAGE_SIZE
        navigation = []
        if first:
            navigation.append(Choice("previous", "Previous"))
        if first + _PAGE_SIZE < len(entries):
            navigation.append(Choice("next", "Next"))
        return page, entries[first:first + _PAGE_SIZE], navigation

    async def _refresh_campaigns(self):
        try:
            self._campaigns = tuple(await asyncio.to_thread(self._scan))
            self._catalogue_error = False
        except (OSError, CampaignError, ValueError, RuntimeError):
            self._campaigns = ()
            self._catalogue_error = True

    def _campaign_list(self, *, managing, note="", restore_focus=False):
        entries = self._campaigns if managing else tuple(entry for entry in self._campaigns if not entry.deleted)
        selected = self._selected if restore_focus else None
        selected_index = next((index for index, entry in enumerate(entries)
                               if selected and (entry.name, entry.campaign_id) == (selected.name, selected.campaign_id)), None)
        if selected_index is not None:
            self._campaign_page = selected_index // _PAGE_SIZE
        self._campaign_page, visible, navigation = self._window(entries, self._campaign_page)
        prefix = "save-" if managing else "load-"
        first = self._campaign_page * _PAGE_SIZE
        self._campaign_choices = {f"{prefix}{entry.campaign_id}-{index}": entry
                                  for index, entry in enumerate(visible, first)}
        focus = ""
        if selected_index is not None:
            focus = f"{prefix}{selected.campaign_id}-{selected_index}"
        elif selected is not None:
            focus = "back"
        choices = [Choice(key, _clip(_campaign_label(entry), 32),
                          detail=_clip(entry.saved_at if _AUTOMATIC_NAME.fullmatch(entry.name)
                                       and not entry.deleted else _campaign_summary(entry), 64))
                   for key, entry in self._campaign_choices.items()]
        if self._catalogue_error:
            choices.append(Choice("retry", "Retry"))
            note = note or "Could not load co-op saves."
        elif not entries:
            note = note or "No saved co-op campaigns."
        name, heading = ("host-manage", "Manage Saves") if managing else ("host-browse", "Load Co-op Campaign")
        heading = paged_heading(heading, self._campaign_page, len(entries), _PAGE_SIZE)
        return self._show(name, heading, choices + navigation + [Choice("back", "Back")], note=note, focus=focus)

    def _save(self, note="", focus=""):
        entry = self._selected
        choices = [] if entry.deleted else [Choice("characters", "Manage Characters")]
        choices.extend((Choice("delete-save", "Delete Save"), Choice("back", "Back")))
        return self._show("host-save", _clip(_campaign_label(entry), 40), choices,
                          note=note or _campaign_summary(entry), focus=focus)

    def _cancel_portraits(self):
        work, self._portrait_work = self._portrait_work, None
        if work is not None:
            work[1].cancel()

    def portrait_refresh(self, page):
        work = self._portrait_work
        # Each lookup belongs to the exact list page that started it.
        if work is None or work[0] is not page or not work[1].done() or work[1].cancelled():
            return None
        images = work[1].result()
        if not images:
            return None
        owners = {"character-" + character.id: character.account for character in self._characters}
        choices = tuple(replace(choice, avatar=images.get(owners.get(choice.key), "")) for choice in page.choices)
        if choices != page.choices:
            return replace(page, choices=choices)

    def _character_list(self, note="", *, focus_position=None):
        focus = ""
        if focus_position is not None:
            focus = "back"
            if self._characters:
                index = min(focus_position, len(self._characters) - 1)
                self._character_page = index // _PAGE_SIZE
                focus = "character-" + self._characters[index].id
        self._character_page, visible, navigation = self._window(self._characters, self._character_page)
        choices = [Choice("character-" + character.id, _clip(character.name, 56),
                          detail=f"Created by {_clip(character.creator, 56)}")
                   for character in visible]
        if not self._characters:
            note = (note + " " if note else "") + "No guest characters in this save."
        heading = paged_heading("Manage Characters", self._character_page, len(self._characters), _PAGE_SIZE)
        page = self._show("host-characters", heading, choices + navigation + [Choice("back", "Back")],
                          note=note or _clip(_campaign_label(self._selected), 40), focus=focus)
        if self._profile_avatars is not None and visible:
            accounts = tuple(character.account for character in visible)
            self._portrait_work = page, asyncio.create_task(character_profile_images(self._profile_avatars, accounts))
        return page

    def _character_page_view(self):
        return self._show("host-character", _clip(self._character.name, 40),
                          (Choice("delete-character", "Delete Character"), Choice("back", "Back")),
                          note=f"Created by {_clip(self._character.creator, 56)}")

    def _confirm(self, *, character=None):
        self._confirmation_serial += 1
        confirmation = _Confirmation(f"confirm-{self._confirmation_serial:x}", self._selected, character)
        self._confirmation = confirmation
        title = "Delete Character" if character else "Delete Save"
        # Campaign names can differ only at the end. Automatically named saves
        # can even share a map label, so retain the timestamp here as well.
        campaign = confirmation.campaign
        save = _clip(_campaign_label(campaign), 64)
        if character:
            note = (f"Permanently delete {_clip(character.name, 56)} and their progress from {save}? "
                    f"Created by {_clip(character.creator, 56)}. ")
        else:
            note = f"Permanently delete {save} and all its characters? "
        note += f"Saved {campaign.saved_at}. This cannot be undone."
        return self._show("host-confirm", title + "?", (Choice("back", "Cancel"), Choice(confirmation.key, title)),
                          note=note, focus="back")

    async def _read_characters(self, note="", *, refresh=True, focus_position=None):
        try:
            rows = await asyncio.to_thread(self._manage, self._selected, "characters", None)
            self._characters = tuple(_Character(*row) for row in rows)
        except StoreBusyError:
            return self._save(_BUSY, focus="characters")
        except CampaignRevisionChanged:
            if not refresh:
                return self._save(_SAVE_CHANGED, focus="characters")
            previous = self._selected
            await self._refresh_campaigns()
            self._selected = next((entry for entry in self._campaigns if entry.name == previous.name
                                   and entry.campaign_id == previous.campaign_id and not entry.deleted), None)
            if self._selected is None:
                return self._campaign_list(managing=True, note=_SAVE_CHANGED)
            return await self._read_characters(note, refresh=False, focus_position=focus_position)
        except (OSError, CampaignError, ValueError, RuntimeError):
            return self._save(_SAVE_ERROR, focus="characters")
        return self._character_list(note, focus_position=focus_position)

    async def _delete(self, confirmation):
        action = "delete-character" if confirmation.character else "delete-save"
        character = confirmation.character.id if confirmation.character else None
        # The user confirmed this exact revision. A caller cancellation must
        # not start a new storage operation while this one still has control.
        job = asyncio.create_task(asyncio.to_thread(self._manage, confirmation.campaign, action, character))
        try:
            await asyncio.shield(job)
        except asyncio.CancelledError:
            await asyncio.gather(job, return_exceptions=True)
            self._page = None
            raise
        except StoreBusyError:
            await self._refresh_campaigns()
            return self._campaign_list(managing=True, note=_BUSY)
        except CampaignRevisionChanged:
            await self._refresh_campaigns()
            return self._campaign_list(managing=True, note=_SAVE_CHANGED)
        except (OSError, CampaignError, ValueError, RuntimeError):
            await self._refresh_campaigns()
            return self._campaign_list(managing=True, note=_SAVE_ERROR)
        await self._refresh_campaigns()
        if confirmation.character:
            campaign = confirmation.campaign
            self._selected = next((entry for entry in self._campaigns if entry.name == campaign.name
                                  and entry.campaign_id == campaign.campaign_id
                                  and not entry.deleted), None)
            if self._selected is not None:
                position = self._characters.index(confirmation.character)
                return await self._read_characters("Character deleted.", focus_position=position)
            return self._campaign_list(managing=True, note="Character deleted.")
        return self._campaign_list(managing=True, note="Save deleted.")

    def _remember_fields(self, values):
        for field in self._page.fields:
            value = values.get(field.key)
            # A freshly rendered password field is empty by design. Keep a
            # previously entered value privately until it is replaced or disabled.
            if isinstance(value, str) and (not field.password or value):
                setattr(self._draft, field.key, value)

    async def _submit(self):
        draft = self._draft
        if self._resume:
            await self._refresh_campaigns()
            if self._selected not in self._campaigns or self._selected.deleted:
                return self._campaign_list(managing=False, note="This co-op save changed. Select it again.",
                                           restore_focus=True)
            name = self._selected.name
        else:
            name = draft.campaign
            if _RESERVED_NAME.fullmatch(name):
                return self._settings("Windows reserves this name. Choose a different save name.", "campaign")
            if name and not NAME.fullmatch(name):
                return self._settings("Start with a letter or number. Use up to 64 letters, numbers, underscores or hyphens.",
                                      "campaign")
        if draft.steam_access:
            if not self._steam_enabled():
                return self._network("Steam networking is unavailable. Check Steam and try again.")
            bind = port = ""
        else:
            bind, port = draft.bind, draft.port
            try:
                if bind:
                    if "%" in bind:
                        raise ValueError
                    bind = str(ip_address(bind))
            except ValueError:
                return self._settings("Enter a numeric IPv4 or IPv6 listening address.", "bind")
            if port and (not _PORT.fullmatch(port) or int(port) > 65535):
                return self._settings("Enter a UDP port from 1 to 65535.", "port")
        password = draft.password if draft.require_password else ""
        try:
            if draft.require_password and not _password_bytes(password):
                raise ValueError
        except ValueError:
            draft.password = ""
            return self._settings("Enter a password of up to 128 characters or turn password protection off.", "password")
        if not await network_stock_ready():
            return self._settings(STOCK_MISMATCH_MESSAGE, "submit")
        self._page = None
        return Selection("host", host_settings=(name, bind, port), direct_password=password,
                         stock_creator=not self._resume, stock_resume=self._resume, steam_access=draft.steam_access,
                         friendly_fire=draft.friendly_fire)

    async def _menu_action(self, key):
        if key == "back":
            self._reset()
            return None
        if key == "new":
            self._resume = False
            self._selected = None
            self._draft.campaign = ""
            return self._settings()
        self._campaign_page = 0
        await self._refresh_campaigns()
        return self._campaign_list(managing=key == "manage")

    async def _campaign_action(self, key, *, managing):
        if key == "back":
            return self._menu("manage" if managing else "browse")
        if key in {"previous", "next"}:
            self._campaign_page += 1 if key == "next" else -1
        elif key == "retry":
            await self._refresh_campaigns()
        else:
            self._selected = self._campaign_choices.get(key)
            if self._selected is not None:
                if managing:
                    self._character_page = 0
                    return self._save()
                self._resume = True
                return self._settings()
        return self._campaign_list(managing=managing)

    async def _settings_action(self, key, values):
        self._remember_fields(values)
        if key == "submit":
            return await self._submit()
        if key == "back":
            return self._campaign_list(managing=False, restore_focus=True) if self._resume else self._menu("new")
        if key == "network":
            return self._network()
        if key == "friendly-fire":
            self._draft.friendly_fire = not self._draft.friendly_fire
        if key == "password-mode":
            self._draft.require_password = not self._draft.require_password
            if not self._draft.require_password:
                self._draft.password = ""
        return self._settings(focus=key)

    async def handle(self, key, values) -> Page | Selection | None:
        async with self._lock:
            if self._page is None or not any(choice.key == key for choice in self._page.choices):
                return self._page
            match self._page.name:
                case "host-menu":
                    return await self._menu_action(key)
                case "host-settings":
                    return await self._settings_action(key, values)
                case "host-network":
                    if key == "steam":
                        return self._steam_access() if self._steam_enabled() else self._network(
                            "Steam networking is unavailable. Check Steam and try again.", "steam")
                    if key == "direct":
                        self._draft.steam_access = None
                    return self._settings(focus="network")
                case "host-steam-access":
                    if key == "back":
                        return self._network(focus="steam")
                    self._draft.steam_access = key
                    return self._settings(focus="network")
                case "host-browse" | "host-manage":
                    return await self._campaign_action(key, managing=self._page.name == "host-manage")
                case "host-save":
                    if key == "back":
                        return self._campaign_list(managing=True, restore_focus=True)
                    return await self._read_characters() if key == "characters" else self._confirm()
                case "host-characters":
                    if key == "back":
                        return self._save(focus="characters")
                    if key in {"previous", "next"}:
                        self._character_page += 1 if key == "next" else -1
                        return self._character_list()
                    token = key.removeprefix("character-")
                    self._character = next(character for character in self._characters if character.id == token)
                    return self._character_page_view()
                case "host-character":
                    if key == "back":
                        return self._character_list(focus_position=self._characters.index(self._character))
                    return self._confirm(character=self._character)
                case "host-confirm":
                    confirmation, self._confirmation = self._confirmation, None
                    if key == "back":
                        return self._character_page_view() if confirmation.character else self._save(focus="back")
                    return await self._delete(confirmation)
            return self._page

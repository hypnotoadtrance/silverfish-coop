"""Build the native title's authenticated Join pages in the embedded worker."""

from collections.abc import Callable, Mapping
from dataclasses import dataclass, replace
import time
from typing import Protocol

from . import direct_ip
from .join_admission import CHECKPOINT_PENDING, REFUSAL_MESSAGES
from .runtime import STOCK_MISMATCH_MESSAGE, network_stock_ready
from .steam_transport import PublicLobby, SteamBuildMismatch, SteamLobbyChanged, SteamLobbyUnavailable, SteamRoute
from .title_form_model import Choice, Field, GuestCharacter, GuestCreation, Page, Selection, paged_heading
from .title_join_settings import MAX_CHARACTERS, NativeJoinCatalog, TitleJoinSettings, _DraftError


class TitleSteamJoin(Protocol):
    """The resident Steam worker owns discovered lobbies and admitted routes."""

    @property
    def version(self) -> str: ...

    async def public_lobbies(self) -> tuple[PublicLobby, ...]: ...
    async def open_lobby(self, lobby: int) -> SteamRoute: ...
    async def take_invite(self) -> SteamRoute | None: ...
    def route_available(self, route: SteamRoute) -> bool: ...
    def route_recoverable(self, route: SteamRoute) -> bool: ...
    async def recover_title_route(self, route: SteamRoute) -> SteamRoute | None: ...
    async def cancel_title_route(self, route: SteamRoute) -> None: ...


_PAGE_SIZE = 7
_CHOICE_LABEL_BYTES = 120
_LOBBY_LIFETIME = 60.0
_BACK = Choice("back", "Back")
_STEAM_RECONNECT = "Steam is still reconnecting. Try again shortly."
_PASSWORD_FAILURES = {
    "direct_password_required": "Enter the host's password.",
    "direct_wrong_password": "Incorrect password. Try again.",
}
_FAILURES = {
    CHECKPOINT_PENDING: REFUSAL_MESSAGES[CHECKPOINT_PENDING],
    "invalid_endpoint": "Enter a numeric IP address and a valid UDP port.",
    "direct_join_disabled": "The host has disabled Direct IP.",
    "direct_password_rate_limited": "Too many password attempts. Try again shortly.",
    "direct_campaign_changed": "The host changed campaigns. Connect again.",
    "direct_host_unreachable": "Could not reach the host.",
    "direct_host_identity_changed": "The host identity changed. Connect again to review it.",
    "direct_identity_verification_failed": "Could not verify the host's identity. Connect again.",
    "incompatible_game_or_protocol": "The host and guest builds are incompatible.",
    "invite_refused": "The host refused this connection.",
    "guest_already_connected": "The host still sees your previous connection. Try again shortly.",
    "catalog_invalid": "The character catalogue could not be verified.",
    "request_pending": "A connection is already in progress.",
}


def _bounded_text(value: str, limit: int) -> str:
    text = value.encode("utf-8")
    return value if len(text) <= limit else text[:limit - 3].decode("utf-8", "ignore") + "…"


@dataclass(frozen=True)
class _InterruptedCreation:
    binding: tuple[int | None, str | None, str]
    attempt: str
    character: GuestCharacter


class JoinForms:
    def __init__(self, settings: TitleJoinSettings, generation: Callable[[], str | None], *,
                 default_port: int = 7777, steam: TitleSteamJoin | None = None):
        self._settings = settings
        self._generation = generation
        self._default_port = str(default_port)
        self._steam = steam
        self._offer = self._action = None
        self._page: Page | None = None
        self._route: SteamRoute | None = None
        self._transferred = False
        self._address, self._port = "", self._default_port
        self._fingerprint = None
        self._catalogue: NativeJoinCatalog | None = None
        self._character: tuple[str, str] | None = None
        self._creator_active = False
        self._retry_creation: tuple[str, GuestCharacter] | None = None
        self._interrupted_creation: _InterruptedCreation | None = None
        self._lobbies: tuple[PublicLobby, ...] = ()
        self._lobbies_expires = 0.0
        self._index = 0

    async def open(self, action: str) -> Page:
        await self.close()
        if action not in {"join", "steam-public", "steam-invite"}:
            raise ValueError("Unknown native Join action")
        self._offer = self._generation()
        self._settings.begin_native(self._offer)
        self._action = action
        if not await network_stock_ready():
            return self._show("join-stock-unavailable", "Join Game", (_BACK,),
                              note=STOCK_MISMATCH_MESSAGE, focus="back")
        if action == "join":
            return self._endpoint()
        if self._steam is None:
            return self._show("join-steam-unavailable", "Join via Steam", (_BACK,),
                              note="Steam networking is unavailable.", focus="back")
        if action == "steam-public":
            return await self._search()
        return await self._open_invite()

    async def _open_invite(self) -> Page:
        try:
            self._route = await self._steam.take_invite()
        except SteamBuildMismatch as error:
            return self._show("join-steam-unavailable", "Join via Steam", (_BACK,),
                              note=self._incompatible_lobby(error.host_version), focus="back")
        except SteamLobbyUnavailable:
            return self._show("join-steam-invite-retry", "Join via Steam",
                              (Choice("retry-invite", "Try again"), _BACK),
                              note="Steam could not open the invitation yet.", focus="retry-invite")
        except (OSError, RuntimeError, ValueError):
            self._route = None
        if self._route is None:
            return self._show("join-steam-unavailable", "Join via Steam", (_BACK,),
                              note="This Steam invitation is no longer available.", focus="back")
        return await self._connect()

    async def close(self, *, discard_selection=False) -> None:
        try:
            if discard_selection or not self._transferred:
                await self._cancel_steam_route()
        finally:
            self._offer = self._action = self._page = None
            self._route = None
            self._transferred = False
            self._address, self._port = "", self._default_port
            self._fingerprint = None
            self._catalogue = self._character = None
            self._creator_active = False
            self._retry_creation = None
            self._lobbies = ()
            self._lobbies_expires = 0.0
            self._index = 0

    async def _cancel_steam_route(self):
        if self._route is not None and self._steam is not None:
            route, self._route = self._route, None
            await self._steam.cancel_title_route(route)

    def _steam_route_closed(self):
        return self._route is not None and not self._steam.route_available(self._route)

    def _discard_draft(self):
        self._settings.disarm_native()
        self._settings.begin_native(self._offer)
        self._catalogue = self._character = self._retry_creation = None

    async def _recover_closed_lobby(self):
        retained = (self._interrupted_creation is not None
                    and self._interrupted_creation.binding == self._creation_binding())
        closed = self._route.lobby
        self._discard_draft()
        await self._cancel_steam_route()
        note = "This Steam lobby is no longer available."
        if retained:
            note += " Your character draft is available when you reconnect to this campaign."
        if self._action == "steam-public":
            self._lobbies = tuple(row for row in self._lobbies if row.lobby != closed)
            self._lobbies_expires = 0.0
            return self._return_to_listing(note + " Refresh to see current lobbies.")
        return self._show("join-steam-unavailable", "Join via Steam", (_BACK,), note=note, focus="back")

    def _show(self, name, heading, choices, *, fields=(), note="", focus=""):
        self._page = Page(name, heading, tuple(choices), fields=fields, note=note, focus=focus)
        return self._page

    def _endpoint(self, note=""):
        return self._show("join-address", "Join by Direct IP", (Choice("connect", "Connect"), _BACK),
                          fields=(Field("address", "Host IP", self._address[:45]),
                                  Field("port", "UDP port", self._port[:5])),
                          note=note, focus="address")

    def _password(self, note):
        return self._show("join-password", "Join via Steam" if self._route else "Join by Direct IP",
                          (Choice("connect", "Join"), _BACK),
                          fields=(Field("password", "Password", password=True),), note=note, focus="password")

    def _retry(self, note):
        if self._route is None:
            return self._endpoint(note)
        return self._show("join-steam-retry", "Join via Steam", (Choice("connect", "Try again"), _BACK),
                          note=note, focus="connect")

    def _retry_steam_connection(self):
        if self._page is not None and self._page.name == "join-password":
            return self._password(_STEAM_RECONNECT)
        return self._retry(_STEAM_RECONNECT)

    def _paged(self, items, key, label, *, avatar="", detail=lambda _: ""):
        page, offset = self._index, self._index * _PAGE_SIZE
        choices = [
            Choice(key(item), _bounded_text(label(item), _CHOICE_LABEL_BYTES), avatar, detail(item))
            for item in items[offset:offset + _PAGE_SIZE]
        ]
        if page:
            choices.append(Choice("previous", "Previous page"))
        if offset + _PAGE_SIZE < len(items):
            choices.append(Choice("next", "Next page"))
        return choices

    def _catalogue_page(self, note="", focus=""):
        catalogue = self._catalogue
        rows = catalogue.characters
        choices = self._paged(rows, lambda row: "character-" + row[0], lambda row: row[1],
                              avatar=self._catalogue_avatar())
        if self._retry_creation is not None:
            choices.append(Choice("retry-create", "Retry Character Creation"))
        if len(rows) < MAX_CHARACTERS:
            choices.append(Choice("new-character", "New Character"))
        if not note and catalogue.creator:
            note = f"Created by {catalogue.creator}"
        heading = paged_heading("Choose a character", self._index, len(rows), _PAGE_SIZE)
        return self._show("join-catalogue", heading, (*choices, _BACK), note=note,
                          focus=focus or choices[0].key)

    def _catalogue_avatar(self):
        catalogue = self._catalogue
        image = (self._settings.native_creator_image(self._offer, catalogue.import_id)
                 if catalogue.avatar_loading else catalogue.creator_image)
        return image if image and image != "-" else ""

    def portrait_refresh(self, page):
        if (page is None or page.name != "join-catalogue" or self._catalogue is None
                or not self._catalogue.avatar_loading or self._offer != self._generation()
                or self._creator_active or self._steam_route_closed()):
            return None
        if not (image := self._catalogue_avatar()):
            return None
        if any(choice.key.startswith("character-") and choice.avatar != image for choice in page.choices):
            return replace(page, choices=tuple(replace(choice, avatar=image) if choice.key.startswith("character-")
                                               else choice for choice in page.choices))

    async def resume_creator(self, generation: str, attempt: str, character: GuestCharacter | None, *,
                             failed: bool = False) -> Page:
        """Restore the same authenticated draft when the stock editor returns."""
        if not self._creator_active or self._catalogue is None or generation != self._generation():
            raise _DraftError("title_join_stale_creator")
        self.rebind_returned_title()
        self._creator_active = False
        if character is None:
            note = "Character creation could not be completed." if failed else ""
            if self._steam_route_closed():
                try:
                    if not await self._recover_steam_route():
                        return await self._recover_closed_lobby()
                except SteamLobbyUnavailable:
                    note = _STEAM_RECONNECT
            return self._catalogue_page(note, focus="new-character")
        return await self._create_character(attempt, character)

    def rebind_returned_title(self) -> None:
        """Keep the same authenticated editor draft when its return screen is replaced."""
        generation = self._generation()
        if self._offer is None or self._offer == generation:
            return
        if self._catalogue is None:
            self._settings.begin_native(generation)
        else:
            self._settings.rebind_native(self._offer, generation, self._catalogue.import_id)
        self._offer = generation

    async def _recover_steam_route(self):
        previous = self._route
        try:
            replacement = await self._steam.recover_title_route(previous)
        except SteamLobbyUnavailable:
            raise
        except (OSError, RuntimeError, ValueError):
            return False
        if replacement is None:
            return False
        if self._catalogue is not None:
            try:
                self._settings.replace_native_route(self._offer, self._catalogue.import_id, previous, replacement)
            except _DraftError:
                await self._steam.cancel_title_route(replacement)
                return False
        self._route = replacement
        return True

    def _creation_binding(self) -> tuple[int | None, str | None, str] | None:
        if self._catalogue is not None and self._catalogue.participant_id is not None:
            # Both title routes enroll with a participant ID unique to the authenticated campaign and certificate.
            route = self._route
            return (route.peer_id, route.fingerprint, self._catalogue.participant_id) if route else (
                None, None, self._catalogue.participant_id)
        return None

    async def _create_character(self, attempt, character):
        self._retry_creation = None
        if (binding := self._creation_binding()) is not None:
            self._interrupted_creation = _InterruptedCreation(binding, attempt, character)
        for replay in (False, True):
            try:
                if self._steam_route_closed() and not await self._recover_steam_route():
                    return await self._recover_closed_lobby()
                self._catalogue = await self._settings.create_native(
                    self._offer, self._catalogue.import_id, attempt, character
                )
            except SteamLobbyUnavailable:
                self._retry_creation = attempt, character
                return self._catalogue_page(
                    "Steam is still reconnecting. Retry to submit your character.", focus="retry-create")
            except _DraftError as error:
                if not replay and self._steam_route_closed():
                    continue
                reason = str(error)
                if self._steam_route_closed() or reason in {"catalog_unavailable", "catalog_invalid", "guest_already_connected"}:
                    self._retry_creation = (attempt, character)
                    return self._catalogue_page("Could not confirm the new character. Retry to check with the host.",
                                                focus="retry-create")
                if binding is not None:
                    self._interrupted_creation = None
                return self._catalogue_page("Could not create this character.", focus="new-character")
            else:
                break
        if binding is not None:
            self._interrupted_creation = None
        self._index = 0
        focus = ""
        if saved := self._catalogue.saved_creation(attempt, character.name):
            self._index = self._catalogue.characters.index(saved) // _PAGE_SIZE
            focus = f"character-{saved[0]}"
        note = "Character saved. Select a character to reconnect." if self._steam_route_closed() else ""
        return self._catalogue_page(note, focus=focus)

    def _lobby_page(self, note="", *, focus=""):
        def build_label(row):
            if row.build_pending:
                return "Build details pending"
            version = f"Build {row.version}" if row.version else "Build unknown"
            return version if row.compatible else f"{version} · Incompatible"

        choices = self._paged(self._lobbies, lambda row: f"lobby-{row.lobby}", lambda row: row.host_name,
                              detail=build_label)
        heading = paged_heading("Public Steam Lobbies", self._index, len(self._lobbies), _PAGE_SIZE)
        return self._show("join-steam-public", heading,
                          (*choices, Choice("refresh", "Refresh"), _BACK), note=note,
                          focus=focus or (choices[0].key if choices else "refresh"))

    def _return_to_listing(self, note="", *, previous_lobby=None, page=0, focus=""):
        self._index = min(page, max(0, (len(self._lobbies) - 1) // _PAGE_SIZE))
        for index, row in enumerate(self._lobbies):
            if row.lobby == previous_lobby:
                self._index = index // _PAGE_SIZE
                return self._lobby_page(note, focus=focus or f"lobby-{row.lobby}")
        return self._lobby_page(note, focus=focus)

    async def _search(self, note="", *, previous_lobby=None, page=0):
        self._lobbies_expires = 0.0
        try:
            self._lobbies = await self._steam.public_lobbies()
        except (OSError, RuntimeError, ValueError):
            message = "Could not refresh public lobbies. Showing previous results." if self._lobbies else (
                "Could not load public lobbies."
            )
            return self._return_to_listing(message, previous_lobby=previous_lobby, page=page, focus="refresh")
        self._lobbies_expires = time.monotonic() + _LOBBY_LIFETIME
        return self._return_to_listing(note or ("" if self._lobbies else "No public lobbies found."),
                                       previous_lobby=previous_lobby, page=page)

    def _incompatible_lobby(self, host_version: str | None) -> str:
        version = self._steam.version
        if host_version == version:
            return f"Both copies show {version}, but their builds differ. Install the same release on both PCs."
        host = f"The host is running {host_version}." if host_version else "The host's version is unavailable."
        return f"{host} You're running {version}. Install the same release on both PCs."

    async def _open_lobby(self, key):
        row = next(row for row in self._lobbies if key == f"lobby-{row.lobby}")
        if time.monotonic() >= self._lobbies_expires:
            refreshed = await self._search(previous_lobby=row.lobby, page=self._index)
            if not self._lobbies_expires:
                return refreshed
            current = next((lobby for lobby in self._lobbies if lobby.lobby == row.lobby), None)
            if current is None:
                return self._lobby_page("This Steam lobby is no longer available.", focus="refresh")
            if (current.owner, current.fingerprint) != (row.owner, row.fingerprint):
                return self._lobby_page("This lobby changed. Select it again to join.", focus=key)
            row = current
        if not row.can_attempt_join:
            return self._lobby_page(self._incompatible_lobby(row.version), focus=key)
        try:
            self._route = await self._steam.open_lobby(row.lobby)
        except SteamBuildMismatch as error:
            note = self._incompatible_lobby(error.host_version)
        except SteamLobbyChanged:
            note = "This lobby changed. Select it again to join."
        except (OSError, RuntimeError, ValueError):
            note = "Could not join this Steam lobby."
        else:
            return await self._connect()
        return await self._search(note, previous_lobby=row.lobby, page=self._index)

    async def _connect(self, password=""):
        for _ in range(2):
            # A catalogue obtained on a retired relay must not be shown as a
            # fresh connection. Reopen the same Steam route and fetch it again.
            self._catalogue = None
            if self._steam_route_closed():
                try:
                    if not await self._recover_steam_route():
                        return await self._recover_closed_lobby()
                except SteamLobbyUnavailable:
                    return self._retry_steam_connection()
            route = self._route
            address, port, fingerprint = ((route.host, str(route.port), route.fingerprint) if route else
                                          (self._address, self._port, self._fingerprint))
            try:
                catalogue = await self._settings.connect_native(self._offer, address, port, password, fingerprint)
            except (direct_ip.HostTrustRequired, _DraftError) as error:
                if self._steam_route_closed():
                    continue
                if isinstance(error, direct_ip.HostTrustRequired):
                    if route:
                        return self._retry("Could not verify this Steam lobby's identity.")
                    self._fingerprint = error.fingerprint
                    heading = "Host identity changed" if error.changed else "Trust this host?"
                    note = f"Only continue if you expect this host. Fingerprint {error.fingerprint}"
                    return self._show("join-trust", heading, (Choice("trust", "Trust and connect"), _BACK),
                                      note=note, focus="back")
                reason = str(error)
                if reason in _PASSWORD_FAILURES:
                    return self._password(_PASSWORD_FAILURES[reason])
                return self._retry(_FAILURES.get(reason, "Could not retrieve the character catalogue."))
            if not self._steam_route_closed():
                self._catalogue = catalogue
                self._index = 0
                retained = self._interrupted_creation
                if (retained is not None and retained.binding == self._creation_binding()
                        and (len(catalogue.characters) < MAX_CHARACTERS
                             or catalogue.saved_creation(retained.attempt, retained.character.name))):
                    self._retry_creation = (retained.attempt, retained.character)
                    return self._catalogue_page("Character draft kept. Retry to check with the host.",
                                                focus="retry-create")
                return self._catalogue_page()
        return self._retry_steam_connection()

    async def _back(self, screen):
        if screen == "join-confirm":
            character, _ = self._character
            self._character = None
            return self._catalogue_page(focus=f"character-{character}")
        if screen not in {"join-address", "join-steam-public", "join-steam-unavailable"}:
            self._discard_draft()
            self._fingerprint = None
            if self._action == "join":
                return self._endpoint()
            if self._action == "steam-public":
                lobby = self._route.lobby if self._route else None
                await self._cancel_steam_route()
                # Joining retires the Steam worker's offer. Keep the displayed rows
                # for navigation and revalidate the selected lobby before joining.
                self._lobbies_expires = 0.0
                return self._return_to_listing(previous_lobby=lobby)
        await self.close()
        return None

    async def handle(self, key: str, values: Mapping[str, str]) -> Page | Selection | GuestCreation | None:
        if self._page is None or self._offer != self._generation():
            await self.close()
            return None
        if not any(choice.key == key for choice in self._page.choices):
            return self._page
        screen = self._page.name
        needs_route = (screen == "join-catalogue" and (key.startswith("character-") or key == "new-character")
                       or (screen, key) == ("join-confirm", "confirm"))
        if needs_route and self._steam_route_closed():
            try:
                if not await self._recover_steam_route():
                    return await self._recover_closed_lobby()
            except SteamLobbyUnavailable:
                self._page = replace(self._page, note=_STEAM_RECONNECT, focus=key)
                return self._page
        elif (key not in {"connect", "retry-create"} and self._steam_route_closed()
              and not self._steam.route_recoverable(self._route)):
            return await self._recover_closed_lobby()
        if key == "back":
            return await self._back(screen)
        if key in {"previous", "next"}:
            self._index += -1 if key == "previous" else 1
            return self._lobby_page() if screen == "join-steam-public" else self._catalogue_page()
        if key == "refresh":
            offset = self._index * _PAGE_SIZE
            first = self._lobbies[offset].lobby if offset < len(self._lobbies) else None
            return await self._search(previous_lobby=first, page=self._index)
        if key == "trust":
            return await self._connect()
        if key == "retry-invite":
            return await self._open_invite()
        if key == "connect":
            if screen == "join-address":
                self._address = values.get("address", "").strip()
                self._port = values.get("port", "").strip()
                self._fingerprint = None
            return await self._connect(values.get("password", "") if screen == "join-password" else "")
        if screen == "join-steam-public":
            return await self._open_lobby(key)
        if screen == "join-catalogue":
            if key == "new-character":
                self._retry_creation = None
                self._creator_active = True
                self._page = None
                return GuestCreation()
            if key == "retry-create":
                return await self._create_character(*self._retry_creation)
            self._character = next(row for row in self._catalogue.characters if key == "character-" + row[0])
            return self._show("join-confirm", _bounded_text("Join with " + self._character[1], 160),
                              (Choice("confirm", "Join"), _BACK), focus="confirm")
        if screen == "join-confirm" and key == "confirm":
            self._transferred = True
            self._page = None
            return Selection("join", join_settings=(self._catalogue.import_id, "", self._character[0]))
        return self._page

"""Connect Steam lobbies to the installed game's existing Direct IP flow."""

import asyncio
from collections.abc import Callable
from contextlib import AsyncExitStack, asynccontextmanager, suppress
from hashlib import sha256
from ipaddress import ip_address
from pathlib import Path
import shlex
import struct
import time
import uuid
import zlib

from . import native_session_exit, runtime, steam_browser, steam_network_report
from .campaign import DEFAULT_RECONNECT_GRACE, valid_steam_account
from .embedded_engine import _exact_existing
from .steam_transport import (
    PublicLobby, SteamBuildMismatch, SteamInvite, SteamLobbyChanged, SteamLobbyUnavailable, SteamRoute,
    SteamTransportError,
)


APP_ID = 2941710
STEAM_DLL = runtime.SHIPPING.parent / "ue4ss/Mods/SilverfishCoopEmbeddedRuntime/steam_api64.dll"
STEAM_DLL_SHA256 = "e082bf5c9f881c822b1540a76b74f9d15e18019a73ebd206a559595badcb7f65"
STATUS = "steam-coop-status.json"
HOST_OFFER = "steam-coop-host.tsv"
HOST_INVITE = "steam-coop-invite-request.tsv"
AVAILABLE = "steam-coop-available"
JOIN_OFFER = "steam-coop-join.tsv"
JOIN_CANCEL = "steam-coop-join-cancel.tsv"
BROWSER_CANCEL = "steam-coop-browser-cancel.tsv"
JOIN_OPENED = "steam-coop-join-opened.tsv"
_DEFERRED_INVITE_TIMEOUT = 12.0
_TITLE_OFFER_LIFETIME = 60.0
_HOST_LOBBY_RETRY_DELAY = 5.0
_HANDOFF_RETRY_DELAY = 1.0


def _status(bridge: Path, state: str, **details):
    with suppress(OSError):
        runtime.write_json(bridge / STATUS, dict(schema=1, app_id=APP_ID, state=state, **details))


def _read(bridge: Path, name: str, *, take=False) -> bytes:
    from .embedded_startup import _read_file

    path = bridge / name
    with suppress(OSError, ValueError):
        data = _read_file(path, 128)
        if take:
            path.unlink()
        return data
    if take:
        _remove(bridge, name)
    return b""


def _remove(bridge: Path, *names: str):
    for name in names:
        with suppress(OSError):
            (bridge / name).unlink(missing_ok=True)


def _avatar_hex(pixels: bytes) -> str:
    def chunk(kind, data):
        return struct.pack("!I", len(data)) + kind + data + struct.pack("!I", zlib.crc32(kind + data))

    scanlines = b"".join(b"\0" + pixels[i:i + 128] for i in range(0, 4096, 128))
    compressed = zlib.compress(scanlines, level=1)
    # Incompressible profile art still has to fit the title's 8,500-character
    # hex field. The stored DEFLATE block bounds the 32 px PNG below that limit.
    if len(compressed) > len(scanlines) + 11:
        compressed = zlib.compress(scanlines, level=0)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack("!IIBBBBB", 32, 32, 8, 6, 0, 0, 0))
            + chunk(b"IDAT", compressed) + chunk(b"IEND", b"")).hex()


class _TitleSteamJoin:
    """Keep Steam title offers on the resident worker that owns the relay."""

    def __init__(self, session):
        self._session = session
        self._public: dict[int, PublicLobby] = {}
        self._public_expires = 0.0
        self._invite: tuple[int, float, SteamRoute | None] | None = None
        self._invite_needs_retry = False
        self._retry_route: tuple[SteamRoute, float] | None = None

    @property
    def version(self) -> str:
        return self._session.transport.version

    def _available(self) -> bool:
        session = self._session
        return not session._role and not session.pump.done() and session.transport.lobby is None

    def _newest_invite(self, *, departed_lobby: int | None = None, allow_rejoin: bool = False) -> SteamInvite | None:
        queue = self._session.transport.pending_invites
        newest = None
        with suppress(asyncio.QueueEmpty):
            while True:
                invite = queue.get_nowait()
                if (departed_lobby is None or invite.current_lobby in (None, departed_lobby)
                        and (invite.lobby != departed_lobby or allow_rejoin)):
                    newest = invite
        return newest

    def _current_invite(self) -> tuple[int, float, SteamRoute | None] | None:
        if not self._available():
            return None
        newest = self._newest_invite()
        if newest is not None:
            recovering = None
            if self._retry_route is not None:
                route, expires = self._retry_route
                if route.lobby == newest.lobby and newest.received_at < expires:
                    recovering = route
            self._invite = newest.lobby, newest.received_at + _TITLE_OFFER_LIFETIME, recovering
            self._invite_needs_retry = False
        if self._invite is not None and time.monotonic() >= self._invite[1]:
            self._invite = None
            self._invite_needs_retry = False
        return self._invite

    def poll_invite(self) -> bool:
        if self._session._lock.locked() or (invite := self._current_invite()) is None:
            return False
        return not self._invite_needs_retry and not self._session.transport.waiting_for_lobby_callback(invite[0])

    def _clear_offers(self):
        self._public.clear()
        self._public_expires = 0.0
        self._invite = self._retry_route = None
        self._invite_needs_retry = False

    def _reset_offers(self, *, departed: SteamRoute | None = None, allow_rejoin: bool = False):
        self._clear_offers()
        departed_lobby = departed.lobby if departed is not None else None
        now = time.monotonic()
        self._retry_route = (departed, now + _TITLE_OFFER_LIFETIME) if departed is not None and allow_rejoin else None
        newest = self._newest_invite(departed_lobby=departed_lobby, allow_rejoin=allow_rejoin)
        # Keep an eligible invite accepted while the game still owned the title.
        if departed_lobby is not None and newest is not None:
            expires = min(now + _TITLE_OFFER_LIFETIME,
                          newest.received_at + DEFAULT_RECONNECT_GRACE + _TITLE_OFFER_LIFETIME)
            recovering = departed if allow_rejoin and newest.lobby == departed_lobby else None
            self._invite = newest.lobby, expires, recovering

    def _require_idle(self):
        if not self._available():
            raise SteamTransportError("The Steam title lobby is unavailable.")
        if self._session._route is not None:
            self._session._leave()

    async def public_lobbies(self) -> tuple[PublicLobby, ...]:
        session = self._session
        async with session._lock:
            self._public.clear()
            self._require_idle()
            rows = await session.transport.public_lobbies()
            self._require_idle()
            self._public = {row.lobby: row for row in rows}
            self._public_expires = time.monotonic() + _TITLE_OFFER_LIFETIME
            return rows

    async def _join(self, lobby: int, *, public_listing: PublicLobby | None = None,
                    recovering: SteamRoute | None = None) -> SteamRoute:
        session = self._session
        self._require_idle()
        # Consume the selected offer and keep Steam callbacks queued during the lookup.
        # The draft can still be cancelled before handing off to the game.
        self._public.clear()
        self._public_expires = 0.
        self._invite = None
        self._invite_needs_retry = False
        try:
            route = await session.transport.join(lobby, public_listing=public_listing, recovering=recovering)
            if session._role or session.pump.done() or session.transport.lobby != route.lobby:
                raise SteamTransportError("The Steam title lobby was closed before it was ready.")
        except BaseException:
            session._leave()
            raise
        session._route = route
        return route

    async def open_lobby(self, lobby: int) -> SteamRoute:
        async with self._session._lock:
            row = self._public.get(lobby) if type(lobby) is int else None
            if row is None or time.monotonic() >= self._public_expires:
                raise SteamTransportError("The public lobby selection expired.")
            if not row.can_attempt_join:
                raise SteamBuildMismatch(row.version)
            return await self._join(lobby, public_listing=row)

    async def take_invite(self) -> SteamRoute | None:
        async with self._session._lock:
            invite = self._current_invite()
            if invite is None:
                return None
            lobby, expires, recovering = invite
            if self._session.transport.waiting_for_lobby_callback(lobby):
                self._invite_needs_retry = True
                raise SteamLobbyUnavailable("Steam is still finishing the lobby request.")
            try:
                return await self._join(lobby, recovering=recovering)
            except SteamLobbyUnavailable:
                if time.monotonic() >= expires:
                    return None
                # The title should wait for a deliberate retry. A new callback
                # can still replace this offer while the retry page is open.
                self._invite = invite
                self._invite_needs_retry = True
                raise

    def route_available(self, route: SteamRoute) -> bool:
        session = self._session
        return not session.pump.done() and session._route_for(route.host, route.port) is route

    def route_recoverable(self, route: SteamRoute) -> bool:
        session = self._session
        return session._route is route and not session.pump.done() and session.transport.guest_can_retry(route.lobby)

    async def recover_title_route(self, route: SteamRoute) -> SteamRoute | None:
        session = self._session
        async with session._lock:
            if self._available():
                return await session._reopen_guest_route(route)

    async def cancel_title_route(self, route: SteamRoute) -> None:
        session = self._session
        async with session._lock:
            if session._route is route and not session._role:
                session._leave()


class SteamSession:
    """Own at most one Steam lobby for this resident game's lifetime."""

    def __init__(self, transport, title_bridge: Path, pump: asyncio.Task, *, work: Path | None = None,
                 native_title: bool = False):
        self.transport, self.title_bridge, self.pump = transport, title_bridge, pump
        self.work = work
        self._lock = asyncio.Lock()
        self._role = None
        self._route = None
        self._nonce = None
        self._browser_nonce = None
        self._expires = 0
        self.title_join = _TitleSteamJoin(self) if native_title else None

    def _route_for(self, address: str, port: int, *, allow_closed: bool = False) -> SteamRoute | None:
        route = self._route
        if (route is not None and (route.host, route.port) == (address, port)
                and (allow_closed or self.title_join is None or self.transport.lobby == route.lobby)):
            return route
        return None

    async def _reopen_guest_route(self, route: SteamRoute) -> SteamRoute | None:
        # Both callers already own the session lock. Preserve incoming invites
        # until the title actually hands off or abandons the old lobby.
        if (self._route is not route or self.pump.done() or self.transport.lobby is not None
                or not self.transport.guest_can_retry(route.lobby)):
            return None
        replacement = await self.transport.join(route.lobby, recovering=route)
        if self.pump.done() or self.transport.lobby != replacement.lobby:
            return None
        self._route = replacement
        return replacement

    def fingerprint_for(self, address: str, port: int) -> str | None:
        route = self._route_for(address, port)
        return route.fingerprint if route is not None else None

    def guest_relay_closed(self, route: SteamRoute) -> bool:
        # An incomplete roster pauses forwarding without closing the route.
        return (self._role == "guest" and self._route is route
                and (self.pump.done() or not self.transport.guest_can_retry(route.lobby)))

    async def profile_avatars(self, accounts) -> dict[str, str]:
        pending = {account for account in accounts if valid_steam_account(account)}
        avatars = {}
        deadline = time.monotonic() + .6
        while pending and not self.pump.done():
            for account in tuple(pending):
                try:
                    pixels = self.transport.api.small_avatar_rgba(int(account))
                except (OSError, RuntimeError, ValueError):
                    pixels = b""
                if pixels is not None:
                    pending.remove(account)
                    if len(pixels) == 4096:
                        avatars[account] = _avatar_hex(pixels)
            if not pending or time.monotonic() >= deadline:
                break
            await asyncio.sleep(.1)
        return avatars

    def _leave(self):
        self._route = self._nonce = self._browser_nonce = None
        self._expires = 0
        if self.title_join is None:
            _remove(self.title_bridge, JOIN_OFFER, JOIN_CANCEL, JOIN_OPENED)
        with suppress(OSError, RuntimeError):
            self.transport.leave()

    def _browser_cancelled(self, nonce: str) -> bool:
        cancel = _read(self.title_bridge, BROWSER_CANCEL, take=True)
        return cancel == f"1\t{nonce}\tcancel\n".encode("ascii")

    async def receive_invites(self):
        if self.title_join is not None:
            return
        deferred_invite = None
        while not self.pump.done():
            if self._browser_nonce and not self._role and self._browser_cancelled(self._browser_nonce):
                self._leave()
                _status(self.title_bridge, "ready")
            if self._nonce is not None and not self._role:
                opened = _read(self.title_bridge, JOIN_OPENED, take=True)
                cancel = _read(self.title_bridge, JOIN_CANCEL, take=True)
                if opened == f"1\t{self._nonce}\topened\n".encode("ascii"):
                    self._expires = 0
                    _remove(self.title_bridge, JOIN_OFFER)
                if (cancel == f"1\t{self._nonce}\tcancel\n".encode("ascii")
                        or self._expires and self._expires <= time.time()
                        or self.transport.lobby != self._route.lobby):
                    self._leave()
                    _status(self.title_bridge, "ready")
            if self._role or self._nonce:
                deferred_invite = None
            elif deferred_invite is not None:
                lobby, expires = deferred_invite
                if time.monotonic() >= expires:
                    deferred_invite = None
                    if not self._browser_nonce:
                        _status(self.title_bridge, "invite_unavailable")
                elif not self._browser_nonce and not self.transport.waiting_for_lobby_callback(lobby):
                    deferred_invite = None
                    await self.open_lobby(lobby)
                    continue
            try:
                invite = await asyncio.wait_for(self.transport.pending_invites.get(), .2)
            except TimeoutError:
                continue
            if not self._role and not self._nonce:
                # Keep checking cancellation while Steam retires a previous lobby request.
                deferred_invite = invite.lobby, invite.received_at + _DEFERRED_INVITE_TIMEOUT

    async def open_lobby(self, lobby: int, *, browser_nonce: str | None = None,
                         public_listing: PublicLobby | None = None) -> bool:
        if self.title_join is not None:
            return False
        async with self._lock:
            if self._role or self._nonce or self.pump.done():
                return False
            if browser_nonce and self._browser_cancelled(browser_nonce):
                return False
            self._leave()
            self._browser_nonce = browser_nonce
            source = "\tbrowser" if browser_nonce else ""
            _status(self.title_bridge, "joining_lobby")
            try:
                route = await self.transport.join(lobby, public_listing=public_listing)
                if self._role or self.pump.done():
                    self._leave()
                    return False
                if browser_nonce and self._browser_cancelled(browser_nonce):
                    self._leave()
                    _status(self.title_bridge, "ready")
                    return False
                self._route, self._nonce = route, browser_nonce or uuid.uuid4().hex
                self._expires = int(time.time()) + 60
                runtime.write_text(self.title_bridge / JOIN_OFFER,
                                   f"1\t{self._nonce}\t{route.port}\t{self._expires}{source}\n", newline="\n")
                _status(self.title_bridge, "invite_ready")
                return True
            except SteamBuildMismatch as error:
                self._leave()
                if browser_nonce and self._browser_cancelled(browser_nonce):
                    _status(self.title_bridge, "ready")
                    return False
                nonce, expires = browser_nonce or uuid.uuid4().hex, int(time.time()) + 60
                with suppress(OSError):
                    runtime.write_text(self.title_bridge / JOIN_OFFER,
                                       f"2\t{nonce}\t{self.transport.version}\t{error.host_version or '-'}\t{expires}{source}\n",
                                       newline="\n")
                _status(self.title_bridge, "incompatible_build", mod_version=self.transport.version,
                        host_version=error.host_version)
                return False
            except (OSError, ValueError, RuntimeError):
                if browser_nonce and self._browser_nonce is None:
                    return False
                self._leave()
                _status(self.title_bridge, "invite_unavailable")
                return False

    @asynccontextmanager
    async def playing(self, address: str = "", port: int = 0, *, role: str, network_run: Path | None = None,
                      guest_stop_reason: Callable[[], str | None] | None = None):
        self._role = role
        guest_route = None
        try:
            async with AsyncExitStack() as relay:
                async with self._lock:
                    guest_route = self._route_for(address, port, allow_closed=True) if role == "guest" else None
                    # A confirmed Steam endpoint can outlive its relay before the title hands off.
                    # Keep its lobby identity so cleanup can retain a replacement invite.
                    if (guest_route is not None and self.title_join is not None
                            and not self.title_join.route_available(guest_route)):
                        replacement = None
                        for attempt in range(2):
                            try:
                                replacement = await self._reopen_guest_route(guest_route)
                            except SteamLobbyUnavailable:
                                if attempt == 0:
                                    await asyncio.sleep(_HANDOFF_RETRY_DELAY)
                                    continue
                            except (OSError, RuntimeError, ValueError):
                                pass
                            break
                        if replacement is None:
                            raise SteamLobbyChanged("The Steam lobby closed before the game could start.")
                        guest_route = replacement
                    if guest_route is None:
                        self._leave()
                    if role == "guest" and guest_route is None:
                        network_run = None
                    if self.title_join is None:
                        _remove(self.title_bridge, JOIN_OFFER, JOIN_CANCEL, JOIN_OPENED)
                    elif guest_route is None:
                        self.title_join._reset_offers()
                    else:
                        # The title is closing, but a newer accepted invite can
                        # still be needed after this guest session returns.
                        self.title_join._clear_offers()
                        # An initial timing sample can yield while Steam delivers a departure.
                        await relay.enter_async_context(self.transport.maintain_guest_relay(guest_route))
                async with steam_network_report.capture(self.work, network_run, self.transport, role):
                    try:
                        yield guest_route
                    finally:
                        # End guest recovery before the final diagnostics sample.
                        await relay.aclose()
        finally:
            departed = None
            allow_rejoin = False
            if guest_route is not None:
                reason = guest_stop_reason() if guest_stop_reason is not None else None
                # A confirmed guest exit can also have an invite queued for a different lobby.
                if (self.transport.lobby is None or reason in native_session_exit.ORDERLY_REASONS
                        or reason in native_session_exit.GUEST_HOST_END_REASONS
                        or reason in native_session_exit.GUEST_REJOIN_REASONS):
                    departed = guest_route
                    allow_rejoin = (reason in native_session_exit.GUEST_REJOIN_REASONS
                                    and self.transport.guest_can_retry(guest_route.lobby))
            self._leave()
            if self.title_join is not None:
                self.title_join._reset_offers(departed=departed, allow_rejoin=allow_rejoin)
            self._role = None
            if self.title_join is None:
                _status(self.title_bridge, "ready" if not self.pump.done() else "unavailable")

    @asynccontextmanager
    async def host_panel(self, bridge: Path, bind: str, port: int, certificate: str, control, *, access: str,
                         pause_token, native_invite=None):
        address = ip_address(bind)
        if address != ip_address("127.0.0.1") or self.pump.done():
            _status(bridge, "unavailable", reason="loopback_required" if not address.is_loopback else "steam_offline")
            yield
            return
        fingerprint = sha256(certificate.encode("utf-8")).hexdigest()
        panel = asyncio.create_task(self._host_panel(
            bridge, str(address), port, fingerprint, control, access, pause_token, native_invite=native_invite))
        try:
            yield
        finally:
            panel.cancel()
            try:
                with suppress(asyncio.CancelledError):
                    await panel
            finally:
                if native_invite is not None:
                    native_invite.offer_pause_steam_invite(None, "ready")
                else:
                    _remove(bridge, HOST_OFFER, HOST_INVITE)

    async def _host_panel(self, bridge, address, port, fingerprint, control, access, pause_token, *, native_invite=None):
        retry_at = 0.0
        lobby_unavailable = False
        last_offer = None

        async def open_lobby():
            nonlocal retry_at, lobby_unavailable
            try:
                await self.transport.host(port, address=address, fingerprint=fingerprint, access=access)
            except (OSError, ValueError, RuntimeError):
                if not lobby_unavailable:
                    _status(bridge, "lobby_unavailable", access=access)
                lobby_unavailable = True
                return "retry"
            finally:
                retry_at = time.monotonic() + _HOST_LOBBY_RETRY_DELAY
            lobby_unavailable = False
            _status(bridge, "lobby_open", access=access)
            with suppress(OSError):
                control.event("steam_lobby_open", access=access)
            return "ready"

        def publish_offer(token, state):
            nonlocal last_offer
            if (token, state) == last_offer:
                return
            if native_invite is not None:
                if not native_invite.offer_pause_steam_invite(token, state):
                    return
            elif token is None:
                _remove(bridge, HOST_OFFER, HOST_INVITE)
            else:
                try:
                    runtime.write_text(bridge / HOST_OFFER, f"1\t{token}\t{state}\n", newline="\n")
                except OSError:
                    return
            last_offer = token, state

        def take_invite(token):
            if native_invite is not None:
                return token is not None and native_invite.take_pause_steam_invite(token)
            request = _read(bridge, HOST_INVITE, take=True)
            return token is not None and request == f"1\t{token}\tinvite\n".encode("ascii")

        _status(bridge, "opening_lobby", access=access)
        offer_state = await open_lobby()
        while not self.pump.done():
            token = pause_token()
            if self.transport.lobby is None:
                offer_state = "retry"
            elif offer_state in ("friends", "overlay"):
                offer_state = "friends" if self.transport.friends_can_join else "overlay"
            publish_offer(token, offer_state)
            if take_invite(token):
                try:
                    publish_offer(token, "opening")
                    offer_state = await open_lobby() if self.transport.lobby is None else "ready"
                    if offer_state == "ready" and (native_invite is None or pause_token() == token):
                        overlay = self.transport.show_invites()
                        offer_state = "ready"
                        if not overlay:
                            offer_state = "friends" if self.transport.friends_can_join else "overlay"
                        _status(bridge, "lobby_open", access=access, overlay=overlay)
                except (OSError, ValueError, RuntimeError):
                    offer_state = "overlay"
                    _status(bridge, "invite_unavailable", access=access)
                    with suppress(OSError):
                        control.event("steam_invite_unavailable")
                finally:
                    publish_offer(pause_token(), offer_state)
            elif (self.transport.lobby is None and time.monotonic() >= retry_at
                  and not self.transport.waiting_for_lobby_callback(None)):
                # Steam membership can end while the campaign listener is still running.
                # Publish a replacement on that listener without restarting the save.
                offer_state = await open_lobby()
                publish_offer(pause_token(), offer_state)
            await asyncio.sleep(.15)
        publish_offer(None, offer_state)
        _status(bridge, "unavailable", reason="steam_offline")


@asynccontextmanager
async def installed_steam(work: Path, bridge: Path, argv, *, enabled: bool, native_title: bool = False):
    """Keep Steam failures optional so Direct IP can start in ordinary installations."""
    if not native_title:
        _remove(bridge, AVAILABLE)
    if not enabled:
        yield None
        return
    from .steam_transport import SteamTransport, parse_launch_lobby
    from .steamworks import Steamworks

    path = runtime.content_root(work) / STEAM_DLL
    try:
        if _exact_existing(path, directory=False) != path or path.stat().st_size > 2**20:
            raise ValueError("Unexpected Steamworks redistributable")
        if sha256(path.read_bytes()).hexdigest() != STEAM_DLL_SHA256:
            raise ValueError("Unverified Steamworks redistributable")
        # Native forms qualify stock before using a lobby or starting a listener.
        build = (runtime.advertised_staged_build(work) if native_title else runtime.staged_build(work))
        metadata = runtime.read_json(runtime.stage_manifest(runtime.content_root(work)))
        version = runtime.release_version(metadata) or f"dev-{build[:7]}"
        api = Steamworks.open(path)
    except (OSError, ValueError, RuntimeError):
        if not native_title:
            _status(bridge, "unavailable", reason="steam_initialization")
        yield None
        return

    transport = SteamTransport(api, build=build, version=version)
    pump = asyncio.create_task(transport.run())
    session = SteamSession(transport, bridge, pump, work=work, native_title=native_title)
    try:
        cold_lobby = parse_launch_lobby(argv)
        with suppress(OSError, ValueError, RuntimeError):
            steam_lobby = parse_launch_lobby(shlex.split(api.launch_command_line(), posix=False))
            if steam_lobby is not None:
                cold_lobby = steam_lobby if cold_lobby in (None, steam_lobby) else None
        if cold_lobby is not None:
            transport.queue_invite(cold_lobby)
        if native_title:
            yield session
            return
        _remove(bridge, BROWSER_CANCEL)
        _status(bridge, "ready")
        with suppress(OSError):
            runtime.write_text(bridge / AVAILABLE, "1\n", newline="\n")
        inbox = asyncio.create_task(session.receive_invites())
        browser = asyncio.create_task(steam_browser.serve(bridge, transport, session.open_lobby, pump))
        try:
            yield session
        finally:
            browser.cancel()
            inbox.cancel()
            with suppress(asyncio.CancelledError):
                await inbox
            with suppress(asyncio.CancelledError):
                await browser
    finally:
        if not native_title:
            _remove(bridge, AVAILABLE, BROWSER_CANCEL)
        session._leave()
        pump.cancel()
        with suppress(asyncio.CancelledError, OSError, RuntimeError, ValueError):
            await pump
        transport.close()

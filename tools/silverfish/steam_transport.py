"""Carry the existing QUIC datagrams over Steam's private session transport."""

from __future__ import annotations

import asyncio
from collections.abc import Callable, Sequence
from contextlib import asynccontextmanager, contextmanager, nullcontext, suppress
from dataclasses import dataclass
import ipaddress
import re
import secrets
import struct
import time
from typing import TYPE_CHECKING

from .runtime import MOD_VERSION
from .steamworks import LOBBY_CHAT_UPDATE
from .udp_socket import ignore_peer_resets

if TYPE_CHECKING:
    from .steamworks import Steamworks


_LOOPBACK = "127.0.0.1"
_METADATA_KEY = "silverfishcoop"
_METADATA_VERSION = "1"
_PUBLIC_KEY = "silverfishcoop-public"
_PUBLIC_WITHDRAWN = "0"
_HOST_NAME = "silverfishcoop-host"
_BUILD_KEY = "silverfishcoop-build"
_FINGERPRINT = re.compile(r"[0-9a-f]{64}")
_DISCOVERY_MARKER = re.compile(rf"{_METADATA_VERSION}:([1-9][0-9]{{0,19}}):({_FINGERPRINT.pattern})")
_HEADER = struct.Struct("!4sQQ")
_ROSTER_UPDATE = struct.Struct("<QQQI4x")
_ROSTER_ENTERED = 0x01
_ROSTER_LEFT = 0x02
_ROSTER_DISCONNECTED = 0x04
_ROSTER_DENIED = 0x08 | 0x10  # Kicked or banned.
_ROSTER_EXIT = _ROSTER_LEFT | _ROSTER_DENIED
_ROSTER_DEPARTURE = _ROSTER_EXIT | _ROSTER_DISCONNECTED
_MAGIC = b"SFQ1"
_MAX_PACKET = 4096 - _HEADER.size
_MAX_MEMBERS = 5
_PUBLIC_LIMIT = 12
_MAX_PEER_FLOWS = 16
_MAX_OPENING_PACKETS = 8
_MAX_MEASURED_PEERS = 16
_RECEIVE_FILTER_REASONS = ("size", "peer", "header", "lobby")
_FLOW_IDLE = 45.0
_LOBBY_TIMEOUT = 12.0
_LOBBY_CALL_REUSE_GRACE = 12.0
_MAX_TRACKED_LOBBY_CALLS = 16
_LOBBY_RETRY_INTERVAL = 1.0
_LOBBY_RETRY_MAX_INTERVAL = 5.0
_LOBBY_ENTER_RETRYABLE = {5, 15}  # Unexpected error, rate limited.
_SEARCH_TIMEOUT = 21.0  # Steam gives RequestLobbyList up to 20 seconds.
_POLL_INTERVAL = .01
_ACTIVE_RECEIVE_POLL_INTERVAL = .00125
_MAX_DRAIN_BATCHES = 4
_ROSTER_INTERVAL = .25
_JOIN_PRESENCE_RETRY_INTERVAL = 1.
_RELAY_ABSENCE_GRACE = .75
_GUEST_ROSTER_READ_GRACE = 3.
_CALLBACK_INVITE = 333
_CALLBACK_FRIEND_JOIN = 337
_CALLBACK_ENTER = 504
_CALLBACK_MATCH_LIST = 510
_CALLBACK_CREATED = 513
_CALLBACK_SESSION_REQUEST = 1251


class SteamTransportError(RuntimeError):
    """A Steam lobby or relay failure safe to show in the game UI."""


class SteamLobbyUnavailable(SteamTransportError):
    """Steam can retry the same lobby request after a temporary failure."""


class SteamLobbyChanged(SteamTransportError):
    """A public listing no longer identifies the lobby that Steam opened."""


class SteamBuildMismatch(SteamTransportError):
    def __init__(self, host_version: str | None):
        self.host_version = host_version
        super().__init__("The Steam lobby requires a matching Silverfish Co-op build.")


def _steam_id(value: object) -> bool:
    return type(value) is int and 0 < value < 2**64


def parse_launch_lobby(argv: Sequence[str]) -> int | None:
    """Read the lobby Steam passed when it launched the game from an invite."""
    arguments = [index for index, value in enumerate(argv) if value == "+connect_lobby"]
    if len(arguments) != 1 or arguments[0] + 1 >= len(argv):
        return None
    value = argv[arguments[0] + 1]
    if not 1 <= len(value) <= 20 or not value.isascii() or not value.isdecimal():
        return None
    lobby = int(value)
    return lobby if _steam_id(lobby) else None


@dataclass(frozen=True, slots=True)
class SteamRoute:
    lobby: int
    peer_id: int
    host: str
    port: int
    fingerprint: str


@dataclass(frozen=True, slots=True)
class SteamInvite:
    lobby: int
    received_at: float
    current_lobby: int | None


@dataclass(frozen=True, slots=True)
class PublicLobby:
    lobby: int
    host_name: str
    version: str | None
    compatible: bool
    owner: int
    fingerprint: str
    build_pending: bool = False

    @property
    def can_attempt_join(self) -> bool:
        return self.compatible or self.build_pending


@dataclass(slots=True)
class _LobbyCall:
    callback: int
    lobby: int | None
    result: asyncio.Future[int]
    reuse_until: float


@dataclass(slots=True)
class _GuestFlow:
    source: tuple[str, int]
    seen: float


@dataclass(slots=True)
class _HostFlow:
    transport: asyncio.DatagramTransport
    seen: float


@dataclass(slots=True)
class _PeerTraffic:
    sent_messages: int = 0
    sent_bytes: int = 0
    received_messages: int = 0
    received_bytes: int = 0


@dataclass(slots=True)
class _OpeningHostFlow:
    packets: list[bytes]
    task: asyncio.Task[None] | None = None


class _Udp(asyncio.DatagramProtocol):
    def __init__(self, receive: Callable[[bytes, tuple[str, int]], None]) -> None:
        self.receive = receive

    def datagram_received(self, data: bytes, address: tuple[str, int]) -> None:
        self.receive(data, address)

    def error_received(self, exc: Exception) -> None:
        # QUIC handles loss while the local connection changes or closes.
        pass


class SteamTransport:
    """Own one lobby and loopback tunnel on the embedded worker's event loop."""

    def __init__(self, api: Steamworks, *, build: str, version: str) -> None:
        if not _FINGERPRINT.fullmatch(build) or not MOD_VERSION.fullmatch(version):
            raise ValueError("A Silverfish Co-op build and version are required")
        self.api = api
        self._build, self.version = build, version
        self.pending_invites: asyncio.Queue[SteamInvite] = asyncio.Queue(maxsize=4)
        self.lobby: int | None = None
        self._guest_lobby_left: int | None = None
        self._running_guest_route: SteamRoute | None = None
        self._running_guest_departure = asyncio.Event()
        self._local_lobby_exit: tuple[int, float] | None = None
        self._local_absent_since: float | None = None
        self._peer_lobby_exits: dict[tuple[int, int], float] = {}
        self._owner_absent_since: float | None = None
        self._guest_roster_incomplete_since: float | None = None
        self._host: tuple[str, int] | None = None
        self._guest: asyncio.DatagramTransport | None = None
        self._owner: int | None = None
        self._members: set[int] = set()
        self._sessions: set[int] = set()
        self._missing_relay_peers: dict[int, float] = {}
        self._host_flows: dict[tuple[int, int], _HostFlow] = {}
        self._opening_host_flows: dict[tuple[int, int], _OpeningHostFlow] = {}
        self._guest_flows: dict[int, _GuestFlow] = {}
        self._guest_sources: dict[tuple[str, int], int] = {}
        self._calls: dict[int, _LobbyCall] = {}
        self._search: tuple[int, asyncio.Future] | None = None
        self._opening: _LobbyCall | None = None
        self._joining_guest: int | None = None
        self._join_presence = False
        self._join_presence_target: int | None = None
        self._join_presence_retry_at: float | None = None
        self._public_lobby = False
        self._closed = False
        self._running = False
        self._generation = 0
        self._roster_at = 0.0
        self.sent_messages = self.sent_bytes = 0
        self.received_messages = self.received_bytes = 0
        self._peer_traffic: dict[int, _PeerTraffic] | None = None
        self._sdk_receive_queue: dict[str, int] = {}
        self._relay_timing: dict[str, int] | None = None
        self._receive_filters: dict[str, int] | None = None
        self._pressure = {
            "send_rejected_messages": 0, "send_rejected_bytes": 0,
            "full_receive_batches": 0, "receive_drain_budget_hits": 0,
            "receive_unforwarded_messages": 0, "receive_unforwarded_bytes": 0,
        }

    def traffic_counters(self) -> tuple[int, int, int, int, int]:
        """Steam message counts and bytes, including this tunnel's header."""
        return (self.sent_messages, self.sent_bytes, self.received_messages, self.received_bytes,
                len(self._members))

    def pressure_counters(self) -> dict[str, int]:
        """Cumulative SDK rejections, poll pressure, and local delivery losses."""
        return self._pressure | self._sdk_receive_queue | (self._receive_filters or {}) | (self._relay_timing or {})

    @contextmanager
    def measure_peer_traffic(self):
        measure_queue = getattr(self.api, "measure_receive_queue", None)
        with (measure_queue() if measure_queue else nullcontext({})) as counters:
            self._sdk_receive_queue = counters
            self._peer_traffic = {}
            self._receive_filters = {f"receive_filtered_{reason}_{unit}": 0
                                     for reason in _RECEIVE_FILTER_REASONS for unit in ("messages", "bytes")}
            self._relay_timing = {
                "relay_lobby_work_ns": 0, "relay_receive_work_ns": 0, "relay_forward_work_ns": 0,
                "relay_turns_over_5ms": 0,
            }
            try:
                yield
            finally:
                self._sdk_receive_queue = {}
                self._peer_traffic = None
                self._receive_filters = None
                self._relay_timing = None

    def _peer_totals(self, peer: int) -> _PeerTraffic:
        peers = self._peer_traffic
        if (totals := peers.get(peer)) is not None:
            return totals
        if len(peers) >= _MAX_MEASURED_PEERS:
            peer = 0
            if (totals := peers.get(peer)) is not None:
                return totals
        totals = peers[peer] = _PeerTraffic()
        return totals

    def peer_traffic_counters(self) -> dict[str, tuple[int, int, int, int]]:
        """Number peers by their first measured message without exposing Steam IDs."""
        return {
            str(index) if peer else "other": (
                totals.sent_messages, totals.sent_bytes, totals.received_messages, totals.received_bytes
            )
            for index, (peer, totals) in enumerate((self._peer_traffic or {}).items(), 1)
        }

    def _reusable_lobby_call(self) -> _LobbyCall | None:
        pending = next(reversed(self._calls.values()), None)
        return pending if pending is not None and time.monotonic() < pending.reuse_until else None

    def waiting_for_lobby_callback(self, requested: int | None) -> bool:
        pending = self._opening or self._reusable_lobby_call()
        return pending is not None and (requested is None or pending.lobby != requested or not pending.result.done())

    @property
    def friends_can_join(self) -> bool:
        return self.lobby is not None and self._join_presence

    def _sync_join_presence(self, now: float) -> None:
        if self._join_presence_retry_at is None or now < self._join_presence_retry_at:
            return
        self._join_presence_retry_at = now + _JOIN_PRESENCE_RETRY_INTERVAL
        # Presence is optional to the relay. Steamworks clears only a
        # connect value previously published by this mod.
        with suppress(OSError, RuntimeError, ValueError):
            if self.api.set_join_presence(self._join_presence_target):
                self._join_presence = self._join_presence_target is not None
                self._join_presence_retry_at = None

    async def _lobby_call(self, requested: int | None, *, access: str = "friends") -> int:
        if self._closed or self._opening or self.lobby is not None:
            raise SteamTransportError("A Steam lobby is already active or opening.")
        pending = self._reusable_lobby_call()
        if pending is not None and (requested is None or pending.lobby != requested or not pending.result.done()):
            raise SteamLobbyUnavailable("Steam is still finishing a previous lobby request.")
        if requested is None or requested != self._guest_lobby_left:
            self._peer_lobby_exits.clear()
        future = asyncio.get_running_loop().create_future()
        if pending is not None:
            # Steam gives the user one regular lobby membership. A retry for
            # the same lobby can wait on the existing call without racing it.
            pending.result = future
        else:
            handle = self.api.create_lobby(access=access) if requested is None else self.api.join_lobby(requested)
            if not handle:
                raise SteamLobbyUnavailable("Steam could not start the lobby request.")
            # An SDK call with no result eventually stops blocking new offers.
            # Retain old handles so a late success can settle or leave its lobby.
            if len(self._calls) >= _MAX_TRACKED_LOBBY_CALLS:
                del self._calls[next(iter(self._calls))]
            pending = self._calls[handle] = _LobbyCall(
                _CALLBACK_CREATED if requested is None else _CALLBACK_ENTER, requested, future,
                time.monotonic() + _LOBBY_TIMEOUT + _LOBBY_CALL_REUSE_GRACE,
            )
        self._opening = pending
        generation = self._generation
        adopted = False
        try:
            lobby = await asyncio.wait_for(future, _LOBBY_TIMEOUT)
            if generation != self._generation:
                raise SteamTransportError("The Steam lobby request was cancelled.")
            adopted = True
            return lobby
        except TimeoutError as error:
            # Keep its handle until dispatch so a late success can leave its lobby.
            raise SteamLobbyUnavailable("Steam did not answer the lobby request.") from error
        finally:
            self._opening = None
            # Cancellation can land after Steam grants membership and before
            # host() or join() stores the lobby. The completed future owns it until then.
            if (not adopted and not self._closed and future.done() and not future.cancelled()
                    and future.exception() is None):
                self.api.leave_lobby(future.result())

    async def host(self, port: int, *, address: str = _LOOPBACK, fingerprint: str, access: str = "friends") -> int:
        """Publish the chosen Steam lobby for an already bound local QUIC listener."""
        try:
            endpoint = ipaddress.IPv4Address(address)
            if endpoint.is_unspecified:
                endpoint = ipaddress.IPv4Address(_LOOPBACK)
        except (ValueError, TypeError) as error:
            raise SteamTransportError("Steam relay hosting requires an IPv4 listener.") from error
        if (
            endpoint.is_multicast
            or endpoint == ipaddress.IPv4Address("255.255.255.255")
            or type(port) is not int
            or not 0 < port < 65536
        ):
            raise SteamTransportError("Steam relay hosting requires a valid local endpoint.")
        if not isinstance(fingerprint, str) or not _FINGERPRINT.fullmatch(fingerprint):
            raise SteamTransportError("Steam relay hosting requires a campaign identity.")
        if access not in ("invite", "friends", "public"):
            raise SteamTransportError("Choose a Steam lobby access mode.")
        lobby = await self._lobby_call(None, access=access)
        self.lobby = lobby
        generation = self._generation
        try:
            members = await self._wait_for_host_membership(lobby, generation)
            owner = self.api.local_id
            if (not self.api.set_lobby_data(lobby, _BUILD_KEY, f"{self.version}:{self._build}")
                    or not self.api.set_lobby_data(lobby, _METADATA_KEY,
                                                   f"{_METADATA_VERSION}:{owner}:{fingerprint}")):
                raise SteamTransportError("Steam could not publish the co-op lobby.")
            self._owner, self._members = owner, members
            self._host = (str(endpoint), port)
            if access == "public":
                host_name = self._display_name(self.api.persona_name())
                if (not self.api.set_lobby_data(lobby, _HOST_NAME, host_name)
                        or not self.api.set_lobby_data(lobby, _PUBLIC_KEY, _METADATA_VERSION)):
                    raise SteamTransportError("Steam could not list the public co-op lobby.")
                self._public_lobby = True
            if access != "invite":
                self._join_presence_target = lobby
                self._join_presence_retry_at = now = time.monotonic()
                self._sync_join_presence(now)
            return lobby
        except BaseException:
            if generation == self._generation:
                self.leave()
            raise

    async def _wait_for_host_membership(self, lobby: int, generation: int) -> set[int]:
        local = self.api.local_id
        deadline = time.monotonic() + _LOBBY_TIMEOUT
        while generation == self._generation and self.lobby == lobby:
            owner = self.api.lobby_owner(lobby)
            if owner and owner != local:
                raise SteamLobbyChanged("The new Steam lobby has a different owner.")
            if owner == local:
                members = set(self.api.lobby_members(lobby))
                if (local in members and len(members) <= _MAX_MEMBERS and all(map(_steam_id, members))
                        and self.api.lobby_owner(lobby) == local):
                    return members

            # The create result can arrive before Steam populates the member list.
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise SteamLobbyUnavailable("Steam has not confirmed the new lobby membership yet.")
            await asyncio.sleep(min(_ROSTER_INTERVAL, remaining))
        raise SteamLobbyChanged("The Steam lobby closed before hosting was ready.")

    @staticmethod
    def _display_name(value: str) -> str:
        return "".join(char for char in value if char.isprintable()).strip()[:26] or "Silverfish player"

    def _lobby_build(self, metadata: str) -> tuple[str | None, bool]:
        version, _, fingerprint = metadata.partition(":")
        if not MOD_VERSION.fullmatch(version) or not _FINGERPRINT.fullmatch(fingerprint):
            return None, False
        return version, (version, fingerprint) == (self.version, self._build)

    async def public_lobbies(self) -> tuple[PublicLobby, ...]:
        if self._closed or self._search is not None or self._opening or self.lobby is not None:
            raise SteamTransportError("The Steam lobby browser is unavailable.")
        future = asyncio.get_running_loop().create_future()
        handle = self.api.request_lobbies(_PUBLIC_KEY, _METADATA_VERSION, limit=_PUBLIC_LIMIT)
        self._search = handle, future
        try:
            async with asyncio.timeout(_SEARCH_TIMEOUT):
                return await future
        except TimeoutError as error:
            raise SteamTransportError("Steam did not return a lobby list.") from error
        finally:
            self._search = None
            self.api.discard_lobby_search(handle)

    def _lobby_results(self, data: bytes) -> tuple[PublicLobby, ...]:
        if len(data) != 4:
            raise SteamTransportError("Steam did not return a lobby list.")
        count, = struct.unpack("<I", data)
        results = []
        for lobby in dict.fromkeys(self.api.list_lobbies(min(count, _PUBLIC_LIMIT))):
            if not _steam_id(lobby) or self.api.lobby_data(lobby, _PUBLIC_KEY) != _METADATA_VERSION:
                continue
            # Steam only exposes GetLobbyOwner to members. join() verifies the owner after entry.
            marker = _DISCOVERY_MARKER.fullmatch(self.api.lobby_data(lobby, _METADATA_KEY))
            if marker and _steam_id(host_id := int(marker[1])) and host_id != self.api.local_id:
                build = self.api.lobby_data(lobby, _BUILD_KEY)
                version, compatible = self._lobby_build(build)
                # A search can identify a lobby before its build data arrives.
                # Joining still checks the full build before opening a relay.
                results.append(PublicLobby(lobby, self._display_name(self.api.lobby_data(lobby, _HOST_NAME)),
                                           version, compatible, host_id, marker[2], build_pending=not build))
        return tuple(results)

    async def _wait_for_guest_membership(self, lobby: int, generation: int, *,
                                         public_listing: PublicLobby | None,
                                         recovering: SteamRoute | None) -> tuple[int, str]:
        expected = None
        if public_listing is not None:
            expected = public_listing.owner, public_listing.fingerprint
        elif recovering is not None:
            expected = recovering.peer_id, recovering.fingerprint
        deadline = time.monotonic() + _LOBBY_TIMEOUT
        while generation == self._generation and self.lobby == lobby:
            owner = self.api.lobby_owner(lobby)
            marker = self.api.lobby_data(lobby, _METADATA_KEY)
            identity = _DISCOVERY_MARKER.fullmatch(marker)
            advertised = (int(identity[1]), identity[2]) if identity else None
            if (owner and (not _steam_id(owner) or owner == self.api.local_id)
                    or marker and (advertised is None or not _steam_id(advertised[0])
                                   or advertised[0] == self.api.local_id)):
                raise SteamTransportError("The Steam lobby is not a compatible Silverfish co-op session.")
            campaign = expected or advertised
            if campaign is not None and self._owner_exit_confirmed(lobby, campaign[0]):
                raise SteamLobbyChanged("The Steam lobby closed while preparing the game connection.")
            if expected is not None and ((owner and owner != expected[0])
                                         or (advertised is not None and advertised != expected)):
                if recovering is not None:
                    raise SteamLobbyChanged("This Steam lobby no longer identifies the campaign you left.")
                raise SteamLobbyChanged("This Steam lobby changed while you were browsing.")
            if owner and advertised is not None and owner != advertised[0]:
                raise SteamTransportError("The Steam lobby is not a compatible Silverfish co-op session.")

            build = self.api.lobby_data(lobby, _BUILD_KEY)
            if build:
                version, compatible = self._lobby_build(build)
                if not compatible:
                    raise SteamBuildMismatch(version)
            public = self.api.lobby_data(lobby, _PUBLIC_KEY)
            if public == _PUBLIC_WITHDRAWN or public_listing is not None and public and public != _METADATA_VERSION:
                raise SteamLobbyChanged("This Steam lobby is no longer available.")
            # A previously listed lobby can still be loading this field after entry.
            public_ready = public_listing is None or public == _METADATA_VERSION
            if owner and advertised is not None and build and public_ready:
                members = set(self.api.lobby_members(lobby))
                if (len(members) <= _MAX_MEMBERS and all(map(_steam_id, members))
                        and {owner, self.api.local_id} <= members and self.api.lobby_owner(lobby) == owner):
                    self._owner, self._members = owner, members
                    return advertised

            # Steam may announce successful entry before all lobby data is populated.
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise SteamLobbyUnavailable("Steam has not provided the lobby details yet.")
            await asyncio.sleep(min(_ROSTER_INTERVAL, remaining))
        raise SteamLobbyChanged("The Steam lobby closed while preparing the game connection.")

    async def join(self, lobby: int, *, public_listing: PublicLobby | None = None,
                   recovering: SteamRoute | None = None) -> SteamRoute:
        """Join a Steam lobby and bind the local endpoint for catalogue and gameplay."""
        if (not _steam_id(lobby) or public_listing is not None and public_listing.lobby != lobby
                or recovering is not None and recovering.lobby != lobby):
            raise SteamTransportError("The Steam invite has an invalid lobby.")
        lobby = await self._lobby_call(lobby)
        self.lobby = self._joining_guest = lobby
        generation = self._generation
        retained = (recovering is not None and recovering is self._running_guest_route
                    and self._guest_lobby_left == lobby and self._guest is not None and public_listing is None)
        try:
            owner, fingerprint = await self._wait_for_guest_membership(
                lobby, generation, public_listing=public_listing, recovering=recovering,
            )
            if retained:
                self._guest_lobby_left = None
                return recovering
            transport, _ = await asyncio.get_running_loop().create_datagram_endpoint(
                lambda: _Udp(self._guest_udp), local_addr=(_LOOPBACK, 0),
            )
            ignore_peer_resets(transport)
            if generation != self._generation:
                transport.abort()
                raise SteamTransportError("The Steam lobby was closed before the relay was ready.")
            self._guest = transport
            self._guest_lobby_left = None
            return SteamRoute(lobby, owner, _LOOPBACK, transport.get_extra_info("sockname")[1], fingerprint)
        except (SteamLobbyUnavailable, asyncio.CancelledError):
            if generation == self._generation:
                # A title draft can retry its verified lobby even though it
                # no longer owns a UDP socket from the previous membership.
                self._release_lobby(retain_guest=retained, retry_lobby=lobby if recovering is not None else None)
            raise
        except BaseException:
            if generation == self._generation:
                self.leave()
            raise
        finally:
            if generation == self._generation:
                self._joining_guest = None

    def show_invites(self) -> bool:
        if self.lobby is None or self._host is None:
            raise SteamTransportError("Start a Steam lobby before inviting friends.")
        opened = self.api.show_invites(self.lobby)
        if not opened and not self._join_presence:
            raise SteamTransportError("Steam could not open invites or publish Join Game.")
        return opened

    def peer_profile(self, address: tuple[str, int]) -> tuple[str, str] | None:
        if self._host is None or address[0] != _LOOPBACK:
            return None
        for (peer, _), flow in self._host_flows.items():
            if flow.transport.get_extra_info("sockname") == address and self._allowed(peer):
                name = ""
                with suppress(OSError, RuntimeError):
                    name = self.api.friend_name(peer)
                name = "".join(char for char in name if char.isprintable()).strip()[:64].rstrip()
                return str(peer), name or "Steam player"
        return None

    @asynccontextmanager
    async def maintain_guest_relay(self, route: SteamRoute):
        """Keep the running game's UDP address across a confirmed, recoverable departure."""
        self._running_guest_route = route
        self._running_guest_departure.clear()
        recovery = asyncio.create_task(self._recover_running_guest(route))
        try:
            yield
        finally:
            self._running_guest_route = None
            recovery.cancel()
            with suppress(asyncio.CancelledError):
                await recovery

    async def _recover_running_guest(self, route: SteamRoute) -> None:
        while True:
            await self._running_guest_departure.wait()
            self._running_guest_departure.clear()
            if self.lobby is not None or self._guest_lobby_left != route.lobby:
                continue
            retry_delay = _LOBBY_RETRY_INTERVAL
            try:
                while self.lobby is None and self._guest_lobby_left == route.lobby:
                    try:
                        replacement = await self.join(route.lobby, recovering=route)
                    except SteamLobbyUnavailable:
                        # Keep the socket until the guest's normal reconnect window ends.
                        await asyncio.sleep(retry_delay)
                        retry_delay = min(retry_delay * 2, _LOBBY_RETRY_MAX_INTERVAL)
                    else:
                        if replacement == route:
                            break
                        self.leave()
                        return
            except (OSError, RuntimeError, ValueError):
                self.leave()
                return

    def leave(self) -> None:
        self._release_lobby()

    def _release_lobby(self, *, retain_guest: bool = False, retry_lobby: int | None = None) -> None:
        self._generation += 1
        self._guest_lobby_left = retry_lobby
        self._local_lobby_exit = None
        self._local_absent_since = None
        self._peer_lobby_exits = {
            key: expires for key, expires in self._peer_lobby_exits.items() if key[0] == retry_lobby
        }
        self._owner_absent_since = None
        self._guest_roster_incomplete_since = None
        self._joining_guest = None
        lobby, self.lobby = self.lobby, None
        for call in self._calls.values():
            if not call.result.done():
                call.result.set_exception(SteamTransportError("The Steam lobby request was cancelled."))
        # Queued datagrams belong to the retired route. Cancel them so a pending
        # Windows write cannot hold the old socket open.
        if not retain_guest:
            if self._guest is not None:
                self._guest.abort()
                self._guest = None
            self._guest_flows.clear()
            self._guest_sources.clear()
        for flow in self._host_flows.values():
            flow.transport.abort()
        self._host_flows.clear()
        for key in tuple(self._opening_host_flows):
            self._cancel_opening_host_flow(key)
        self._members.clear()
        self._missing_relay_peers.clear()
        self._owner = None
        had_presence = self._join_presence_target is not None
        self._join_presence = False
        self._join_presence_target = None
        if had_presence:
            self._join_presence_retry_at = now = time.monotonic()
            self._sync_join_presence(now)
        public, self._public_lobby = self._public_lobby, False
        self._host = None
        for peer in self._sessions:
            self.api.close_messages(peer)
        self._sessions.clear()
        if lobby is not None:
            if public:
                # Other Steam members can keep this lobby alive after the host leaves.
                with suppress(OSError, RuntimeError, ValueError):
                    if self.api.lobby_owner(lobby) == self.api.local_id:
                        self.api.set_lobby_data(lobby, _PUBLIC_KEY, _PUBLIC_WITHDRAWN)
            self.api.leave_lobby(lobby)

    def close(self) -> None:
        if not self._closed:
            self._closed = True
            try:
                self.leave()
            finally:
                self.api.close()

    def _allowed(self, peer: int | None) -> bool:
        return (
            self.lobby is not None
            and self.api.local_id in self._members
            and peer != self.api.local_id
            and peer in self._members
            and (self._host is not None or peer == self._owner)
        )

    def guest_can_retry(self, lobby: int) -> bool:
        return (self._guest is not None and self.lobby == lobby
                or self.lobby is None and self._guest_lobby_left == lobby)

    def _depart_local(self, *, allow_retry: bool) -> None:
        lobby = self.lobby if allow_retry and self._guest is not None else None
        keep_endpoint = (lobby is not None and self._running_guest_route is not None
                         and self._running_guest_route.lobby == lobby)
        self._release_lobby(retain_guest=keep_endpoint, retry_lobby=lobby)
        if keep_endpoint:
            self._running_guest_departure.set()

    def _owner_exit_confirmed(self, lobby: int, expected_owner: int, members: set[int] | None = None) -> bool:
        key = lobby, expected_owner
        expires = self._peer_lobby_exits.get(key)
        if expires is None:
            return False
        if time.monotonic() >= expires:
            del self._peer_lobby_exits[key]
            return False
        # Steam's owner lookup can go empty before the membership list settles.
        observed = members if members is not None else set(self.api.lobby_members(lobby))
        return (self.api.local_id in observed and expected_owner not in observed
                and len(observed) <= _MAX_MEMBERS and all(map(_steam_id, observed)))

    def _refresh_roster(self, *, departed: int | None = None, change: int = 0) -> None:
        if self.lobby is None:
            return
        if self._owner is None:
            return
        owner = self.api.lobby_owner(self.lobby)
        if _steam_id(owner) and owner != self._owner:
            # Steam may transfer lobby ownership, but it cannot migrate the campaign host.
            self.leave()
            return
        members = set(self.api.lobby_members(self.lobby)) if owner == self._owner else set()
        local = self.api.local_id
        now = time.monotonic()
        if change & _ROSTER_DEPARTURE and departed == local:
            # A chat update can arrive before membership changes in the roster API.
            self._local_lobby_exit = change, now + _RELAY_ABSENCE_GRACE
        if self._local_lobby_exit is not None:
            local_change, expires = self._local_lobby_exit
            # Confirm the departure using a populated roster or a lost owner lookup.
            left = local not in members and (bool(members) or owner != self._owner)
            if now >= expires:
                self._local_lobby_exit = None
            elif left:
                allow_retry = bool(local_change & (_ROSTER_LEFT | _ROSTER_DISCONNECTED)
                                   and not local_change & _ROSTER_DENIED)
                self._depart_local(allow_retry=allow_retry)
                return
        if self._owner_exit_confirmed(self.lobby, self._owner, members if owner else None):
            self.leave()
            return
        # Confirm silent membership loss using consecutive populated, valid
        # rosters. A host can still be reported as owner after it disappears
        # from the roster.
        roster_valid = 0 < len(members) <= _MAX_MEMBERS and all(map(_steam_id, members))
        owner_present = roster_valid and owner in members
        local_present = roster_valid and local in members
        if self._guest is not None and not (owner_present and local_present):
            # Incomplete reads can omit both endpoints or alternate which one
            # is missing. Only a usable roster ends this guest outage.
            if self._guest_roster_incomplete_since is None:
                self._guest_roster_incomplete_since = now
            elif now - self._guest_roster_incomplete_since >= _GUEST_ROSTER_READ_GRACE:
                self._depart_local(allow_retry=True)
                return
        else:
            self._guest_roster_incomplete_since = None
        guest_departure = owner_present and self._guest is not None
        host_departure = roster_valid and self._host is not None
        if not local_present and (guest_departure or host_departure):
            if self._local_absent_since is None:
                self._local_absent_since = now
            elif now - self._local_absent_since >= _RELAY_ABSENCE_GRACE:
                self._depart_local(allow_retry=guest_departure)
                return
        else:
            self._local_absent_since = None
        if local_present and not owner_present and self._guest is not None:
            # Steam can keep reporting the owner while the populated guest roster
            # omits that host. Let the title draft or running guest recover the
            # same lobby if the omission persists.
            if self._owner_absent_since is None:
                self._owner_absent_since = now
            elif now - self._owner_absent_since >= _RELAY_ABSENCE_GRACE:
                self._depart_local(allow_retry=True)
                return
        else:
            self._owner_absent_since = None
        if not owner_present or not local_present:
            # Suspend forwarding until Steam returns a complete roster. Keep the
            # UDP endpoints so QUIC can resume on the same route.
            self._members = set()
            return
        self._members = members
        missing = self._sessions - members
        missing.update(peer for peer, _ in self._host_flows if peer not in members)
        for peer in self._missing_relay_peers.keys() - missing:
            del self._missing_relay_peers[peer]
        confirmed = set()
        for peer in missing:
            # A short roster can still contain the host and the local player.
            # Suspend that peer's traffic now and give its existing route time to recover.
            since = self._missing_relay_peers.setdefault(peer, now)
            if peer == departed or now - since >= _RELAY_ABSENCE_GRACE:
                confirmed.add(peer)
                del self._missing_relay_peers[peer]
        for peer in self._sessions & confirmed:
            self.api.close_messages(peer)
            self._sessions.remove(peer)
        for key, flow in list(self._host_flows.items()):
            if key[0] in confirmed:
                flow.transport.abort()
                del self._host_flows[key]
        for key in tuple(self._opening_host_flows):
            if key[0] not in members:
                self._cancel_opening_host_flow(key)

    def _send(self, peer: int, token: int, payload: bytes) -> None:
        if self._allowed(peer) and 0 < len(payload) <= _MAX_PACKET:
            packet = _HEADER.pack(_MAGIC, self.lobby, token) + payload
            if self.api.send_datagram(peer, packet):
                self.sent_messages += 1
                self.sent_bytes += len(packet)
                if self._peer_traffic is not None:
                    totals = self._peer_totals(peer)
                    totals.sent_messages += 1
                    totals.sent_bytes += len(packet)
                self._sessions.add(peer)
            else:
                self._pressure["send_rejected_messages"] += 1
                self._pressure["send_rejected_bytes"] += len(packet)

    def _remove_guest_flow(self, token: int) -> None:
        flow = self._guest_flows.pop(token)
        del self._guest_sources[flow.source]

    def _guest_udp(self, payload: bytes, source: tuple[str, int]) -> None:
        owner = self._owner
        if owner is None or not self._allowed(owner) or source[0] != _LOOPBACK or not 0 < len(payload) <= _MAX_PACKET:
            return
        token = self._guest_sources.get(source)
        now = time.monotonic()
        if token is None:
            if len(self._guest_flows) >= _MAX_PEER_FLOWS:
                self._remove_guest_flow(min(self._guest_flows, key=lambda key: self._guest_flows[key].seen))
            token = secrets.randbits(64)
            while token == 0 or token in self._guest_flows:
                token = secrets.randbits(64)
            self._guest_sources[source] = token
            self._guest_flows[token] = _GuestFlow(source, now)
        else:
            self._guest_flows[token].seen = now
        self._send(owner, token, payload)

    def _receive(self, peer: int, packet: bytes) -> None:
        size = len(packet)
        if not _HEADER.size < size <= _HEADER.size + _MAX_PACKET:
            self._record_receive_filter("size", size)
            return
        if not self._allowed(peer):
            self._record_receive_filter("peer", size)
            return
        magic, lobby, token = _HEADER.unpack_from(packet)
        if magic != _MAGIC or token == 0:
            self._record_receive_filter("header", size)
            return
        if lobby != self.lobby:
            self._record_receive_filter("lobby", size)
            return
        self.received_messages += 1
        self.received_bytes += size
        if self._peer_traffic is not None:
            totals = self._peer_totals(peer)
            totals.received_messages += 1
            totals.received_bytes += size
        payload = packet[_HEADER.size:]
        try:
            if self._forward_incoming(peer, token, payload):
                return
        except OSError:
            pass
        self._drop_incoming(payload)

    def _record_receive_filter(self, reason: str, size: int) -> None:
        if self._receive_filters is not None:
            self._receive_filters[f"receive_filtered_{reason}_messages"] += 1
            self._receive_filters[f"receive_filtered_{reason}_bytes"] += size

    def _drop_incoming(self, payload: bytes) -> None:
        self._pressure["receive_unforwarded_messages"] += 1
        self._pressure["receive_unforwarded_bytes"] += _HEADER.size + len(payload)

    def _forward_incoming(self, peer: int, token: int, payload: bytes) -> bool:
        if self._host is not None:
            key = (peer, token)
            if (flow := self._host_flows.get(key)) is not None:
                flow.seen = time.monotonic()
                flow.transport.sendto(payload)
            elif (opening := self._opening_host_flows.get(key)) is not None:
                if len(opening.packets) >= _MAX_OPENING_PACKETS:
                    return False
                opening.packets.append(payload)
            else:
                if sum(existing[0] == peer for existing in self._opening_host_flows) >= _MAX_PEER_FLOWS:
                    return False
                # A new loopback socket must never hold up already connected peers.
                opening = self._opening_host_flows[key] = _OpeningHostFlow([payload])
                opening.task = asyncio.create_task(self._open_host_flow(key, self._host, self._generation, opening))
            return True
        if self._guest is not None and (flow := self._guest_flows.get(token)) is not None:
            flow.seen = time.monotonic()
            self._guest.sendto(payload, flow.source)
            return True
        return False

    async def _open_host_flow(self, key: tuple[int, int], host: tuple[str, int], generation: int,
                              opening: _OpeningHostFlow) -> None:
        flow = None
        try:
            try:
                transport, _ = await asyncio.get_running_loop().create_datagram_endpoint(
                    lambda: _Udp(lambda data, _: self._host_udp(key, flow, data)), remote_addr=host,
                )
            except (OSError, RuntimeError):
                return
            peer, _ = key
            if (generation != self._generation or self._opening_host_flows.get(key) is not opening
                    or not self._allowed(peer)):
                transport.abort()
                return
            peer_flows = [existing for existing in self._host_flows if existing[0] == peer]
            if len(peer_flows) >= _MAX_PEER_FLOWS:
                oldest = min(peer_flows, key=lambda existing: self._host_flows[existing].seen)
                self._host_flows.pop(oldest).transport.abort()
            flow = self._host_flows[key] = _HostFlow(transport, time.monotonic())
            for payload in opening.packets:
                try:
                    transport.sendto(payload)
                except OSError:
                    self._drop_incoming(payload)
            opening.packets.clear()
        finally:
            if self._opening_host_flows.get(key) is opening:
                del self._opening_host_flows[key]
            for payload in opening.packets:
                self._drop_incoming(payload)

    def _cancel_opening_host_flow(self, key: tuple[int, int]) -> None:
        opening = self._opening_host_flows.pop(key)
        for payload in opening.packets:
            self._drop_incoming(payload)
        opening.packets.clear()
        if opening.task is not None:
            opening.task.cancel()

    def _host_udp(self, key: tuple[int, int], flow: _HostFlow | None, payload: bytes) -> None:
        if flow is not None and self._host_flows.get(key) is flow:
            flow.seen = time.monotonic()
            self._send(*key, payload)

    def _expire_flows(self, now: float) -> None:
        for key, flow in list(self._host_flows.items()):
            if now - flow.seen > _FLOW_IDLE:
                flow.transport.abort()
                del self._host_flows[key]
        for token, flow in list(self._guest_flows.items()):
            if now - flow.seen > _FLOW_IDLE:
                self._remove_guest_flow(token)

    def queue_invite(self, lobby: int) -> None:
        # An invite accepted by an active guest may be needed after the game link times out.
        if _steam_id(lobby) and (lobby != self.lobby or self._guest is not None):
            if self.pending_invites.full():
                self.pending_invites.get_nowait()
            self.pending_invites.put_nowait(SteamInvite(lobby, time.monotonic(), self.lobby))

    def _callback(self, callback: int, data: bytes, handle: int) -> None:
        if callback == _CALLBACK_MATCH_LIST and self._search is not None and self._search[0] == handle:
            _, future = self._search
            if not future.done():
                try:
                    future.set_result(self._lobby_results(data))
                except (OSError, ValueError, RuntimeError) as error:
                    future.set_exception(error)
            return
        if handle and (call := self._calls.get(handle)) is not None:
            if call.callback != callback:
                return
            del self._calls[handle]
            if callback == _CALLBACK_CREATED and len(data) == 16:
                status, lobby = struct.unpack("<i4xQ", data)
            elif callback == _CALLBACK_ENTER and len(data) == 24:
                lobby, _, _, status = struct.unpack("<QIB3xI4x", data)
            else:
                status, lobby = 0, 0
            accepted = status == 1 and _steam_id(lobby) and (call.lobby is None or call.lobby == lobby)
            if call.result.done():
                if accepted and lobby != self.lobby:
                    opening = self._opening
                    if opening is not None and opening.lobby == lobby:
                        # A replacement still targeting this lobby can use the
                        # entry. Its owner, build and fingerprint checks still run.
                        if not opening.result.done():
                            opening.result.set_result(lobby)
                            return
                        if (not opening.result.cancelled() and opening.result.exception() is None
                                and opening.result.result() == lobby):
                            return
                    self.api.leave_lobby(lobby)
                    if self.lobby is not None:
                        # Steam allows one regular membership. A late success
                        # for another lobby can displace the current route.
                        self._refresh_roster(departed=self.api.local_id, change=_ROSTER_DISCONNECTED)
            elif accepted:
                call.result.set_result(lobby)
            elif callback == _CALLBACK_ENTER and not data:
                # A failed SDK call can have no result. Keep the running relay
                # eligible to retry until Steam returns a membership decision.
                call.result.set_exception(SteamLobbyUnavailable("Steam did not return a lobby entry result."))
            else:
                refusal = (SteamLobbyUnavailable if callback == _CALLBACK_ENTER and lobby in (0, call.lobby)
                           and status in _LOBBY_ENTER_RETRYABLE else SteamTransportError)
                call.result.set_exception(refusal(f"Steam refused the lobby request ({status})."))
            return
        if callback == _CALLBACK_INVITE and len(data) == 16:
            lobby, _friend = struct.unpack("<QQ", data)
            self.queue_invite(lobby)
        elif callback == _CALLBACK_FRIEND_JOIN and len(data) == 264:
            connect, separator, _ = data[8:].partition(b"\x00")
            if separator and (match := re.fullmatch(rb"\+connect_lobby ([0-9]{1,20})", connect)):
                self.queue_invite(int(match[1]))
        elif callback == LOBBY_CHAT_UPDATE and len(data) == _ROSTER_UPDATE.size:
            lobby, peer, _, change = _ROSTER_UPDATE.unpack(data)
            opening = self._opening is not None and lobby == self._opening.lobby
            if (peer == self.api.local_id and change & _ROSTER_DENIED
                    and (lobby in (self._guest_lobby_left, self._joining_guest)
                         or opening
                         or (self._running_guest_route is not None
                             and lobby == self.lobby == self._running_guest_route.lobby))):
                # A denial can arrive before the entry result or while its
                # metadata and loopback endpoint are still being prepared.
                self.leave()
                return
            retrying = (lobby == self._guest_lobby_left and self.lobby in (None, lobby)
                        and (self._opening is None or opening))
            if (change & (_ROSTER_ENTERED | _ROSTER_EXIT) and peer != self.api.local_id and _steam_id(peer)
                    and (opening or retrying or lobby == self._joining_guest
                         or (lobby == self.lobby and peer == self._owner))):
                # Entry and exit callbacks can be drained together before join()
                # receives the lobby or knows the advertised host's identity.
                key = lobby, peer
                self._peer_lobby_exits.pop(key, None)
                if change & _ROSTER_EXIT:
                    if len(self._peer_lobby_exits) >= _MAX_MEMBERS:
                        del self._peer_lobby_exits[next(iter(self._peer_lobby_exits))]
                    # Keep a retry notice through backoff, SDK entry, and membership readback.
                    grace = (_LOBBY_RETRY_MAX_INTERVAL + 2 * _LOBBY_TIMEOUT if retrying else _RELAY_ABSENCE_GRACE)
                    self._peer_lobby_exits[key] = time.monotonic() + grace
            if lobby == self.lobby:
                if change & _ROSTER_ENTERED:
                    if peer == self.api.local_id:
                        self._local_lobby_exit = None
                        self._local_absent_since = None
                    if peer == self._owner:
                        self._owner_absent_since = None
                self._refresh_roster(departed=peer if change & _ROSTER_DEPARTURE else None,
                                     change=change)
        elif callback == _CALLBACK_SESSION_REQUEST:
            self._refresh_roster()
            peer = self.api.callback_peer(data)
            if peer is not None and self._allowed(peer) and self.api.accept_messages(peer):
                self._sessions.add(peer)

    async def run(self) -> None:
        if self._running:
            raise SteamTransportError("The Steam relay is already running.")
        self._running = True
        drained_batches = 0
        callbacks_at = 0.0
        try:
            while not self._closed:
                timing = self._relay_timing
                turn_started = time.perf_counter_ns() if timing is not None else 0
                now = time.monotonic()
                maintenance_due = now >= self._roster_at
                if maintenance_due:
                    self._roster_at = now + _ROSTER_INTERVAL
                    self._refresh_roster()
                    self._expire_flows(now)
                    self._sync_join_presence(now)
                if drained_batches or now >= callbacks_at:
                    if now >= callbacks_at:
                        callbacks_at = now + _POLL_INTERVAL
                    for callback, data, handle in self.api.poll_callbacks():
                        self._callback(callback, data, handle)
                if maintenance_due:
                    handles = tuple(self._calls)
                    if self._search is not None and not self._search[1].done():
                        handles += (self._search[0],)
                    for handle in handles:
                        if (result := self.api.take_lobby_result(handle)) is not None:
                            self._callback(*result)
                receive_started = time.perf_counter_ns() if timing is not None else 0
                packets, full = self.api.receive_datagrams()
                forward_started = time.perf_counter_ns() if timing is not None else 0
                for peer, packet in packets:
                    self._receive(peer, packet)
                if timing is not None:
                    finished = time.perf_counter_ns()
                    timing["relay_lobby_work_ns"] += receive_started - turn_started
                    timing["relay_receive_work_ns"] += forward_started - receive_started
                    timing["relay_forward_work_ns"] += finished - forward_started
                    timing["relay_turns_over_5ms"] += finished - turn_started > 5_000_000
                if self.lobby is not None and full:
                    self._pressure["full_receive_batches"] += 1
                    if drained_batches < _MAX_DRAIN_BATCHES - 1:
                        drained_batches += 1
                        # A full SDK read may leave queued messages. Yield for the
                        # QUIC loop and poll Steam callbacks again before reading more.
                        await asyncio.sleep(0)
                        continue
                    self._pressure["receive_drain_budget_hits"] += 1
                drained_batches = 0
                delay = _POLL_INTERVAL
                if (self.lobby is not None and len(self._members) > 1
                        and (self._host is not None or self._guest is not None)):
                    # Give other tasks a timed turn after exhausting the drain
                    # budget, then continue draining at the active poll rate.
                    delay = _ACTIVE_RECEIVE_POLL_INTERVAL
                    if not full:
                        delay = min(delay, max(0., callbacks_at - time.monotonic()))
                await asyncio.sleep(delay)
        finally:
            self._running = False
            self.close()

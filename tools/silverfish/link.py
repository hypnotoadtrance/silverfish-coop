"""Private QUIC link for the Direct IP prototype's loopback-only Unreal sockets."""

from __future__ import annotations

import asyncio
import inspect
import ipaddress
import json
import logging
import math
import secrets
import ssl
import struct
import zlib
from bisect import bisect_left
from collections import OrderedDict, deque
from collections.abc import AsyncIterator, Awaitable, Callable, Coroutine, Iterator, Sequence
from contextlib import asynccontextmanager, contextmanager, suppress
from contextvars import ContextVar
from dataclasses import asdict, dataclass, field
from datetime import datetime, timedelta, timezone
from itertools import chain
from time import perf_counter_ns
from typing import Any

from aioquic.asyncio import serve
from aioquic.asyncio.protocol import QuicConnectionProtocol
from aioquic.quic import events
from aioquic.quic.configuration import QuicConfiguration
from aioquic.quic.connection import QuicConnection
from aioquic.quic.logger import QuicLogger, QuicLoggerTrace
from cryptography import x509
from cryptography.exceptions import InvalidSignature, UnsupportedAlgorithm
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec

try:
    import _silverfish_game_datagram_v1 as _native_game_datagram
except ModuleNotFoundError:
    _native_game_datagram = None

from . import interaction_timing
from .native_guest_consumable import RESULT as GUEST_CONSUMABLE_ACTIONS
from .native_guest_drop_record import MAX_DROPS as MAX_STOCK_DROPS
from .gameplay_snapshot import BASE as GAMEPLAY_BASE
from .gameplay_snapshot import DELTA as GAMEPLAY_DELTA
from .udp_socket import ignore_peer_resets
from .gameplay_snapshot import DEVICE_CHANGES as GAMEPLAY_DEVICE_CHANGES
from .gameplay_snapshot import FIELD_CHANGES as GAMEPLAY_FIELD_CHANGES
from .gameplay_snapshot import ITEM_CHANGES as GAMEPLAY_CRATE_ITEMS
from .gameplay_snapshot import JOURNAL_ROW_CHANGES as GAMEPLAY_JOURNAL_ROWS
from .gameplay_snapshot import REVISION as GAMEPLAY_REVISION
from .gameplay_snapshot import ROSTER_CHANGES as GAMEPLAY_ROSTERS
from .gameplay_snapshot import ROW_CHANGES as GAMEPLAY_ROW_CHANGES
from .gameplay_snapshot import WORLD_SECTION as GAMEPLAY_WORLD
from .udp_ownership import verify_loopback_socket

__all__ = [
    "ActionTimeout", "ClientLink", "HostLink", "LinkError", "ServerIdentity",
    "checkpoint_action_timeout", "load_server_identity", "make_server_identity", "measure_heartbeat_timing",
    "start_client", "start_host",
]

host_action_current: ContextVar[Callable[[], bool] | None] = ContextVar("host_action_current", default=None)


_ALPN = "silverfish-coop-direct/1"
_COMPRESSED_REQUEST_ALPN = "silverfish-coop-direct/2"
_COMPACT_GAME_ALPN = "silverfish-coop-direct/3"
_GAMEPLAY_NOTICE_ALPN = "silverfish-coop-direct/4"
_TLS_NAME = "silverfish-coop.invalid"
_ADMISSION_STREAM = 0
_END_SESSION_STREAM = 1
_END_SESSION_NOTICE_LIMIT = 128
_END_SESSION_ACK = b"ack"
_END_SESSION_TIMEOUT = 2.0
GUEST_LEAVE = "native-session-leave"
GUEST_LEAVE_CONFIRM = "native-session-leave-confirm"
_MAX_ADMISSION = 4096
_MAX_ACTION_BODY = 32 * 1024
_MAX_ACTION_FRAME = _MAX_ACTION_BODY + 64
_MAX_SNAPSHOT_BODY = 256 * 1024
_MAX_SNAPSHOT_FRAME = 96 * 1024
_COMPRESS_SNAPSHOT_MINIMUM = 1024
_COMPRESS_DELTA_MINIMUM = 256
_COMPRESSED_SNAPSHOT = b"SFZ\x02"
# Both seats ship this dictionary with the frame version. Keep it small so
# seeding the compressor costs little for ordinary one- or two-row updates.
_SNAPSHOT_DICTIONARY = (
    b'/Game/Classes/Maps/Maps_OverWorld/ /Game/Classes/Maps/Maps_Dungeons/'
    b'/Game/Classes/Items/ /Game/Classes/Weapons/ .Observitory_P:PersistentLevel.'
    b'.CrossRoads_P:PersistentLevel. .RailYard_P:PersistentLevel. '
    b'"native_authored_quest_placements": {"items":{'
    b'"native_stock_enemy_loot":{ "native_loot_rolls":{ "native_loot_roll_revision":'
    b'"native_world_view":{ "native_stock_doors":{ "native_stock_switches":{ '
    b'"native_guest_health":{ "native_reputation":{ "native_explosive_canisters":{ '
    b'"native_guest_route":{ "native_player_outfits":{ "native_quests":{ '
    b'"class_path":"/Game/Classes/ "transform":{"position":[ "rotation":[ "scale":[ '
    b'"actor":" "location":[ "velocity":[ "pawn":"Player_FP_C /Game/Classes/Maps/'
    b'"phase": "health": "maximum": "downed":false "character_id":" "observed_at":'
    b'"mode":"sample","map":" "doors":{ "switches":{ "powered":false "locked":false '
    b'"sequence": "close": "open": "lights":{ "angles":[ "owner":" '
    b'"host_world":{ "native_scene":{ "instance_seed": "native_rules":{ '
    b'"gameplay_world_updates":true,"gameplay_placement_updates":true,"gameplay_field_updates":true,'
    b'"gameplay_row_updates":true, "gameplay_revision":" "gameplay_base":" '
    b'"gameplay_delta":{"changed":{ "fields":{ "rows":{ "removed":[]'
    b'"zone_epoch":" "viewer_role":"guest","zone":"/Game/Classes/Maps/Maps_OverWorld/'
    b'"travel_in_progress":false, "loading_zone":" "map":"/Game/Classes/Maps/'
    b'"epoch":" {"result":{"ok":true,"gameplay":{'
)
_MAX_ACTIONS = 8
_ACTION_TIMEOUT = 8.0
CHARACTER_CREATION_TIMEOUT = 18.0
_CHECKPOINT_ACTION_TIMEOUTS = {
    "native-npc-barter-exchange": 22.0,
    GUEST_LEAVE: 40.0,
    "native-dialogue-choose": 20.0,
    "native-mosby-tape-convert": 20.0,
    "native-drill-test-results-convert": 20.0,
    "native-drill-instructions-convert": 20.0,
    "native-mindcore-upload": 35.0,
    "native-pump-tape-convert": 20.0,
    "native-authored-pickup-claim": 20.0,
    "native-loose-pickup-claim": 24.0,
    "native-mushroom-claim": 24.0,
    "native-missing-contact-collect": 28.0,
    "native-finite-shop-list": 15.0,
    "native-finite-shop-buy": 15.0,
    "native-finite-shop-sale-quote": 15.0,
    "native-finite-shop-sell": 15.0,
    **dict.fromkeys(GUEST_CONSUMABLE_ACTIONS, 15.0),
    "native-guest-armor-equip": 20.0,
    "native-guest-helmet-equip": 20.0,
    "native-guest-melee-swing": 20.0,
    "native-guest-door-blowtorch": 20.0,
    "native-guest-door-crowbar": 20.0,
    "native-inventory-split": 20.0,
    "native-inventory-merge": 20.0,
    "native-inventory-take-ammo": 20.0,
    "native-inventory-sort": 20.0,
    "native-guest-stack-drop": 36.0,
    "native-stash-move": 36.0,
    "native-guest-stack-reclaim": 24.0,
    "native-stock-enemy-loot-claim": 24.0,
    "native-subway-valve-activate": 24.0,
    "native-quest-interact": 15.0,
    "native-quest-list": 15.0,
    "native-turret-photo-capture": 20.0,
    "native-turret-photo-shutter": 20.0,
}
_QUEST_ACTIONS = {"native-quest-start", "native-quest-turnin"}
_CHECKPOINT_QUESTS = {"Photo_DB_Turrets", "Clt_ComputerBoard", "Clt_CoupReport_01", "Clt_Brandy", "DepotDocs", "Jmr_FloodPlains", "Jmr_Lake", "Jmr_CrossRoads", "Asn_Lenny_01", "Asn_Spratt", "Clt_Molasis", "Clct_SavloKey", "Sub_Valve", "Clt_StolenBag", "DeadDrop_CrossRoads", "DeadDrop_Metro", "Clct_Radio_Scar", "Note_Farmhouse"}
_MAX_CERTIFICATE = 8192
_ADMISSION_TIMEOUT = 8.0
_DIRECT_REQUEST_TIMEOUT = 7.0
PEER_IDLE_TIMEOUT = 12.0
_CATALOG_KEEPALIVE_INTERVAL = 3.0
_MAX_CATALOG_KEEPALIVE_PROBES = 8
_GAME_HEARTBEAT_HISTORY = 64
_HEARTBEAT_TIMING_HISTORY = 256
_HEARTBEAT_IOCP_RECEIVE_HISTORY = 8
_MAX_GAME_PACKET = 65507
_FRAGMENT_SIZE = 1024
_STREAM_RESERVATION_BYTES = 4 * _FRAGMENT_SIZE
LOOT_MOTION_MAX_PACKET = _FRAGMENT_SIZE
_FRAGMENT_HEADER = struct.Struct("!IHH")
# Compact game packets are complete, uncompressed datagrams. Negotiating the
# marker reserves the matching high byte in the fragmented packet ID space.
_COMPACT_GAME_HEADER = b"\xff"
_COMPACT_PACKET_ID_LIMIT = _COMPACT_GAME_HEADER[0] << 24
_COMPRESSED_FRAGMENT = 1 << 15
_NATIVE_FRAGMENT_REJECTED = 0
_NATIVE_FRAGMENT_COMPRESSED = 3
_COMPRESS_GAME_MINIMUM = 256
_GAME_ACK_DELAY = 0.016
STATE_INTERVAL = 1 / 20
# Unreal fragments always declare a nonzero size. The reserved headers carry
# small application datagrams on the same authenticated connection.
_WEAPON_SHOT_HEADER = _FRAGMENT_HEADER.pack(0, 0, 1)
_LOOT_MOTION_HEADER = _FRAGMENT_HEADER.pack(0, 0, 2)
_PROP_POSE_HEADER = _FRAGMENT_HEADER.pack(0, 0, 3)
_AVATAR_POSE_HEADER = _FRAGMENT_HEADER.pack(0, 0, 4)
_FOOTSTEP_HEADER = _FRAGMENT_HEADER.pack(0, 0, 5)
_GAMEPLAY_CHANGE_HEADER = _FRAGMENT_HEADER.pack(0, 0, 6)
_GAMEPLAY_NOTICE = struct.Struct("!16sQ")
_GAMEPLAY_NOTICE_REPLY = "notice_revision"
_DROP_POSE_HEADER = _FRAGMENT_HEADER.pack(0, 0, 7)
_HEARTBEAT_HEADER = _FRAGMENT_HEADER.pack(0, 0, 8)
_HEARTBEAT_SEQUENCE = struct.Struct("!Q")
_POSE_HEADERS = frozenset((_PROP_POSE_HEADER, _AVATAR_POSE_HEADER, _DROP_POSE_HEADER))
_DATAGRAM_FRAME_KINDS = {
    _WEAPON_SHOT_HEADER: "weapon_shot",
    _LOOT_MOTION_HEADER: "loot_motion",
    _PROP_POSE_HEADER: "prop_pose",
    _AVATAR_POSE_HEADER: "avatar_pose",
    _FOOTSTEP_HEADER: "footstep",
    _GAMEPLAY_CHANGE_HEADER: "gameplay_change",
    _DROP_POSE_HEADER: "drop_pose",
    _HEARTBEAT_HEADER: "heartbeat",
}
# The stock drop record begins with its version tag, visit and item identity.
DROP_POSE_TAG = b"SFD1"
DROP_POSE_FIELDS = struct.Struct("!16s16sQB9f")
DROP_POSE_SIZE = len(DROP_POSE_TAG) + DROP_POSE_FIELDS.size
_DROP_POSE_KEY_SIZE = len(DROP_POSE_TAG) + 32
_DROP_POSE_SEQUENCE = struct.Struct("!Q")
_GAMEPLAY_CHANGE_MAX_AGE = .25
_GAMEPLAY_NOTICE_REPLY_MAX_AGE = 1.
_FOOTSTEP_MAX_AGE = .20
_FOOTSTEP_MAX_SIZE = 48
_WEAPON_SHOT_MAX_AGE = .25
_AVATAR_POSE_MAX_AGE = .25
_FRAGMENT_TTL = 1.0
_MAX_ASSEMBLIES = 32
_MAX_QUEUED_FRAMES = 96
_GAME_QUEUE_AGE = 0.120
_MAX_CACHED_GUESTS = 16
_MAX_CATALOG_LINKS = 16
_MAX_HOST_TASKS = 32
_APP_ERROR = 0x100
_SNAPSHOT_CANCELLED = 0x101
_LOG = logging.getLogger(__name__)


def _presentation_key(header: bytes, data: bytes) -> bytes | None:
    if header == _DROP_POSE_HEADER:
        return header + data[:_DROP_POSE_KEY_SIZE]
    if header in _POSE_HEADERS or header == _GAMEPLAY_CHANGE_HEADER:
        return header
    return None


def _priority_datagram_count(pending: deque[bytes]) -> int:
    heartbeat = int(bool(pending and pending[0].startswith(_HEARTBEAT_HEADER)))
    notice = len(pending) > heartbeat and pending[heartbeat].startswith(_GAMEPLAY_CHANGE_HEADER)
    return heartbeat + notice


Address = tuple[str, int]
Admission = dict[str, Any]
Admit = Callable[[Admission], Admission | Awaitable[Admission]]
Enroll = Callable[[Admission, tuple[str, int]], Awaitable[Admission]]
OnDisconnect = Callable[[str], None | Awaitable[None]]
Action = dict[str, Any]
OnRequest = Callable[[str, Action], Action | Awaitable[Action]]
OnPropPose = Callable[[str, bytes], None]
OnAvatarPose = Callable[[str, bytes], None]

_ACTION_ERRORS = {
    "catalog_only": "catalog links only serve character requests",
    "disabled": "application requests are disabled",
    "invalid": "invalid application request",
    "timed_out": "host application request timed out",
    "failed": "host application request failed",
}


def checkpoint_action_timeout(payload: Action) -> float | None:
    """Return the bounded request budget for a stock action that can take a checkpoint."""
    required = {"action", "operation_id", "target"}
    if (not required <= payload.keys() <= required | {"zone_epoch", "merchant"}
            or not isinstance(payload["action"], str)):
        return None
    action, target = payload["action"], payload["target"]
    if action == "native-quest-turnin" and target == "Clt_Wire":
        return 22.0
    if action == "native-quest-turnin" and target in ("Clt_Tape_StoneMaze_01", "Clt_DrillHead", "Sub_Valve"):
        return 28.0
    if action in _QUEST_ACTIONS and isinstance(target, str) and target in _CHECKPOINT_QUESTS:
        return 20.0
    return _CHECKPOINT_ACTION_TIMEOUTS.get(action)


def _valid_session_end(session: object, revision: object) -> bool:
    return (isinstance(session, str) and len(session) == 32 and all(ch in "0123456789abcdef" for ch in session)
            and type(revision) is int and 0 < revision < 2**53)


async def network_ticks(interval: float = STATE_INTERVAL, *, wake: asyncio.Event | None = None) -> AsyncIterator[None]:
    """Use monotonic deadlines, with optional early work that leaves the deadline in place."""
    clock = asyncio.get_running_loop().time
    deadline = clock() + interval
    while True:
        while (remaining := deadline - clock()) > 0:
            if wake is None:
                await asyncio.sleep(remaining)
            else:
                with suppress(TimeoutError):
                    async with asyncio.timeout(remaining):
                        await wake.wait()
                if wake.is_set() and clock() < deadline:
                    wake.clear()
                    yield
        if wake is not None:
            wake.clear()
        now = clock()
        deadline += interval
        if deadline <= now:
            deadline = now + interval
        yield
        now = clock()
        if deadline <= now:
            deadline += (int((now - deadline) / interval) + 1) * interval


class LinkError(ConnectionError):
    """A link could not be opened or sent an invalid response."""


class ActionTimeout(LinkError):
    """An application receipt timed out and the action may have taken effect."""


@dataclass(frozen=True)
class ServerIdentity:
    certificate: x509.Certificate
    private_key: ec.EllipticCurvePrivateKey = field(repr=False)

    @property
    def certificate_pem(self) -> str:
        return self.certificate.public_bytes(serialization.Encoding.PEM).decode("ascii")


def make_server_identity() -> ServerIdentity:
    """Generate a host identity. Share its public certificate through a private invite."""
    key = ec.generate_private_key(ec.SECP256R1())
    subject = x509.Name([x509.NameAttribute(x509.NameOID.COMMON_NAME, _TLS_NAME)])
    now = datetime.now(timezone.utc)
    certificate = (
        x509.CertificateBuilder()
        .subject_name(subject)
        .issuer_name(subject)
        .public_key(key.public_key())
        .serial_number(x509.random_serial_number())
        .not_valid_before(now - timedelta(minutes=5))
        .not_valid_after(now + timedelta(days=365))
        .add_extension(x509.SubjectAlternativeName([x509.DNSName(_TLS_NAME)]), critical=False)
        .add_extension(x509.BasicConstraints(ca=False, path_length=None), critical=True)
        .sign(key, hashes.SHA256())
    )
    return ServerIdentity(certificate, key)


def _load_pinned_certificate(pem: str | bytes) -> tuple[bytes, x509.Certificate]:
    try:
        if not isinstance(pem, (str, bytes)) or not 0 < len(pem) <= _MAX_CERTIFICATE:
            raise ValueError
        encoded = pem.encode("ascii") if isinstance(pem, str) else pem
        certificates = x509.load_pem_x509_certificates(encoded)
        if len(certificates) != 1:
            raise ValueError
        certificate = certificates[0]
        constraints = certificate.extensions.get_extension_for_class(x509.BasicConstraints)
        names = certificate.extensions.get_extension_for_class(x509.SubjectAlternativeName)
        if constraints.value.ca or _TLS_NAME not in names.value.get_values_for_type(x509.DNSName):
            raise ValueError
        certificate.verify_directly_issued_by(certificate)
    except (ValueError, InvalidSignature, UnsupportedAlgorithm, x509.ExtensionNotFound):
        raise LinkError("invalid pinned server certificate") from None
    return encoded, certificate


def load_server_identity(certificate_pem: str | bytes, private_key_pem: str | bytes) -> ServerIdentity:
    """Load a previously generated identity from private, host-controlled storage."""
    _, certificate = _load_pinned_certificate(certificate_pem)
    try:
        encoded = private_key_pem.encode("ascii") if isinstance(private_key_pem, str) else private_key_pem
        key = serialization.load_pem_private_key(encoded, password=None)
        if not isinstance(key, ec.EllipticCurvePrivateKey):
            raise ValueError
        expected = certificate.public_key().public_bytes(
            serialization.Encoding.DER, serialization.PublicFormat.SubjectPublicKeyInfo,
        )
        actual = key.public_key().public_bytes(
            serialization.Encoding.DER, serialization.PublicFormat.SubjectPublicKeyInfo,
        )
        if expected != actual:
            raise ValueError
    except (TypeError, ValueError, UnsupportedAlgorithm):
        raise LinkError("invalid host private key") from None
    return ServerIdentity(certificate, key)


def _is_loopback(host: str) -> bool:
    try:
        return ipaddress.ip_address(host).is_loopback
    except ValueError:
        return False


def _address(transport: asyncio.BaseTransport) -> Address:
    host, port, *_ = transport.get_extra_info("sockname")
    return host, port


_UNREAL_SIZE_BOUNDS = (63, 127, 191, 255, 511, 767, _FRAGMENT_SIZE)
_UNREAL_SIZE_RANGES = tuple(
    f"{lower + 1}_to_{upper}"
    for lower, upper in zip((0, *_UNREAL_SIZE_BOUNDS[:-1]), _UNREAL_SIZE_BOUNDS, strict=True)
) + (f"over_{_UNREAL_SIZE_BOUNDS[-1]}",)
UNREAL_SIZE_COUNTERS = {
    stage: tuple(f"{stage}_unreal_payload_{size_range}_packets" for size_range in _UNREAL_SIZE_RANGES)
    for stage in ("queued", "decoded")
}


class _PacketMixTrace(QuicLoggerTrace):
    def __init__(self, capture: _PacketMixLogger, is_client: bool) -> None:
        super().__init__(is_client=is_client, odcid=b"")
        self.capture = capture
        self.received = None
        self.sent_streams: dict[int, tuple[str, int]] = {}

    def track_send(self, stream_id, snapshot, streams):
        if not self.capture.active:
            return
        for tracked in tuple(self.sent_streams):
            stream = streams.get(tracked)
            if stream is None or stream.sender.is_finished:
                del self.sent_streams[tracked]
        if stream_id in (_ADMISSION_STREAM, _END_SESSION_STREAM):
            kind = "session"
        else:
            kind = "snapshot" if snapshot else "interaction"
        self.sent_streams.setdefault(stream_id, (kind, 0))

    def _count_stream(self, direction, frame):
        length = frame.get("length")
        if type(length) is not int or length <= 0:
            return
        counts = self.capture.counts
        key = f"{direction}_stream_frame_bytes"
        counts[key] = counts.get(key, 0) + length
        if direction != "sent":
            return
        stream_id, offset = frame.get("stream_id"), frame.get("offset")
        state = self.sent_streams.get(stream_id)
        if state is None or type(offset) is not int or offset < 0:
            return
        kind, stop = state
        # Each stream body is queued once. aioquic sends newly queued bytes in
        # offset order, so bytes below the previous end are retransmissions.
        repeated = max(0, min(length, stop - offset))
        self.sent_streams[stream_id] = kind, max(stop, offset + length)
        key = f"sent_{kind}_stream_frame_bytes"
        counts[key] = counts.get(key, 0) + length
        if repeated:
            key = f"sent_{kind}_stream_retransmit_bytes"
            counts[key] = counts.get(key, 0) + repeated

    def _count(self, direction, frames, length):
        if not self.capture.active or type(length) is not int or length <= 0:
            return
        kinds = {frame["frame_type"] for frame in frames if "frame_type" in frame}
        if "datagram" in kinds:
            kind = "mixed" if "stream" in kinds else "datagram"
        elif "stream" in kinds:
            kind = "stream"
        else:
            kind = "ack_only" if kinds - {"padding"} == {"ack"} else "control_only"
        counts = self.capture.counts
        for key, amount in ((f"{direction}_{kind}_packets", 1), (f"{direction}_{kind}_bytes", length)):
            counts[key] = counts.get(key, 0) + amount
        if kind == "datagram":
            payloads = [frame.get("length") for frame in frames if frame.get("frame_type") == "datagram"]
            # Isolate packets without reliable stream data so their remaining
            # wire bytes can be compared with the enclosed DATAGRAM payloads.
            if all(type(size) is int and size > 0 for size in payloads):
                packing = "single_datagram" if len(payloads) == 1 else "bundled_datagrams"
                prefix = f"{packing}_{direction}"
                for suffix, amount in (("packets", 1), ("packet_bytes", length), ("payload_bytes", sum(payloads))):
                    key = f"{prefix}_{suffix}"
                    counts[key] = counts.get(key, 0) + amount
        if "stream" in kinds:
            for frame in frames:
                if frame.get("frame_type") == "stream":
                    self._count_stream(direction, frame)

    def count_datagram_frame(self, direction: str, frame: bytes, *, compact_game: bool = False) -> None:
        if compact_game and frame.startswith(_COMPACT_GAME_HEADER):
            kind = "unreal_compact"
        elif len(frame) <= _FRAGMENT_HEADER.size:
            kind = "unknown"
        elif frame[4:6] != b"\0\0":
            kind = "unreal_fragment"
        else:
            kind = _DATAGRAM_FRAME_KINDS.get(frame[:_FRAGMENT_HEADER.size], "unknown")
        counts = self.capture.counts
        for key, amount in ((f"{direction}_{kind}_frames", 1), (f"{direction}_{kind}_frame_bytes", len(frame))):
            counts[key] = counts.get(key, 0) + amount

    def count_unreal_packet_size(self, stage: str, size: int) -> None:
        if self.capture.active:
            key = UNREAL_SIZE_COUNTERS[stage][bisect_left(_UNREAL_SIZE_BOUNDS, size)]
            counts = self.capture.counts
            counts[key] = counts.get(key, 0) + 1

    def log_event(self, *, category: str, event: str, data: dict) -> None:
        if category != "transport" or event not in {"packet_sent", "packet_received"} or not self.capture.active:
            return
        frames = data.get("frames", ())
        length = data.get("raw", {}).get("length")
        if event == "packet_sent":
            self._count("sent", frames, length)
        else:
            # aioquic populates this list after announcing a received packet.
            self.finish_receive()
            self.received = frames, length

    def finish_receive(self) -> None:
        if self.received is not None:
            frames, length = self.received
            self.received = None
            self._count("received", frames, length)


class _PacketMixLogger(QuicLogger):
    def __init__(self) -> None:
        super().__init__()
        self.active = True
        self.counts: dict[str, int] = {}

    def start_trace(self, is_client: bool, odcid: bytes) -> QuicLoggerTrace:
        return _PacketMixTrace(self, is_client)

    def end_trace(self, trace: QuicLoggerTrace) -> None:
        # Neither completed nor active connection traces are retained here.
        pass


_packet_mix_logger: ContextVar[_PacketMixLogger | None] = ContextVar("packet_mix_logger", default=None)


@contextmanager
def measure_quic_packet_mix() -> Iterator[Callable[[], dict[str, int]]]:
    """Collect only aggregate QUIC packet counts and bytes in this diagnostic session."""
    logger = _PacketMixLogger()
    token = _packet_mix_logger.set(logger)
    try:
        yield logger.counts.copy
    finally:
        logger.active = False
        _packet_mix_logger.reset(token)


def _configuration(is_client: bool) -> QuicConfiguration:
    # A rebuilding guest can receive one large world baseline alongside its
    # ordinary action replies. The host still advertises the smaller request window.
    frame = _MAX_SNAPSHOT_FRAME if is_client else _MAX_ACTION_FRAME
    packet_mix = _packet_mix_logger.get()
    return QuicConfiguration(
        is_client=is_client,
        alpn_protocols=[_GAMEPLAY_NOTICE_ALPN, _COMPACT_GAME_ALPN, _COMPRESSED_REQUEST_ALPN, _ALPN],
        idle_timeout=PEER_IDLE_TIMEOUT,
        max_data=_MAX_ADMISSION + _MAX_ACTION_FRAME * (_MAX_ACTIONS - 1) + frame,
        max_stream_data=frame,
        max_datagram_size=1200,
        max_datagram_frame_size=_FRAGMENT_SIZE + _FRAGMENT_HEADER.size + 16,
        quic_logger=packet_mix if packet_mix is not None and packet_mix.active else None,
    )


def _encode(message: Admission) -> bytes:
    try:
        payload = json.dumps(message, separators=(",", ":"), allow_nan=False).encode("utf-8")
    except (TypeError, ValueError, RecursionError):
        raise LinkError("invalid admission message") from None
    if len(payload) > _MAX_ADMISSION:
        raise LinkError("admission message too large")
    return payload


def _decode(payload: bytes) -> Admission:
    try:
        message = json.loads(payload.decode("utf-8"))
    except (UnicodeDecodeError, ValueError, RecursionError):
        raise LinkError("invalid admission message") from None
    if not isinstance(message, dict):
        raise LinkError("invalid admission message")
    return message


def _validate_request(request: Admission) -> None:
    if not isinstance(request, dict):
        raise LinkError("invalid admission request")
    limits = {"guest_id": 96, "credential": 512, "game_build": 128}
    if request.get("catalog") is not True or "character_id" in request:
        limits["character_id"] = 96
    for name, maximum in limits.items():
        value = request.get(name)
        if not isinstance(value, str) or not 1 <= len(value) <= maximum:
            raise LinkError(f"invalid {name}")
        if any(ord(character) < 32 or ord(character) == 127 for character in value):
            raise LinkError(f"invalid {name}")
    protocol = request.get("protocol_version")
    if type(protocol) is not int or not 1 <= protocol <= 2**31 - 1:
        raise LinkError("invalid protocol_version")
    if "catalog" in request and type(request["catalog"]) is not bool:
        raise LinkError("invalid catalog flag")
    if "runtime_id" in request:
        runtime_id = request["runtime_id"]
        if (request.get("catalog") is True or not isinstance(runtime_id, str) or len(runtime_id) != 32
                or runtime_id == "0" * 32 or any(character not in "0123456789abcdef" for character in runtime_id)):
            raise LinkError("invalid runtime_id")


def _validate_response(response: Admission) -> None:
    if not isinstance(response, dict) or type(response.get("accepted")) is not bool:
        raise LinkError("invalid admission response")
    if "game_access" in response and type(response["game_access"]) is not bool:
        raise LinkError("invalid game_access flag")


def _rejection(reason: str) -> Admission:
    return {"accepted": False, "reason": reason}


def _encode_action(message: Action, limit: int = _MAX_ACTION_BODY) -> bytes:
    if not isinstance(message, dict):
        raise LinkError("application message must be an object")
    try:
        data = json.dumps(message, ensure_ascii=False, separators=(",", ":"), allow_nan=False).encode("utf-8")
    except (TypeError, ValueError, RecursionError):
        raise LinkError("invalid application message") from None
    if len(data) > limit:
        raise LinkError("application message too large")
    return data


def _finite_number(text: str) -> float:
    value = float(text)
    if not math.isfinite(value):
        raise ValueError("non-finite JSON number")
    return value


def _unique_keys(pairs: list[tuple[str, Any]]) -> dict[str, Any]:
    result = dict(pairs)
    if len(result) != len(pairs):
        raise ValueError("duplicate JSON object key")
    return result


def _decode_action(data: bytes) -> Action:
    try:
        message = json.loads(data.decode("utf-8"), parse_float=_finite_number,
                             parse_constant=_finite_number, object_pairs_hook=_unique_keys)
    except (ValueError, RecursionError):
        raise LinkError("invalid application message") from None
    if not isinstance(message, dict):
        raise LinkError("application message must be an object")
    return message


@dataclass(slots=True)
class _TransportStatistics:
    """Cumulative local counters, with no peer identifiers or payload contents."""

    schema_version: int = 1
    quic_datagrams_sent: int = 0
    quic_payload_bytes_sent: int = 0
    quic_datagrams_received: int = 0
    quic_payload_bytes_received: int = 0
    quic_timer_callbacks: int = 0
    quic_timer_late_max_ns: int = 0
    quic_timer_late_over_20ms: int = 0
    quic_timer_late_over_100ms: int = 0
    keepalive_probes_queued: int = 0
    keepalive_probes_acked: int = 0
    keepalive_ticks_congested: int = 0
    heartbeat_frames_replaced: int = 0
    keepalive_rtt_total_us: int = 0
    keepalive_rtt_over_100ms: int = 0
    game_packets_queued: int = 0
    game_payload_bytes_queued: int = 0
    game_wire_payload_bytes_queued: int = 0
    game_wire_payload_bytes_received: int = 0
    game_packets_compressed: int = 0
    game_compact_packets_queued: int = 0
    game_compact_packets_received: int = 0
    game_fragments_queued: int = 0
    game_fragments_saved_by_compression: int = 0
    game_fragments_queued_native: int = 0
    game_fragments_received: int = 0
    game_fragments_received_native: int = 0
    game_fragments_rejected: int = 0
    game_packets_reassembled: int = 0
    game_packets_delivered: int = 0
    game_payload_bytes_delivered: int = 0
    game_packets_not_delivered: int = 0
    relay_queue_max_frames: int = 0
    relay_queue_evicted_frames: int = 0
    relay_queue_expired_frames: int = 0
    relay_queue_route_discarded_frames: int = 0
    relay_queue_departed_frames: int = 0
    relay_queue_wait_total_ns: int = 0
    relay_queue_wait_max_ns: int = 0
    relay_queue_wait_over_20ms_frames: int = 0
    relay_queue_wait_over_50ms_frames: int = 0
    interaction_priority_passes: int = 0
    large_interaction_streams_queued: int = 0
    large_interaction_priority_passes: int = 0
    interaction_requests_compressed: int = 0
    interaction_request_bytes_saved: int = 0
    interaction_replies_compressed: int = 0
    interaction_reply_bytes_saved: int = 0
    snapshot_priority_passes: int = 0
    weapon_cues_rejected_full_queue: int = 0
    prop_pose_datagrams_queued: int = 0
    prop_pose_datagrams_replaced: int = 0
    prop_pose_datagrams_received: int = 0
    avatar_pose_datagrams_queued: int = 0
    avatar_pose_datagrams_replaced: int = 0
    avatar_pose_datagrams_received: int = 0
    loot_motion_datagrams_queued: int = 0
    loot_motion_datagrams_received: int = 0
    loot_motion_bytes_queued: int = 0
    loot_motion_bytes_received: int = 0
    reassembly_expired_packets: int = 0
    reassembly_max_pending_packets: int = 0
    snapshot_requests_issued: int = 0
    snapshot_requests_received: int = 0
    snapshot_replies_queued: int = 0
    snapshot_client_timeouts: int = 0
    snapshot_responses_encoded: int = 0
    snapshot_responses_oversized: int = 0
    snapshot_responses_compressed: int = 0
    snapshot_delta_responses: int = 0
    snapshot_unchanged_responses: int = 0
    snapshot_row_delta_responses: int = 0
    snapshot_world_delta_responses: int = 0
    snapshot_field_delta_responses: int = 0
    snapshot_journal_deltas_encoded: int = 0
    snapshot_journal_deltas_decoded: int = 0
    snapshot_journal_delta_encoded_bytes: int = 0
    snapshot_roster_deltas_encoded: int = 0
    snapshot_roster_deltas_decoded: int = 0
    snapshot_roster_delta_encoded_bytes: int = 0
    snapshot_rows_changed: int = 0
    snapshot_plaintext_bytes: int = 0
    snapshot_encoded_bytes: int = 0
    snapshot_encode_total_ns: int = 0
    snapshot_encode_max_ns: int = 0
    snapshot_responses_decoded: int = 0
    snapshot_received_bytes: int = 0
    snapshot_decode_total_ns: int = 0
    snapshot_decode_max_ns: int = 0


def _compress_frame(frame: bytes) -> bytes:
    # The bundled zlib-ng level 2 compresses hex fields in application
    # messages more effectively while retaining the same wire format.
    compressor = zlib.compressobj(level=2, zdict=_SNAPSHOT_DICTIONARY)
    return _COMPRESSED_SNAPSHOT + compressor.compress(frame) + compressor.flush()


def _decompress_frame(frame: bytes, maximum: int, *, kind: str) -> bytes:
    decoder = zlib.decompressobj(zdict=_SNAPSHOT_DICTIONARY)
    try:
        data = decoder.decompress(frame[len(_COMPRESSED_SNAPSHOT):], maximum + 1)
    except zlib.error:
        raise LinkError(f"invalid compressed application {kind}") from None
    if len(data) > maximum or not decoder.eof or decoder.unused_data or decoder.unconsumed_tail:
        raise LinkError(f"invalid compressed application {kind}")
    return data


def _encode_request(payload: Action, *, compress: bool, stats: _TransportStatistics) -> bytes:
    body = _encode_action(payload)
    if compress and len(body) > _FRAGMENT_SIZE:
        compressed = _compress_frame(body)
        saved = len(body) - len(compressed)
        if saved >= max(24, len(body) // 8):
            stats.interaction_requests_compressed += 1
            stats.interaction_request_bytes_saved += saved
            return compressed
    return body


def _decode_request(body: bytes, *, compressed_requests: bool) -> Action:
    if compressed_requests and body.startswith(_COMPRESSED_SNAPSHOT):
        body = _decompress_frame(body, _MAX_ACTION_BODY, kind="request")
    return _decode_action(body)


def _encode_response(result: Action, *, snapshot: bool, snapshot_limit: int = _MAX_SNAPSHOT_FRAME,
                     compress_interaction: bool = False, stats: _TransportStatistics | None = None) -> bytes:
    started = perf_counter_ns() if snapshot and stats is not None else None
    body = _encode_action(result, limit=_MAX_SNAPSHOT_BODY if snapshot else _MAX_ACTION_BODY)
    frame = b"".join((b'{"result":', body, b"}"))
    plaintext_size = len(frame)
    delta = result.get(GAMEPLAY_DELTA) if snapshot else None
    rows = delta.get(GAMEPLAY_ROW_CHANGES) if isinstance(delta, dict) else None
    fields = delta.get(GAMEPLAY_FIELD_CHANGES) if isinstance(delta, dict) else None
    rosters = delta.get(GAMEPLAY_ROSTERS) if isinstance(delta, dict) else None
    # Small deltas repeat world keys, paths and revision IDs across changed sections.
    # Keep the existing codec and use compression only when the result is smaller.
    minimum = _COMPRESS_DELTA_MINIMUM if isinstance(delta, dict) else _COMPRESS_SNAPSHOT_MINIMUM
    # Large gameplay receipts can compete with stock UDP for several packets.
    # Use the existing response format and keep small replies on the plain path.
    compress_receipt = not snapshot and compress_interaction and plaintext_size > _FRAGMENT_SIZE
    if (snapshot and (rows or plaintext_size >= minimum)) or compress_receipt:
        compressed = _compress_frame(frame)
        saved = plaintext_size - len(compressed)
        if saved >= (max(24, plaintext_size // 8) if compress_receipt else 1):
            frame = compressed
            if compress_receipt and stats is not None:
                stats.interaction_replies_compressed += 1
                stats.interaction_reply_bytes_saved += saved
    maximum = min(snapshot_limit, _MAX_SNAPSHOT_FRAME) if snapshot else _MAX_ACTION_FRAME
    if len(frame) > maximum:
        if snapshot and stats is not None:
            stats.snapshot_responses_oversized += 1
        raise LinkError("application response too large")
    if started is not None:
        assert stats is not None
        elapsed = perf_counter_ns() - started
        stats.snapshot_responses_encoded += 1
        stats.snapshot_delta_responses += GAMEPLAY_DELTA in result
        stats.snapshot_unchanged_responses += (
            isinstance(delta, dict) and GAMEPLAY_BASE in result and result[GAMEPLAY_BASE] == result.get(GAMEPLAY_REVISION)
        )
        if rows:
            stats.snapshot_row_delta_responses += 1
            stats.snapshot_world_delta_responses += GAMEPLAY_WORLD in rows
            stats.snapshot_rows_changed += sum(
                len(patch["changed"]) + len(patch["removed"]) + len(patch.get(GAMEPLAY_CRATE_ITEMS, {}))
                + len(patch.get(GAMEPLAY_DEVICE_CHANGES, {}).get("changed", ()))
                + len(patch.get(GAMEPLAY_DEVICE_CHANGES, {}).get("removed", ())) for patch in rows.values())
        stats.snapshot_field_delta_responses += bool(fields)
        if isinstance(fields, dict) and GAMEPLAY_JOURNAL_ROWS in fields:
            stats.snapshot_journal_deltas_encoded += 1
            stats.snapshot_journal_delta_encoded_bytes += len(frame)
        if rosters:
            stats.snapshot_roster_deltas_encoded += 1
            stats.snapshot_roster_delta_encoded_bytes += len(frame)
        stats.snapshot_responses_compressed += len(frame) < plaintext_size
        stats.snapshot_plaintext_bytes += plaintext_size
        stats.snapshot_encoded_bytes += len(frame)
        stats.snapshot_encode_total_ns += elapsed
        stats.snapshot_encode_max_ns = max(stats.snapshot_encode_max_ns, elapsed)
    return frame


def _decode_response(frame: bytes, *, snapshot: bool = True) -> Action:
    if frame.startswith(_COMPRESSED_SNAPSHOT):
        maximum = _MAX_SNAPSHOT_BODY + 16 if snapshot else _MAX_ACTION_FRAME
        frame = _decompress_frame(frame, maximum, kind="response")
    return _decode_action(frame)


def _application_stream(stream_id: int) -> bool:
    return stream_id > _ADMISSION_STREAM and stream_id % 4 == 0


@dataclass
class _IncomingAction:
    body: bytearray = field(default_factory=bytearray)
    deadline: asyncio.TimerHandle | None = None
    abandoned: bool = False
    snapshot: bool = False


@dataclass
class _OutgoingAction:
    response: asyncio.Future[Action]
    snapshot: bool = False
    body: bytearray = field(default_factory=bytearray)
    abandoned: bool = False


@dataclass
class _PartialPacket:
    size: int
    created_at: float
    compressed: bool
    chunks: dict[int, bytes] = field(default_factory=dict)


class _Reassembler:
    def __init__(self, stats: _TransportStatistics, native=None) -> None:
        self._pending: dict[int, _PartialPacket] = {}
        self._stats = stats
        self._native = native

    def receive(self, frame: bytes, now: float) -> bytes | None:
        stats = self._stats
        stats.game_fragments_received += 1
        if self._native is not None:
            result, payload, wire_bytes, expired, pending = _native_game_datagram.receive(self._native, frame, now)
            stats.game_fragments_received_native += 1
            stats.game_wire_payload_bytes_received += wire_bytes
            if expired:
                stats.reassembly_expired_packets += expired
            if pending > stats.reassembly_max_pending_packets:
                stats.reassembly_max_pending_packets = pending
            if payload is not None:
                return self._complete(payload, result == _NATIVE_FRAGMENT_COMPRESSED)
            if result == _NATIVE_FRAGMENT_REJECTED:
                stats.game_fragments_rejected += 1
            return None
        if len(frame) <= _FRAGMENT_HEADER.size:
            stats.game_fragments_rejected += 1
            return None
        packet_id, size, index = _FRAGMENT_HEADER.unpack_from(frame)
        compressed = bool(index & _COMPRESSED_FRAGMENT)
        index &= ~_COMPRESSED_FRAGMENT
        chunk = frame[_FRAGMENT_HEADER.size:]
        start = index * _FRAGMENT_SIZE
        if (not 0 < size <= _MAX_GAME_PACKET or start >= size
                or len(chunk) != min(_FRAGMENT_SIZE, size - start)):
            stats.game_fragments_rejected += 1
            return None
        stats.game_wire_payload_bytes_received += len(chunk)

        # Dict insertion order is creation order. Stop at the first live assembly.
        while self._pending:
            oldest = next(iter(self._pending))
            if now - self._pending[oldest].created_at <= _FRAGMENT_TTL:
                break
            del self._pending[oldest]
            stats.reassembly_expired_packets += 1

        if size <= _FRAGMENT_SIZE:
            return self._complete(chunk, compressed)

        partial = self._pending.get(packet_id)
        if partial is None:
            if len(self._pending) >= _MAX_ASSEMBLIES:
                stats.game_fragments_rejected += 1
                return None
            partial = _PartialPacket(size, now, compressed)
            self._pending[packet_id] = partial
            stats.reassembly_max_pending_packets = max(stats.reassembly_max_pending_packets, len(self._pending))
        if partial.size != size or partial.compressed != compressed:
            stats.game_fragments_rejected += 1
            return None
        partial.chunks.setdefault(index, chunk)
        expected = (size + _FRAGMENT_SIZE - 1) // _FRAGMENT_SIZE
        if len(partial.chunks) != expected:
            return None
        del self._pending[packet_id]
        return self._complete(b"".join(partial.chunks[index] for index in range(expected)), compressed)

    def _complete(self, data: bytes, compressed: bool) -> bytes | None:
        if compressed:
            decoder = zlib.decompressobj()
            try:
                data = decoder.decompress(data, _MAX_GAME_PACKET + 1)
            except zlib.error:
                data = b""
            if not 0 < len(data) <= _MAX_GAME_PACKET or not decoder.eof or decoder.unused_data or decoder.unconsumed_tail:
                self._stats.game_fragments_rejected += 1
                return None
        self._stats.game_packets_reassembled += 1
        return data


class _LocalUdp(asyncio.DatagramProtocol):
    def __init__(self, receive: Callable[[bytes, Address], None]) -> None:
        self.receive = receive

    def datagram_received(self, data: bytes, address: Address) -> None:
        self.receive(data, address)

    def error_received(self, exc: Exception) -> None:
        # Unreal can briefly close its local socket during travel.
        pass


class _MeasuredDatagramTransport:
    """Count bytes submitted by aioquic without replacing its transmit/timer logic."""

    def __init__(self, transport: asyncio.BaseTransport, stats: _TransportStatistics) -> None:
        self._transport = transport
        self._stats = stats

    def sendto(self, data: bytes, address: Address | None = None) -> None:
        self._transport.sendto(data, address)
        self._stats.quic_datagrams_sent += 1
        self._stats.quic_payload_bytes_sent += len(data)

    def __getattr__(self, name: str) -> Any:
        return getattr(self._transport, name)


@dataclass(slots=True)
class _HeartbeatTimingRow:
    sequence: int
    queued_ns: int | None = None
    received_ns: int | None = None
    udp_received_ns: int | None = None
    udp_receive_iocp_result_ns: int | None = None
    udp_handoff_first_ns: int | None = None
    udp_handoff_last_ns: int | None = None
    udp_handoff_count: int = 0
    udp_write_buffer_max_bytes: int | None = None


@dataclass(slots=True)
class _HeartbeatHandoff:
    first_ns: int | None = None
    last_ns: int | None = None
    count: int = 0
    buffer_max: int | None = None
    send: _HeartbeatIocpSend | None = None


@dataclass(slots=True)
class _HeartbeatIocpSend:
    submitted_ns: int | None = None
    result_ns: int | None = None


class _HeartbeatIocpTrace:
    def __init__(self) -> None:
        self.active = True
        self.queued: dict[bytes, _HeartbeatIocpSend] = {}
        self.registering: _HeartbeatIocpSend | None = None
        self.received: dict[int, tuple[bytes, int]] = {}

    def watch_send(self, data: bytes) -> _HeartbeatIocpSend:
        if len(self.queued) >= _HEARTBEAT_TIMING_HISTORY:
            self.queued.pop(next(iter(self.queued)))
        send = self.queued[data] = _HeartbeatIocpSend()
        return send

    def record_receive(self, data: bytes, observed_ns: int) -> None:
        # Proactor can finish its next receive inline before dispatching this one.
        # Keep the bytes alive so the object's ID cannot be reused before dispatch.
        if len(self.received) >= _HEARTBEAT_IOCP_RECEIVE_HISTORY:
            self.received.pop(next(iter(self.received)))
        self.received[id(data)] = data, observed_ns

    def take_receive_ns(self, data: bytes) -> int | None:
        observed = self.received.pop(id(data), None)
        return observed[1] if observed is not None else None


class _HeartbeatIocpHooks:
    """Read result times at the pinned Proactor callback on selected UDP sockets."""

    def __init__(self, proactor: Any) -> None:
        self.proactor = proactor
        self.traces: dict[Any, _HeartbeatIocpTrace] = {}
        self.register, self.send, self.sendto = proactor._register, proactor.send, proactor.sendto
        proactor._register = self._register
        proactor.send = self._watch_sender(self.send)
        proactor.sendto = self._watch_sender(self.sendto)

    def _watch_sender(self, submit: Callable[..., Any]) -> Callable[..., Any]:
        def send(conn: Any, buf: bytes, *args: Any, **kwargs: Any) -> Any:
            trace = self.traces.get(conn)
            if trace is None or (receipt := trace.queued.pop(buf, None)) is None:
                return submit(conn, buf, *args, **kwargs)
            receipt.submitted_ns = perf_counter_ns()
            trace.registering = receipt
            try:
                return submit(conn, buf, *args, **kwargs)
            finally:
                trace.registering = None
        return send

    def _register(self, ov: Any, obj: Any, callback: Callable[..., Any]) -> Any:
        trace = self.traces.get(obj)
        if trace is None:
            return self.register(ov, obj, callback)
        send = trace.registering

        def finished(*args: Any) -> Any:
            observed_ns = perf_counter_ns()
            result = callback(*args)
            if trace.active:
                if send is not None:
                    send.result_ns = observed_ns
                else:
                    data = result[0] if isinstance(result, tuple) else result
                    if isinstance(data, bytes) and data:
                        trace.record_receive(data, observed_ns)
            return result

        return self.register(ov, obj, finished)

    def restore(self) -> None:
        self.proactor._register = self.register
        self.proactor.send = self.send
        self.proactor.sendto = self.sendto


_HEARTBEAT_IOCP_HOOKS: dict[Any, _HeartbeatIocpHooks] = {}


@contextmanager
def _measure_heartbeat_iocp(protocol: _LinkProtocol) -> Iterator[_HeartbeatIocpTrace | None]:
    proactor = getattr(protocol._loop, "_proactor", None)
    sock = getattr(protocol._transport, "_sock", None)
    if proactor is None or sock is None:
        yield None
        return

    hooks = _HEARTBEAT_IOCP_HOOKS.get(proactor)
    if hooks is None:
        hooks = _HEARTBEAT_IOCP_HOOKS[proactor] = _HeartbeatIocpHooks(proactor)
    if sock in hooks.traces:
        raise LinkError("heartbeat socket timing is already being measured")
    trace = hooks.traces[sock] = _HeartbeatIocpTrace()
    try:
        yield trace
    finally:
        trace.active = False
        trace.queued.clear()
        trace.received.clear()
        del hooks.traces[sock]
        if not hooks.traces:
            hooks.restore()
            del _HEARTBEAT_IOCP_HOOKS[proactor]


class _HeartbeatTimingTrace:
    def __init__(self, iocp: _HeartbeatIocpTrace | None = None) -> None:
        self.rows: dict[int, _HeartbeatTimingRow] = {}
        self.sends: dict[int, _HeartbeatIocpSend] = {}
        self.iocp = iocp
        self.udp_received_ns: int | None = None
        self.udp_receive_iocp_result_ns: int | None = None
        self.handoff: _HeartbeatHandoff | None = None

    def row(self, sequence: int) -> _HeartbeatTimingRow:
        row = self.rows.get(sequence)
        if row is None:
            if len(self.rows) >= _HEARTBEAT_TIMING_HISTORY:
                oldest = next(iter(self.rows))
                self.rows.pop(oldest)
                self.sends.pop(oldest, None)
            row = self.rows[sequence] = _HeartbeatTimingRow(sequence)
        return row

    def received(self, sequence: int, at_ns: int) -> None:
        row = self.row(sequence)
        row.received_ns = at_ns
        row.udp_received_ns = self.udp_received_ns
        row.udp_receive_iocp_result_ns = self.udp_receive_iocp_result_ns

    def finish_handoff(self, sequence: int, departed: bool) -> None:
        handoff, self.handoff = self.handoff, None
        if departed and handoff is not None:
            row = self.row(sequence)
            row.udp_handoff_first_ns = handoff.first_ns
            row.udp_handoff_last_ns = handoff.last_ns
            row.udp_handoff_count = handoff.count
            row.udp_write_buffer_max_bytes = handoff.buffer_max
            if handoff.count == 1 and handoff.send is not None:
                self.sends[sequence] = handoff.send

    def frame(self) -> list[dict[str, int | None]]:
        rows = []
        for sequence in sorted(self.rows):
            row = asdict(self.rows[sequence])
            send = self.sends.get(sequence)
            row["udp_send_iocp_submit_ns"] = None if send is None else send.submitted_ns
            row["udp_send_iocp_result_ns"] = None if send is None else send.result_ns
            rows.append(row)
        return rows


class _HeartbeatTimingTransport:
    def __init__(self, transport: _MeasuredDatagramTransport, trace: _HeartbeatTimingTrace) -> None:
        self._transport = transport
        self._trace = trace

    def sendto(self, data: bytes, address: Address | None = None) -> None:
        handoff = self._trace.handoff
        if handoff is None:
            self._transport.sendto(data, address)
            return
        at_ns = perf_counter_ns()
        if handoff.count == 0 and self._trace.iocp is not None:
            handoff.send = self._trace.iocp.watch_send(data)
        self._transport.sendto(data, address)
        if handoff.first_ns is None:
            handoff.first_ns = at_ns
        handoff.last_ns = at_ns
        handoff.count += 1
        if (buffer_size := getattr(self._transport, "get_write_buffer_size", None)) is not None:
            with suppress(NotImplementedError):
                handoff.buffer_max = max(handoff.buffer_max or 0, buffer_size())

    def __getattr__(self, name: str) -> Any:
        return getattr(self._transport, name)


@dataclass(slots=True)
class _PriorityStream:
    size: int
    ready_at: float
    snapshot: bool = False


class _LinkProtocol(QuicConnectionProtocol):
    def __init__(self, stats: _TransportStatistics, *args: Any, **kwargs: Any) -> None:
        super().__init__(*args, **kwargs)
        self._stats = stats
        self.terminated = False
        self.authorized = False
        self.game_access = False
        self.compressed_requests = False
        self.compact_game = False
        self.gameplay_notice_revisions = False
        self._admission_buffer = bytearray()
        self._admission_finished = False
        self._reassembler: _Reassembler | None = None
        self._next_packet_id = 0
        self._game_enqueued: deque[float] = deque()
        self._next_game_expiry: float | None = None
        self._interaction_streams: dict[int, _PriorityStream] = {}
        self._reserved_streams: dict[int, _PriorityStream] = {}
        self._stream_reservation_at = 0.
        self._heartbeat_timing: _HeartbeatTimingTrace | None = None
        trace = self._quic._quic_logger
        self._packet_mix_trace = trace if isinstance(trace, _PacketMixTrace) else None

    def connection_made(self, transport: asyncio.BaseTransport) -> None:
        super().connection_made(_MeasuredDatagramTransport(transport, self._stats))

    def datagram_received(self, data: bytes, addr: Any) -> None:
        timing = self._heartbeat_timing
        if timing is not None:
            timing.udp_received_ns = perf_counter_ns()
            if timing.iocp is not None:
                timing.udp_receive_iocp_result_ns = timing.iocp.take_receive_ns(data)
        self._stats.quic_datagrams_received += 1
        self._stats.quic_payload_bytes_received += len(data)
        try:
            super().datagram_received(data, addr)
        finally:
            if timing is not None:
                timing.udp_received_ns = None
                timing.udp_receive_iocp_result_ns = None
            if self._packet_mix_trace is not None:
                self._packet_mix_trace.finish_receive()

    def _handle_timer(self) -> None:
        stats = self._stats
        stats.quic_timer_callbacks += 1
        if self._timer_at is not None:
            late = int((self._loop.time() - self._timer_at) * 1_000_000_000)
            stats.quic_timer_late_max_ns = max(stats.quic_timer_late_max_ns, late)
            stats.quic_timer_late_over_20ms += late > 20_000_000
            stats.quic_timer_late_over_100ms += late > 100_000_000
        super()._handle_timer()

    def _pace_game_acknowledgments(self) -> None:
        if self.game_access:
            # aioquic 1.3 advertises a 25 ms maximum ACK delay. Let it group
            # ACKs over a short window only after gameplay admission.
            self._quic._ack_delay = _GAME_ACK_DELAY

    def _negotiate_capabilities(self, alpn: str | None) -> None:
        self.gameplay_notice_revisions = alpn == _GAMEPLAY_NOTICE_ALPN
        self.compact_game = self.gameplay_notice_revisions or alpn == _COMPACT_GAME_ALPN
        self.compressed_requests = self.compact_game or alpn == _COMPRESSED_REQUEST_ALPN

    def send_admission(self, payload: bytes) -> None:
        self._quic.send_stream_data(_ADMISSION_STREAM, payload, end_stream=True)
        if self._packet_mix_trace is not None:
            self._packet_mix_trace.track_send(_ADMISSION_STREAM, False, self._quic._streams)
        self.transmit()

    def _send_action_stream(self, stream_id: int, payload: bytes, *, snapshot: bool = False) -> None:
        self._quic.send_stream_data(stream_id, payload, end_stream=True)
        if self._packet_mix_trace is not None:
            self._packet_mix_trace.track_send(stream_id, snapshot, self._quic._streams)
        if self.game_access:
            size = len(payload)
            if snapshot or size > _FRAGMENT_SIZE:
                ready_at = self._loop.time() + (STATE_INTERVAL if snapshot else 0.)
                self._reserved_streams[stream_id] = _PriorityStream(size, ready_at, snapshot)
                self._stats.large_interaction_streams_queued += not snapshot
            else:
                self._interaction_streams[stream_id] = _PriorityStream(size, 0.)
        self.transmit()

    def _ready_streams(self, tracked: dict[int, _PriorityStream], now: float) -> set[int]:
        ready = set()
        remaining = self._quic._remote_max_data - self._quic._remote_max_data_used
        for stream_id, request in tuple(tracked.items()):
            stream = self._quic._streams.get(stream_id)
            if stream is None or stream.sender.is_finished:
                del tracked[stream_id]
                continue
            sender = stream.sender
            if now < request.ready_at or stream.is_blocked or sender.buffer_is_empty or sender.reset_pending:
                continue
            limit = min(stream.max_stream_data_remote, sender.highest_offset + remaining, request.size)
            if sender.next_offset < limit or sender.next_offset == request.size and sender._pending_eof:
                ready.add(stream_id)
        return ready

    def _transmit_priority_streams(
        self, pending: deque[bytes], stream_ids: set[int], *, heartbeat_at: float | None = None
    ) -> None:
        quic = self._quic
        queue = quic._streams_queue
        heartbeat = heartbeat_at is not None and bool(pending) and pending[0].startswith(_HEARTBEAT_HEADER)
        quic._streams_queue = [stream for stream in queue if stream.stream_id in stream_ids]
        quic._datagrams_pending = deque((pending[0],)) if heartbeat else deque()
        try:
            if heartbeat:
                self._transmit_datagrams(heartbeat_at)
            else:
                super().transmit()
        finally:
            if heartbeat and not quic._datagrams_pending:
                pending.popleft()
            quic._datagrams_pending = pending
            # Keep aioquic's order and finished-stream removals for the streams it serviced.
            deferred = [stream for stream in queue if stream.stream_id not in stream_ids]
            quic._streams_queue = deferred + quic._streams_queue

    def _transmit_stream_reservation(self, stream_id: int, pending: deque[bytes], now: float) -> bool:
        quic = self._quic
        stream = quic._streams[stream_id]
        sender = stream.sender
        before = sender.next_offset, sender._pending_eof
        remote_limit = stream.max_stream_data_remote
        # Share the reservation with a queued heartbeat before sending bulk data.
        # Leave Unreal datagrams for the next pass and keep QUIC's flow limits.
        stream.max_stream_data_remote = min(remote_limit, before[0] + _STREAM_RESERVATION_BYTES)
        try:
            self._transmit_priority_streams(pending, {stream_id}, heartbeat_at=now)
        finally:
            stream.max_stream_data_remote = remote_limit
        if before == (sender.next_offset, sender._pending_eof):
            return False
        request = self._reserved_streams[stream_id]
        if request.snapshot:
            self._stats.snapshot_priority_passes += 1
        else:
            self._stats.large_interaction_priority_passes += 1
        self._stream_reservation_at = request.ready_at = now + STATE_INTERVAL
        self._transmit_soon()
        return True

    def forward_game_packet(self, data: bytes) -> None:
        if not self.authorized or not self.game_access or self.terminated or not 0 < len(data) <= _MAX_GAME_PACKET:
            return
        original_size = len(data)
        original_count = (original_size + _FRAGMENT_SIZE - 1) // _FRAGMENT_SIZE
        count = original_count
        flag = 0
        if original_size >= _COMPRESS_GAME_MINIMUM:
            compressed = zlib.compress(data, level=1)
            compressed_size = len(compressed)
            # A smaller fragment count also saves framing and avoids requiring
            # those extra fragments to arrive before Unreal gets the packet.
            if (compressed_size <= (original_count - 1) * _FRAGMENT_SIZE
                    or compressed_size <= original_size - max(24, original_size // 8)):
                data, flag = compressed, _COMPRESSED_FRAGMENT
                count = (compressed_size + _FRAGMENT_SIZE - 1) // _FRAGMENT_SIZE
        now = self._loop.time()
        self._expire_game_queue(now)
        compact = self.compact_game and not flag and count == 1
        pending = self._quic._datagrams_pending
        # Evict the oldest queued packet as a group when the path is congested.
        # Unreal implements its own reliability above this datagram transport.
        stats = self._stats
        first_game = _priority_datagram_count(pending)
        before = len(pending)
        while len(pending) - first_game + count > _MAX_QUEUED_FRAMES:
            oldest = pending[first_game]
            packet = oldest[:6]
            del pending[first_game]
            del self._game_enqueued[first_game]
            # Control and presentation frames share a zero-size header prefix.
            # Only genuine fragments of the same Unreal packet form a group.
            if (not self.compact_game or not oldest.startswith(_COMPACT_GAME_HEADER)) and packet[4:] != b"\0\0":
                while len(pending) > first_game and pending[first_game].startswith(packet):
                    del pending[first_game]
                    del self._game_enqueued[first_game]
        stats.relay_queue_evicted_frames += before - len(pending)
        if not pending:
            self._next_game_expiry = now + _GAME_QUEUE_AGE
        if compact:
            pending.append(_COMPACT_GAME_HEADER + data)
            stats.game_compact_packets_queued += 1
        else:
            packet_id = self._next_packet_id
            limit = _COMPACT_PACKET_ID_LIMIT if self.compact_game else 2**32
            self._next_packet_id = (packet_id + 1) % limit
            if _native_game_datagram is not None:
                frames = _native_game_datagram.fragment(packet_id, data, flag)
                pending.extend(frames)
                stats.game_fragments_queued_native += len(frames)
            else:
                for index in range(count):
                    start = index * _FRAGMENT_SIZE
                    frame = _FRAGMENT_HEADER.pack(packet_id, len(data), index | flag)
                    self._quic.send_datagram_frame(frame + data[start:start + _FRAGMENT_SIZE])
        self._game_enqueued.extend([now] * count)
        stats.game_packets_queued += 1
        stats.game_payload_bytes_queued += original_size
        stats.game_wire_payload_bytes_queued += len(data)
        stats.game_packets_compressed += bool(flag)
        stats.game_fragments_queued += count
        stats.game_fragments_saved_by_compression += original_count - count
        stats.relay_queue_max_frames = max(stats.relay_queue_max_frames, len(pending))
        trace = self._packet_mix_trace
        if trace is not None:
            trace.count_unreal_packet_size("queued", original_size)
        # Let packets from the same event-loop turn share a QUIC datagram.
        # Control streams and heartbeats can still transmit immediately.
        self._transmit_soon()

    def _forward_presentation(self, header: bytes, data: bytes) -> bool:
        if not self._queue_presentation(header, data):
            return False
        if header in _POSE_HEADERS:
            # Like game UDP, poses can share the next event-loop send pass.
            # Interaction streams and time-sensitive cues still send immediately.
            self._transmit_soon()
        else:
            self.transmit()
        return True

    def _queue_presentation(self, header: bytes, data: bytes, *, queued_at: float | None = None) -> bool:
        if not self.authorized or not self.game_access or self.terminated or not 0 < len(data) <= _FRAGMENT_SIZE:
            return False
        now = self._loop.time()
        self._expire_game_queue(now)
        queued_at = now if queued_at is None else queued_at
        expires = queued_at + _GAME_QUEUE_AGE
        pending = self._quic._datagrams_pending
        frame = header + data
        if header in (_HEARTBEAT_HEADER, _GAMEPLAY_CHANGE_HEADER):
            heartbeat = header == _HEARTBEAT_HEADER
            if heartbeat and len(data) != _HEARTBEAT_SEQUENCE.size:
                return False
            # Reserve one heartbeat and one world notice ahead of the game queue.
            # A notice that prompts a state refresh can overtake buffered motion.
            index = int(not heartbeat and bool(pending and pending[0].startswith(_HEARTBEAT_HEADER)))
            if len(pending) > index and pending[index].startswith(header):
                pending[index], self._game_enqueued[index] = frame, queued_at
                if heartbeat:
                    self._stats.heartbeat_frames_replaced += 1
            else:
                pending.insert(index, frame)
                self._game_enqueued.insert(index, queued_at)
                self._stats.relay_queue_max_frames = max(self._stats.relay_queue_max_frames, len(pending))
            if self._next_game_expiry is None or expires < self._next_game_expiry:
                self._next_game_expiry = expires
            return True
        if (key := _presentation_key(header, data)) is not None:
            for index, queued in enumerate(pending):
                if queued.startswith(key):
                    # Preserve the channel's queue position while discarding the older pose.
                    pending[index] = frame
                    self._game_enqueued[index] = queued_at
                    if self._next_game_expiry is None or expires < self._next_game_expiry:
                        self._next_game_expiry = expires
                    if header == _PROP_POSE_HEADER:
                        self._stats.prop_pose_datagrams_replaced += 1
                    elif header == _AVATAR_POSE_HEADER:
                        self._stats.avatar_pose_datagrams_replaced += 1
                    return True
        if len(pending) - _priority_datagram_count(pending) >= _MAX_QUEUED_FRAMES:
            if header == _WEAPON_SHOT_HEADER:
                self._stats.weapon_cues_rejected_full_queue += 1
            return False
        if self._next_game_expiry is None or expires < self._next_game_expiry:
            self._next_game_expiry = expires
        self._quic.send_datagram_frame(frame)
        self._game_enqueued.append(queued_at)
        if header == _PROP_POSE_HEADER:
            self._stats.prop_pose_datagrams_queued += 1
        elif header == _AVATAR_POSE_HEADER:
            self._stats.avatar_pose_datagrams_queued += 1
        elif header == _LOOT_MOTION_HEADER:
            self._stats.loot_motion_datagrams_queued += 1
            self._stats.loot_motion_bytes_queued += len(frame)
        self._stats.relay_queue_max_frames = max(self._stats.relay_queue_max_frames, len(pending))
        return True

    def _expire_game_queue(self, now: float) -> None:
        if self._next_game_expiry is None or now < self._next_game_expiry:
            return
        pending = self._quic._datagrams_pending
        # All fragments of a packet share a deadline. A replacement pose keeps
        # its queue position but gets a fresh deadline.
        fresh = [(frame, queued_at) for frame, queued_at in zip(pending, self._game_enqueued)
                 if now < queued_at + _GAME_QUEUE_AGE]
        self._stats.relay_queue_expired_frames += len(pending) - len(fresh)
        pending.clear()
        pending.extend(frame for frame, _ in fresh)
        self._game_enqueued = deque(queued_at for _, queued_at in fresh)
        self._next_game_expiry = min(self._game_enqueued) + _GAME_QUEUE_AGE if fresh else None

    def retire_game_datagrams(self) -> None:
        """Retire route-bound frames and partial packets while keeping the control pulse."""
        pending = self._quic._datagrams_pending
        keep = int(bool(pending and pending[0].startswith(_HEARTBEAT_HEADER)))
        self._stats.relay_queue_route_discarded_frames += len(pending) - keep
        while len(pending) > keep:
            pending.pop()
            self._game_enqueued.pop()
        self._next_game_expiry = self._game_enqueued[0] + _GAME_QUEUE_AGE if keep else None
        self._reassembler = None

    def transmit(self) -> None:
        # A receive callback, interaction, or heartbeat can flush the queue
        # before its next-turn callback runs. Retire that callback when taking
        # over the send, leaving any new work to schedule its own flush.
        if self._transmit_task is not None:
            self._transmit_task.cancel()
            self._transmit_task = None
        now = self._loop.time()
        self._expire_game_queue(now)
        pending = self._quic._datagrams_pending
        reserved = self._ready_streams(self._reserved_streams, now) if self._reserved_streams else set()
        if self._interaction_streams and (ready := self._ready_streams(self._interaction_streams, now)):
            # aioquic 1.3 writes DATAGRAM frames before STREAM frames. Give a
            # small interaction a pass ahead of datagrams and bulk streams.
            if pending:
                self._stats.interaction_priority_passes += 1
                self._transmit_priority_streams(pending, ready)
                # If congestion held back the stream, the next ACK or QUIC
                # timer retries it. When it was sent, resume the datagram queue.
                if not self._ready_streams(self._interaction_streams, now):
                    self._transmit_soon()
                return
            self._quic._streams_queue.sort(key=lambda stream: stream.stream_id not in ready)
        elif pending and reserved and now >= self._stream_reservation_at:
            oldest = min(reserved, key=lambda stream_id: (self._reserved_streams[stream_id].ready_at, stream_id))
            if self._transmit_stream_reservation(oldest, pending, now):
                return
        self._transmit_datagrams(now)

    def _transmit_datagrams(self, now: float) -> None:
        pending = self._quic._datagrams_pending
        queued = len(pending)
        timing = self._heartbeat_timing
        trace = self._packet_mix_trace
        measured_frames = tuple(pending) if trace is not None and trace.capture.active and pending else ()
        pulse = None
        if timing is not None:
            for index, frame in enumerate(pending):
                if frame.startswith(_HEARTBEAT_HEADER):
                    sequence, = _HEARTBEAT_SEQUENCE.unpack_from(frame, len(_HEARTBEAT_HEADER))
                    pulse = index, sequence
                    timing.handoff = _HeartbeatHandoff()
                    break
        try:
            super().transmit()
        finally:
            # aioquic consumes only the front of the pending datagram queue.
            departed = queued - len(self._quic._datagrams_pending)
            if pulse is not None:
                timing.finish_handoff(pulse[1], departed > pulse[0])
            if measured_frames and departed > 0:
                # Count only frames that left QUIC's queue. Replaced, expired,
                # or congestion-blocked frames do not count as sent.
                for frame in measured_frames[:departed]:
                    trace.count_datagram_frame("sent", frame, compact_game=self.compact_game)
            if departed:
                stats = self._stats
                waited = 0.
                oldest = now
                for _ in range(departed):
                    queued_at = self._game_enqueued.popleft()
                    age = now - queued_at
                    waited += age
                    oldest = min(oldest, queued_at)
                    stats.relay_queue_wait_over_20ms_frames += age > .02
                    stats.relay_queue_wait_over_50ms_frames += age > STATE_INTERVAL
                stats.relay_queue_departed_frames += departed
                stats.relay_queue_wait_total_ns += int(waited * 1_000_000_000)
                stats.relay_queue_wait_max_ns = max(stats.relay_queue_wait_max_ns, int((now - oldest) * 1_000_000_000))
            if not self._game_enqueued:
                self._next_game_expiry = None

    def _admission_payload(self, event: events.StreamDataReceived) -> bytes | None:
        # aioquic can report a retransmitted FIN as an empty end event.
        if event.stream_id == _ADMISSION_STREAM and self._admission_finished and event.end_stream and not event.data:
            return None
        if event.stream_id != _ADMISSION_STREAM or self._admission_finished:
            self.close(error_code=_APP_ERROR, reason_phrase="unexpected admission stream")
            return None
        if len(self._admission_buffer) + len(event.data) > _MAX_ADMISSION:
            self.close(error_code=_APP_ERROR, reason_phrase="admission message too large")
            return None
        self._admission_buffer.extend(event.data)
        if event.end_stream:
            self._admission_finished = True
            return bytes(self._admission_buffer)
        return None

    def _game_payload(self, event: events.DatagramFrameReceived) -> bytes | None:
        if not self.authorized or not self.game_access or self.terminated:
            return None
        frame = event.data
        if self.compact_game and frame.startswith(_COMPACT_GAME_HEADER):
            stats = self._stats
            stats.game_fragments_received += 1
            if not 1 < len(frame) <= _FRAGMENT_SIZE + 1:
                stats.game_fragments_rejected += 1
                return None
            packet = frame[1:]
            stats.game_wire_payload_bytes_received += len(packet)
            stats.game_compact_packets_received += 1
            stats.game_packets_reassembled += 1
        else:
            if self._reassembler is None:
                codec = _native_game_datagram
                self._reassembler = _Reassembler(self._stats, codec.open_receiver() if codec is not None else None)
            packet = self._reassembler.receive(frame, self._loop.time())
        trace = self._packet_mix_trace
        if trace is not None and packet is not None:
            trace.count_unreal_packet_size("decoded", len(packet))
        return packet

    def _measure_received_datagram(self, frame: bytes) -> None:
        trace = self._packet_mix_trace
        if trace is not None and trace.capture.active:
            trace.count_datagram_frame("received", frame, compact_game=self.compact_game)


class _HostProtocol(_LinkProtocol):
    def __init__(self, host: HostLink, *args: Any, **kwargs: Any) -> None:
        super().__init__(host._stats, *args, **kwargs)
        self.host = host
        self.guest_id: str | None = None
        self.peer = ("", 0)
        self._actions: dict[int, _IncomingAction] = {}
        self._end_ack: asyncio.Event | None = None
        self._end_ack_bytes = bytearray()
        self._deferred_presentation: dict[object, tuple[bytes, bytes, float, Callable[[str], bool] | None]] = {}
        self._deferred_route: tuple[_GameRoute, int] | None = None
        self._latest_heartbeat = 0
        self._latest_gameplay_notice: tuple[str, int, float] | None = None

    def retire_game_datagrams(self) -> None:
        super().retire_game_datagrams()
        self._deferred_presentation.clear()
        self._deferred_route = None
        self._latest_gameplay_notice = None

    def defer_presentation(self, header: bytes, frames: Sequence[bytes],
                           allowed: Callable[[str], bool] | None = None) -> bool:
        guest_id = self.guest_id
        route = self.host._guest_routes.get(guest_id) if guest_id is not None else None
        if route is None:
            return False
        pending = self._deferred_presentation
        generation = self.host._game_route_generation
        bound = self._deferred_route
        if bound is None or bound[0] is not route or bound[1] != generation:
            pending.clear()
            self._deferred_route = route, generation
        queued_at = self._loop.time()
        accepted = False
        for frame in frames[:_MAX_QUEUED_FRAMES]:
            if not 0 < len(frame) <= _FRAGMENT_SIZE:
                continue
            key = _presentation_key(header, frame)
            replaced = key in pending
            if len(pending) == _MAX_QUEUED_FRAMES and not replaced:
                if header != _GAMEPLAY_CHANGE_HEADER:
                    continue
                # A fresh world notice can replace one stale presentation sample.
                del pending[next(iter(pending))]
            if replaced:
                if header == _PROP_POSE_HEADER:
                    self._stats.prop_pose_datagrams_replaced += 1
                elif header == _AVATAR_POSE_HEADER:
                    self._stats.avatar_pose_datagrams_replaced += 1
            pending[key if key is not None else object()] = header, frame, queued_at, allowed
            accepted = True
        if accepted:
            self._transmit_soon()
        return accepted

    def transmit(self) -> None:
        if self._deferred_presentation:
            pending, self._deferred_presentation = self._deferred_presentation, {}
            bound, self._deferred_route = self._deferred_route, None
            guest_id = self.guest_id
            if (guest_id is not None and bound is not None and not self.host._closed
                    and self.host._protocols.get(guest_id) is self and self.host._native_route_permitted(guest_id)
                    and bound[0] is self.host._guest_routes.get(guest_id) and bound[1] == self.host._game_route_generation):
                now = self._loop.time()
                notice = pending.pop(_GAMEPLAY_CHANGE_HEADER, None)
                frames = chain((notice,), pending.values()) if notice is not None else pending.values()
                for header, frame, queued_at, allowed in frames:
                    if now < queued_at + _GAME_QUEUE_AGE and (allowed is None or allowed(guest_id)):
                        self._queue_presentation(header, frame, queued_at=queued_at)
        super().transmit()

    def datagram_received(self, data: bytes, addr: Any) -> None:
        self.peer = (addr[0], addr[1])
        super().datagram_received(data, addr)

    def send_session_end(self, body: bytes) -> asyncio.Event:
        self._end_ack = asyncio.Event()
        self._send_action_stream(_END_SESSION_STREAM, body)
        return self._end_ack

    def quic_event_received(self, event: events.QuicEvent) -> None:
        if isinstance(event, events.HandshakeCompleted):
            self._negotiate_capabilities(event.alpn_protocol)
        elif isinstance(event, events.StreamDataReceived):
            if event.stream_id == _ADMISSION_STREAM:
                payload = self._admission_payload(event)
                if payload is not None:
                    if len(self.host._tasks) < _MAX_HOST_TASKS:
                        self.host._spawn(self._respond, payload, self.peer)
                    else:
                        self.close(error_code=_APP_ERROR, reason_phrase="host busy")
            elif event.stream_id == _END_SESSION_STREAM and self._end_ack is not None:
                if len(self._end_ack_bytes) + len(event.data) > len(_END_SESSION_ACK):
                    self._end_ack = None
                else:
                    self._end_ack_bytes.extend(event.data)
                    if event.end_stream and self._end_ack_bytes == _END_SESSION_ACK:
                        self._end_ack.set()
            else:
                self._read_action(event)
        elif isinstance(event, (events.StreamReset, events.StopSendingReceived)):
            action = self._actions.get(event.stream_id)
            if action is not None:
                action.abandoned = True
                # A partial request can be discarded once either side closes the stream.
                # A submitted callback can still finish without returning a response.
                if action.deadline is not None:
                    action.deadline.cancel()
                    action.deadline = None
                    self._actions.pop(event.stream_id)
        elif isinstance(event, events.DatagramFrameReceived):
            self._measure_received_datagram(event.data)
            if event.data.startswith(_HEARTBEAT_HEADER):
                payload = event.data[_FRAGMENT_HEADER.size:]
                if (self.guest_id is not None and self.host._protocols.get(self.guest_id) is self
                        and len(payload) == _HEARTBEAT_SEQUENCE.size):
                    sequence, = _HEARTBEAT_SEQUENCE.unpack(payload)
                    if sequence > self._latest_heartbeat:
                        timing = self._heartbeat_timing
                        if timing is not None:
                            timing.received(sequence, perf_counter_ns())
                        if self._queue_presentation(_HEARTBEAT_HEADER, payload):
                            self._latest_heartbeat = sequence
                            if timing is not None:
                                timing.row(sequence).queued_ns = perf_counter_ns()
                return
            if event.data.startswith(_DROP_POSE_HEADER):
                self.host._receive_drop_pose(self, event.data[_FRAGMENT_HEADER.size:])
                return
            if event.data.startswith(_PROP_POSE_HEADER):
                self.host._receive_prop_pose(self, event.data[_FRAGMENT_HEADER.size:])
                return
            if event.data.startswith(_AVATAR_POSE_HEADER):
                self.host._receive_avatar_pose(self, event.data[_FRAGMENT_HEADER.size:])
                return
            if event.data.startswith(_FOOTSTEP_HEADER):
                self.host._receive_footstep(self, event.data[_FRAGMENT_HEADER.size:])
                return
            if event.data.startswith(_WEAPON_SHOT_HEADER):
                self.host._receive_weapon_shot(self, event.data[_FRAGMENT_HEADER.size:])
                return
            if self.guest_id is None or not self.host._native_route_permitted(self.guest_id):
                return
            packet = self._game_payload(event)
            if packet is not None:
                self.host._to_game(self, packet)
        elif isinstance(event, events.ConnectionTerminated):
            self.terminated = True
            self.authorized = False
            for action in self._actions.values():
                if action.deadline is not None:
                    action.deadline.cancel()
            self._actions.clear()
            if self.guest_id is not None:
                self.host._spawn(self.host._release, self)

    def _read_action(self, event: events.StreamDataReceived) -> None:
        stream_id = event.stream_id
        if not self.authorized or not _application_stream(stream_id):
            self.close(error_code=_APP_ERROR, reason_phrase="unexpected application stream")
            return
        stream = self._quic._streams.get(stream_id)
        if stream is not None and stream.sender._reset_error_code is not None:
            # STOP_SENDING can reach the host before the request on the same stream.
            return

        action = self._actions.get(stream_id)
        if action is None:
            # A FIN can finish a buffered request, but cannot start a request with no bytes.
            if event.end_stream and not event.data:
                return
            if len(self._actions) >= _MAX_ACTIONS:
                self.close(error_code=_APP_ERROR, reason_phrase="application request limit exceeded")
                return
            action = self._actions[stream_id] = _IncomingAction()
            action.deadline = self._loop.call_later(_ACTION_TIMEOUT, self._action_read_timeout, stream_id)
        if action.deadline is None:
            return
        if len(action.body) + len(event.data) > _MAX_ACTION_BODY:
            self.close(error_code=_APP_ERROR, reason_phrase="application request too large")
            return
        action.body.extend(event.data)
        if event.end_stream:
            action.deadline.cancel()
            action.deadline = None
            if len(self.host._tasks) >= _MAX_HOST_TASKS:
                # Other seats can fill the callback budget. Reject this request
                # before dispatch and keep the guest's gameplay route alive.
                del self._actions[stream_id]
                self._send_action_stream(stream_id, _encode_response(
                    {"ok": False, "error": "native_actions_busy"}, snapshot=False))
                return
            self.host._spawn(self._respond_to_action, stream_id, action)

    def _action_read_timeout(self, stream_id: int) -> None:
        action = self._actions.get(stream_id)
        if action is None or action.deadline is None:
            return
        # The request never finished, so there is no callback or mutation to recover.
        del self._actions[stream_id]
        self._quic.stop_stream(stream_id, _APP_ERROR)
        self._quic.reset_stream(stream_id, _APP_ERROR)
        self.transmit()

    async def _respond_to_action(self, stream_id: int, action: _IncomingAction) -> None:
        try:
            if not self.authorized or self.terminated or action.abandoned:
                return
            # This is the peer's initial limit for its own bidirectional
            # streams. Older guests advertise the original 32 KiB window.
            response = await self.host._run_action(self, action, self._quic._remote_max_stream_data_bidi_local)
            if response is not None and self.authorized and not self.terminated and not action.abandoned:
                self._send_action_stream(stream_id, response, snapshot=action.snapshot)
                self._stats.snapshot_replies_queued += action.snapshot
        finally:
            self._actions.pop(stream_id, None)

    async def _respond(self, payload: bytes, peer: tuple[str, int]) -> None:
        try:
            request = _decode(payload)
            if "direct" in request:
                if self.terminated or self.host._closed:
                    return
                response = (_rejection("direct_join_disabled") if self.host._enroll is None else
                            await self.host._enroll(request, peer))
                if not self.terminated:
                    self.send_admission(_encode(response))
                return
            _validate_request(request)
        except LinkError:
            self.send_admission(_encode(_rejection("invalid_request")))
            return
        response = await self.host._admit(self, request)
        if not self.terminated:
            self.send_admission(response)


@dataclass(frozen=True)
class _GameRoute:
    transport: asyncio.DatagramTransport
    runtime_id: str | None


class HostLink:
    """Authenticated guest links with separate Unreal-facing UDP endpoints."""

    def __init__(
        self,
        game_address: Address,
        admit: Admit,
        on_disconnect: OnDisconnect | None,
        on_request: OnRequest | None = None,
        *,
        max_game_guests: int = 1,
        enroll: Enroll | None = None,
    ) -> None:
        if type(max_game_guests) is not int or not 1 <= max_game_guests <= _MAX_CACHED_GUESTS:
            raise ValueError(f"Allow between 1 and {_MAX_CACHED_GUESTS} concurrent game guests")
        self._game_address = game_address
        self._max_game_guests = max_game_guests
        self._admit_callback = admit
        self._disconnect_callback = on_disconnect
        self._request_callback = on_request
        self._prop_pose_handler: OnPropPose | None = None
        self._drop_pose_handler: OnPropPose | None = None
        self._avatar_pose_handler: OnAvatarPose | None = None
        self._footstep_handler: Callable[[str, bytes], None] | None = None
        self._weapon_shot_handler: Callable[[str, bytes], None] | None = None
        self._enroll = enroll
        self._guest_routes: dict[str, _GameRoute] = {}
        self._protocols: dict[str, _HostProtocol] = {}
        self._catalog_protocols: dict[str, _HostProtocol] = {}
        self._native_admission: frozenset[str] | None = None
        self._game_route_holds = 0
        self._game_route_generation = 0
        self._gameplay_notice_revision = 0
        self._lock = asyncio.Lock()
        self._tasks: set[asyncio.Task[None]] = set()
        self._closed = False
        self._stats = _TransportStatistics()

    def statistics(self) -> dict[str, int]:
        """Report cumulative counters across this host link's QUIC connections.

        Outer byte counts are UDP payloads assigned to those connections. They
        exclude IP/UDP headers and server Retry or version negotiation.
        """
        return asdict(self._stats)

    @property
    def address(self) -> Address:
        # aioquic's public serve() result exposes the datagram transport here.
        return _address(self._server._transport)

    def guest_endpoint(self, guest_id: str) -> Address | None:
        route = self._guest_routes.get(guest_id)
        return _address(route.transport) if route else None

    def guest_runtime_id(self, guest_id: str) -> str | None:
        """Identify the game process associated with a connected or cached relay."""
        route = self._guest_routes.get(guest_id)
        return route.runtime_id if route else None

    def connected(self, guest_id: str) -> bool:
        """Return whether the guest currently has an admitted game link."""
        protocol = self._protocols.get(guest_id)
        return bool(protocol and protocol.authorized and protocol.game_access)

    def restrict_game_routes(self, allowed: set[str] | None) -> None:
        """Gate Unreal packets independently of authenticated control traffic."""
        current = None if allowed is None else frozenset(allowed)
        if current != self._native_admission:
            previous = self._native_admission
            self._native_admission = current
            self._game_route_generation += 1
            for guest, protocol in self._protocols.items():
                if (previous is None or guest in previous) != (current is None or guest in current):
                    protocol.retire_game_datagrams()

    @contextmanager
    def hold_game_routes(self) -> Iterator[None]:
        """Pause gameplay UDP without altering the current admissions or control streams."""
        self._game_route_holds += 1
        self._game_route_generation += 1
        for protocol in self._protocols.values():
            protocol.retire_game_datagrams()
        try:
            yield
        finally:
            self._game_route_holds -= 1

    def _native_route_permitted(self, guest_id: str) -> bool:
        return self._game_route_holds == 0 and (self._native_admission is None or guest_id in self._native_admission)

    async def release_guest(self, guest_id: str, *, runtime_id: str | None = None) -> bool:
        """Retire a disconnected guest's cached UDP endpoint, optionally for an exact runtime."""
        async with self._lock:
            protocol = self._protocols.get(guest_id)
            if protocol and protocol.game_access:
                return False
            route = self._guest_routes.get(guest_id)
            if route is None or runtime_id is not None and route.runtime_id != runtime_id:
                return False
            del self._guest_routes[guest_id]
            route.transport.abort()
            return True

    async def abort_guest_route(self, guest_id: str) -> None:
        """Close the admitted peer and its route after failed native enrollment."""
        async with self._lock:
            protocol = self._protocols.get(guest_id)
            if protocol and protocol.game_access:
                protocol.close(error_code=_APP_ERROR, reason_phrase="native enrollment failed")
                await self._release_locked(protocol)
            route = self._guest_routes.pop(guest_id, None)
            if route is not None:
                route.transport.abort()

    async def _create_game_route(self, guest_id: str) -> asyncio.DatagramTransport:
        transport = None

        def receive(data: bytes, _: Address) -> None:
            current = self._guest_routes.get(guest_id)
            if current is not None and current.transport is transport:
                self._from_game(guest_id, data)

        transport, _ = await asyncio.get_running_loop().create_datagram_endpoint(
            lambda: _LocalUdp(receive),
            local_addr=(self._game_address[0], 0),
            remote_addr=self._game_address,
        )
        return transport

    async def refresh_guest_game_route(self, guest_id: str) -> None:
        """Replace one authorized Unreal relay socket without interrupting QUIC."""
        async with self._lock:
            if self._closed or not self.connected(guest_id) or not self._native_route_permitted(guest_id):
                raise LinkError("the guest's Unreal relay route is unavailable")
            prior = self._guest_routes.get(guest_id)
            if prior is None:
                raise LinkError("the guest has no Unreal relay route")
            route = _GameRoute(await self._create_game_route(guest_id), prior.runtime_id)
            if self._closed or not self.connected(guest_id) or not self._native_route_permitted(guest_id):
                route.transport.abort()
                raise LinkError("the guest's Unreal relay route changed")
            self._guest_routes[guest_id] = route
            self._protocols[guest_id].retire_game_datagrams()
            prior.transport.abort()

    async def refresh_game_routes(self) -> None:
        """Rebuild Unreal relay routes after the new listener is ready.

        Keep each successful guest's control link. A guest without a new socket
        reconnects through the usual admission and retained character lease.
        """
        async with self._lock:
            if self._closed:
                raise LinkError("host link is closed")
            refreshed: dict[str, _GameRoute] = {}
            failed: list[tuple[str, _HostProtocol]] = []
            try:
                for guest_id, protocol in self._protocols.items():
                    if self.connected(guest_id):
                        prior = self._guest_routes[guest_id]
                        try:
                            endpoint = await self._create_game_route(guest_id)
                        except OSError:
                            failed.append((guest_id, protocol))
                        else:
                            refreshed[guest_id] = _GameRoute(endpoint, prior.runtime_id)
                if self._closed:
                    raise LinkError("host link is closed")
                for guest_id in tuple(refreshed):
                    if not self.connected(guest_id):
                        refreshed.pop(guest_id).transport.abort()
            except BaseException:
                for route in refreshed.values():
                    route.transport.abort()
                raise

            old_routes, self._guest_routes = self._guest_routes, refreshed
            for guest_id in old_routes:
                if (protocol := self._protocols.get(guest_id)) is not None:
                    protocol.retire_game_datagrams()
            for route in old_routes.values():
                route.transport.abort()
            # Close every failed peer before invoking callbacks that can await.
            for guest_id, protocol in failed:
                _LOG.warning("Could not reopen the Unreal relay for guest %s after travel", guest_id)
                protocol.close(error_code=_APP_ERROR, reason_phrase="game route unavailable after travel")
            for _, protocol in failed:
                await self._release_locked(protocol)

    def _spawn(self, callback: Callable[..., Coroutine[Any, Any, None]], *args: Any) -> None:
        # aioquic can deliver termination events after the server has closed.
        # HostLink.close releases the active guests and drains its tasks.
        if self._closed:
            return
        task = asyncio.create_task(callback(*args))
        self._tasks.add(task)
        task.add_done_callback(self._task_finished)

    def _task_finished(self, task: asyncio.Task[None]) -> None:
        self._tasks.discard(task)
        if not task.cancelled() and task.exception() is not None:
            _LOG.warning("Host link task failed")

    async def _admit(self, protocol: _HostProtocol, request: Admission) -> bytes:
        guest_id = request["guest_id"]
        catalog = request.get("catalog") is True
        runtime_id = request.get("runtime_id")
        links = self._catalog_protocols if catalog else self._protocols
        async with self._lock:
            if self._closed or protocol.terminated:
                return _encode(_rejection("host_unavailable"))
            if guest_id in links:
                return _encode(_rejection("guest_already_connected"))
            if catalog and len(links) >= _MAX_CATALOG_LINKS:
                return _encode(_rejection("catalog_capacity"))
            if not catalog and len(links) >= self._max_game_guests:
                reason = "guest_already_connected" if self._max_game_guests == 1 else "party_full"
                return _encode(_rejection(reason))

            route = prior = None
            rotate = False
            try:
                async with asyncio.timeout(_ADMISSION_TIMEOUT):
                    response = self._admit_callback(request)
                    if inspect.isawaitable(response):
                        response = await response
                if isinstance(response, dict) and response.get("accepted") is True:
                    game_access = response.get("game_access") is not False
                    if game_access == catalog:
                        raise LinkError("admission granted access for the wrong link type")
                    # Take ownership of a game reservation before validating the
                    # result or opening a relay. Failures below release it.
                    protocol.guest_id = guest_id
                    protocol.game_access = game_access
                    links[guest_id] = protocol
                _validate_response(response)
                # The admission callback authorizes replacement only after its native roster check.
                rotate = response.get("rotate_game_route", False)
                if type(rotate) is not bool or rotate and (not protocol.game_access or runtime_id is None):
                    raise LinkError("invalid game relay rotation")
                if "rotate_game_route" in response:
                    response = {key: value for key, value in response.items() if key != "rotate_game_route"}
                payload = _encode(response)
                if not response["accepted"]:
                    return payload
                if protocol.terminated or self._closed:
                    return _encode(_rejection("host_unavailable"))

                prior = self._guest_routes.get(guest_id)
                if protocol.game_access and prior and prior.runtime_id != runtime_id and not rotate:
                    return _encode(_rejection("native_runtime_retiring"))
                if protocol.game_access and (prior is None or rotate):
                    if prior is None and len(self._guest_routes) >= _MAX_CACHED_GUESTS:
                        return _encode(_rejection("guest_endpoint_capacity"))
                    route = _GameRoute(await self._create_game_route(guest_id), runtime_id)
                if protocol.terminated or self._closed:
                    return _encode(_rejection("host_unavailable"))
                if route is not None:
                    self._guest_routes[guest_id] = route
                    if prior is not None:
                        prior.transport.abort()
                protocol.authorized = True
                protocol._pace_game_acknowledgments()
                return payload
            except Exception:
                _LOG.warning("Host link admission failed")
                return _encode(_rejection("admission_failed"))
            finally:
                if not protocol.authorized and links.get(guest_id) is protocol:
                    if route is not None:
                        route.transport.abort()
                    # The callback already verified that the old native seat can be replaced.
                    if rotate is True and prior is not None and self._guest_routes.get(guest_id) is prior:
                        del self._guest_routes[guest_id]
                        prior.transport.abort()
                    await self._release_locked(protocol)

    async def _run_action(self, protocol: _HostProtocol, action: _IncomingAction, snapshot_limit: int) -> bytes | None:
        guest_id = protocol.guest_id
        links = self._protocols if protocol.game_access else self._catalog_protocols

        def current():
            return (not self._closed and protocol.authorized and not protocol.terminated and not action.abandoned
                    and guest_id is not None and links.get(guest_id) is protocol)

        if not current():
            return _encode_action({"error": "failed"})
        if self._request_callback is None:
            return _encode_action({"error": "disabled"})
        try:
            payload = _decode_request(bytes(action.body),
                                      compressed_requests=protocol.game_access and protocol.compressed_requests)
        except LinkError:
            return _encode_action({"error": "invalid"})
        if not protocol.game_access and payload.get("action") not in ("characters", "create-character"):
            return _encode_action({"error": "catalog_only"})
        action.snapshot = payload.get("action") == "snapshot"
        self._stats.snapshot_requests_received += action.snapshot
        notice = protocol._latest_gameplay_notice if action.snapshot else None
        token = host_action_current.set(current)
        try:
            timeout = (CHARACTER_CREATION_TIMEOUT if not protocol.game_access and payload.get("action") == "create-character"
                       else checkpoint_action_timeout(payload) or _ACTION_TIMEOUT)
            async with asyncio.timeout(timeout):
                result = self._request_callback(guest_id, payload)
                if inspect.isawaitable(result):
                    result = await result
                if not current():
                    return None
                if not isinstance(result, dict):
                    raise LinkError("invalid application callback response")
                # Only acknowledge notices queued before the authoritative read.
                # A newer notice may refer to a change made while it awaited.
                if (notice and result.get("zone_epoch") == notice[0] and result.get("ok") is True
                        and result.get("travel_in_progress") is not True
                        and ("gameplay" in result or GAMEPLAY_DELTA in result)
                        and protocol._loop.time() - notice[2] <= _GAMEPLAY_NOTICE_REPLY_MAX_AGE):
                    result = {**result, _GAMEPLAY_NOTICE_REPLY: notice[1]}
                return _encode_response(result, snapshot=action.snapshot, snapshot_limit=snapshot_limit,
                                        compress_interaction=protocol.game_access, stats=self._stats)
        except TimeoutError:
            return _encode_action({"error": "timed_out"})
        except Exception:
            _LOG.warning("Host application request failed")
            return _encode_action({"error": "failed"})
        finally:
            host_action_current.reset(token)

    async def _release(self, protocol: _HostProtocol) -> None:
        async with self._lock:
            await self._release_locked(protocol)

    async def _release_locked(self, protocol: _HostProtocol) -> None:
        guest_id = protocol.guest_id
        links = self._protocols if protocol.game_access else self._catalog_protocols
        if guest_id is None or links.get(guest_id) is not protocol:
            return
        del links[guest_id]
        protocol.authorized = False
        was_game_link = protocol.game_access
        protocol.game_access = False
        if not was_game_link or self._disconnect_callback is None:
            return
        try:
            async with asyncio.timeout(_ADMISSION_TIMEOUT):
                result = self._disconnect_callback(guest_id)
                if inspect.isawaitable(result):
                    await result
        except Exception:
            _LOG.warning("Host link disconnect callback failed")

    async def announce_session_end(self, session_id: str, revision: int, *, recovery: bool = False) -> int:
        """Send the committed terminal outcome on the exact admitted peers' reliable streams."""
        if not _valid_session_end(session_id, revision) or type(recovery) is not bool:
            raise ValueError("Invalid orderly session end")
        outcome = {"session_id": session_id, "revision": revision}
        if recovery:
            outcome["recover"] = True
        body = _encode_action(outcome)
        recipients = []
        for protocol in tuple(self._protocols.values()):
            if protocol.authorized and protocol.game_access and not protocol.terminated:
                try:
                    recipients.append(protocol.send_session_end(body))
                except (OSError, RuntimeError):
                    _LOG.warning("An admitted guest could not receive the committed session end")
        if recipients:
            try:
                async with asyncio.timeout(_END_SESSION_TIMEOUT):
                    await asyncio.gather(*(ack.wait() for ack in recipients))
            except TimeoutError:
                pass
        return sum(ack.is_set() for ack in recipients)

    def _to_game(self, protocol: _HostProtocol, data: bytes) -> None:
        guest_id = protocol.guest_id
        if guest_id is None or self._protocols.get(guest_id) is not protocol:
            self._stats.game_packets_not_delivered += 1
            return
        if protocol.authorized and protocol.game_access and self._native_route_permitted(guest_id):
            route = self._guest_routes.get(guest_id)
            if route is not None:
                route.transport.sendto(data)
                self._stats.game_packets_delivered += 1
                self._stats.game_payload_bytes_delivered += len(data)
                return
        self._stats.game_packets_not_delivered += 1

    def _from_game(self, guest_id: str, data: bytes) -> None:
        protocol = self._protocols.get(guest_id)
        if protocol is not None and self._native_route_permitted(guest_id):
            protocol.forward_game_packet(data)

    def set_drop_pose_handler(self, handler: OnPropPose | None) -> None:
        self._drop_pose_handler = handler

    def _receive_drop_pose(self, protocol: _HostProtocol, data: bytes) -> None:
        handler = self._drop_pose_handler
        if handler is not None and (guest_id := self._pose_source(protocol, data)) is not None:
            handler(guest_id, data)

    def set_prop_pose_handler(self, handler: OnPropPose | None) -> None:
        """Set the synchronous recipient of transient, admitted guest prop poses."""
        self._prop_pose_handler = handler

    def _pose_source(self, protocol: _HostProtocol, data: bytes) -> str | None:
        guest_id = protocol.guest_id
        if (not self._closed and guest_id is not None and protocol.authorized and protocol.game_access
                and not protocol.terminated and self._protocols.get(guest_id) is protocol
                and guest_id in self._guest_routes and self._native_route_permitted(guest_id)
                and 0 < len(data) <= _FRAGMENT_SIZE):
            return guest_id
        return None

    def _receive_prop_pose(self, protocol: _HostProtocol, data: bytes) -> None:
        handler = self._prop_pose_handler
        if handler is not None and (guest_id := self._pose_source(protocol, data)) is not None:
            self._stats.prop_pose_datagrams_received += 1
            handler(guest_id, data)

    def set_avatar_pose_handler(self, handler: OnAvatarPose | None) -> None:
        """Set the synchronous recipient of transient, admitted guest avatar poses."""
        self._avatar_pose_handler = handler

    def _receive_avatar_pose(self, protocol: _HostProtocol, data: bytes) -> None:
        handler = self._avatar_pose_handler
        if handler is not None and (guest_id := self._pose_source(protocol, data)) is not None:
            self._stats.avatar_pose_datagrams_received += 1
            handler(guest_id, data)

    def send_drop_poses(self, frames_for: Callable[[str], Sequence[bytes]], allowed: Callable[[str], bool]) -> None:
        for guest_id, protocol in self._protocols.items():
            if (self.connected(guest_id) and guest_id in self._guest_routes
                    and self._native_route_permitted(guest_id) and allowed(guest_id)
                    and (frames := frames_for(guest_id))):
                protocol.defer_presentation(_DROP_POSE_HEADER, frames, allowed)

    def send_avatar_pose(self, data: bytes, allowed: Callable[[str], bool]) -> None:
        """Offer one replaceable pose frame to each eligible guest game link."""
        if isinstance(data, bytes) and 0 < len(data) <= _FRAGMENT_SIZE:
            self._send_presentation(_AVATAR_POSE_HEADER, (data,),
                                    lambda guest_id: guest_id in self._guest_routes and allowed(guest_id))

    def send_avatar_views(self, frame_for: Callable[[str], bytes | None]) -> set[str]:
        """Build each view only for an admitted and unblocked game link."""
        queued = set()
        for guest_id, protocol in self._protocols.items():
            if (self.connected(guest_id) and guest_id in self._guest_routes
                    and self._native_route_permitted(guest_id)
                    and (frame := frame_for(guest_id)) is not None
                    and protocol.defer_presentation(_AVATAR_POSE_HEADER, (frame,))):
                queued.add(guest_id)
        return queued

    def set_footstep_handler(self, handler: Callable[[str, bytes], None] | None) -> None:
        self._footstep_handler = handler

    def _receive_footstep(self, protocol: _HostProtocol, data: bytes) -> None:
        handler = self._footstep_handler
        if handler is not None and len(data) <= _FOOTSTEP_MAX_SIZE and (guest_id := self._pose_source(protocol, data)) is not None:
            handler(guest_id, data)

    def send_footstep(self, data: bytes, allowed: Callable[[str], bool]) -> None:
        if isinstance(data, bytes) and 0 < len(data) <= _FOOTSTEP_MAX_SIZE:
            self._send_presentation(_FOOTSTEP_HEADER, (data,),
                                    lambda guest_id: guest_id in self._guest_routes and allowed(guest_id))

    def send_weapon_shots(self, cues: Sequence[bytes], allowed: Callable[[str], bool]) -> None:
        self._send_presentation(_WEAPON_SHOT_HEADER, cues, allowed)

    def set_weapon_shot_handler(self, handler: Callable[[str, bytes], None] | None) -> None:
        self._weapon_shot_handler = handler

    def _receive_weapon_shot(self, protocol: _HostProtocol, data: bytes) -> None:
        handler = self._weapon_shot_handler
        if handler is not None and (guest_id := self._pose_source(protocol, data)) is not None:
            handler(guest_id, data)

    def send_loot_motion(self, frames: Sequence[bytes], allowed: Callable[[str], bool]) -> None:
        self._send_presentation(_LOOT_MOTION_HEADER, frames, allowed)

    def send_gameplay_change(self, epoch: str, *, allowed: Callable[[str], bool] | None = None) -> None:
        """Hint that the current visit has newer authoritative snapshot state."""
        visit = bytes.fromhex(epoch)
        if len(visit) != 16:
            return
        self._gameplay_notice_revision += 1
        revision = self._gameplay_notice_revision
        self._send_presentation(_GAMEPLAY_CHANGE_HEADER, (_GAMEPLAY_NOTICE.pack(visit, revision),),
                                allowed if allowed is not None else lambda _: True, notice=(epoch, revision))

    def _send_presentation(self, header: bytes, frames: Sequence[bytes], allowed: Callable[[str], bool], *,
                           notice: tuple[str, int] | None = None) -> None:
        for guest_id, protocol in self._protocols.items():
            if self.connected(guest_id) and self._native_route_permitted(guest_id) and allowed(guest_id):
                if header in _POSE_HEADERS or header in (_LOOT_MOTION_HEADER, _GAMEPLAY_CHANGE_HEADER):
                    if notice is not None and not protocol.gameplay_notice_revisions:
                        protocol.defer_presentation(header, (frames[0][:16],), allowed)
                    elif protocol.defer_presentation(header, frames, allowed) and notice is not None:
                        protocol._latest_gameplay_notice = *notice, protocol._loop.time()
                    continue
                queued = False
                for data in frames:
                    if protocol._queue_presentation(header, data):
                        queued = True
                if queued:
                    # Keep each cue as its own QUIC frame and let QUIC pack the burst.
                    protocol.transmit()

    async def close(self) -> None:
        if self._closed:
            return
        self._closed = True
        async with self._lock:
            for protocol in (*self._protocols.values(), *self._catalog_protocols.values()):
                await self._release_locked(protocol)
            self._server.close()
            for route in self._guest_routes.values():
                route.transport.abort()
            self._guest_routes.clear()
        if self._tasks:
            await asyncio.gather(*self._tasks, return_exceptions=True)
        # Give the QUIC close send a turn before finishing the UDP transport.
        # Windows may otherwise leave a socket with an in-flight write open.
        await asyncio.sleep(0)
        self._server._transport.abort()
        await asyncio.sleep(0)


async def start_host(
    bind_host: str,
    bind_port: int,
    game_host: str,
    game_port: int,
    identity: ServerIdentity,
    admit: Admit,
    on_disconnect: OnDisconnect | None = None,
    *,
    on_request: OnRequest | None = None,
    max_game_guests: int = 1,
    enroll: Enroll | None = None,
) -> HostLink:
    """Open a private game relay and optionally serve admitted application requests."""
    if not _is_loopback(game_host):
        raise ValueError("Unreal relay endpoint must be a loopback address")
    link = HostLink((game_host, game_port), admit, on_disconnect, on_request, max_game_guests=max_game_guests,
                    enroll=enroll)
    configuration = _configuration(is_client=False)
    configuration.certificate = identity.certificate
    configuration.private_key = identity.private_key
    link._server = await serve(
        bind_host, bind_port, configuration=configuration,
        create_protocol=lambda *args, **kwargs: _HostProtocol(link, *args, **kwargs),
        retry=True,
    )
    ignore_peer_resets(link._server._transport)
    if timing := interaction_timing.active.get():
        timing.bind_link(link.statistics)
    return link


@dataclass(frozen=True)
class _GameplayChange:
    received: float
    epoch: str
    revision: int
    may_retry: bool = True

    def fresh(self, now: float) -> bool:
        return 0 <= now - self.received <= _GAMEPLAY_CHANGE_MAX_AGE


class _ClientProtocol(_LinkProtocol):
    def __init__(self, client: ClientLink, *args: Any, **kwargs: Any) -> None:
        super().__init__(client._stats, *args, **kwargs)
        self.client = client
        self.handshake = asyncio.Event()
        self.reply = asyncio.Event()
        self.response: Admission | None = None
        self._actions: dict[int, _OutgoingAction] = {}
        self._session_end_bytes = bytearray()
        self.session_end: tuple[str, int] | None = None
        self.session_recovery = False
        self.avatar_pose: tuple[float, bytes] | None = None
        self.gameplay_change: _GameplayChange | None = None
        self._latest_gameplay_notice = 0
        self.keepalive_rtt_us = -1
        self._keepalive_serial = 0
        self._keepalive_latest_ack = 0
        self._keepalive_probes: dict[int, int] = {}

    def transmit(self) -> None:
        if self._actions and self.authorized and not self.terminated:
            for stream_id, action in self._actions.items():
                # Cancellation marks the reply future before the task handling it resumes.
                # An incoming datagram can flush the still-unsent request in between.
                if action.snapshot and action.response.cancelled():
                    self._abandon_snapshot(stream_id, action)
        super().transmit()

    def _abandon_snapshot(self, stream_id: int, action: _OutgoingAction) -> None:
        if action.abandoned:
            return
        action.abandoned = True
        self._reserved_streams.pop(stream_id, None)
        with suppress(OSError, ValueError):
            stream = self._quic._streams.get(stream_id)
            if stream is not None and stream.sender.highest_offset == 0:
                self._quic.reset_stream(stream_id, _SNAPSHOT_CANCELLED)
            self._quic.stop_stream(stream_id, _SNAPSHOT_CANCELLED)

    def quic_event_received(self, event: events.QuicEvent) -> None:
        if isinstance(event, events.HandshakeCompleted):
            self._negotiate_capabilities(event.alpn_protocol)
            self.handshake.set()
        elif isinstance(event, events.PingAcknowledged) and not self.game_access:
            self._acknowledge_keepalive(event.uid)
        elif isinstance(event, events.StreamDataReceived):
            if event.stream_id == _ADMISSION_STREAM:
                payload = self._admission_payload(event)
                if payload is not None:
                    try:
                        self.response = _decode(payload)
                        _validate_response(self.response)
                        self.authorized = self.response["accepted"]
                        self.game_access = self.authorized and self.response.get("game_access", True)
                        self._pace_game_acknowledgments()
                    except LinkError:
                        self.response = None
                    self.reply.set()
            elif event.stream_id == _END_SESSION_STREAM:
                self._read_session_end(event)
            else:
                self._read_action_response(event)
        elif isinstance(event, (events.StreamReset, events.StopSendingReceived)):
            action = self._actions.get(event.stream_id)
            if action is not None and not action.response.done():
                action.response.set_exception(LinkError("application request stream closed"))
        elif isinstance(event, events.DatagramFrameReceived):
            self._measure_received_datagram(event.data)
            header = event.data[:_FRAGMENT_HEADER.size]
            if header == _HEARTBEAT_HEADER:
                payload = event.data[_FRAGMENT_HEADER.size:]
                if (self.client._protocol is self and self.authorized and self.game_access and not self.terminated
                        and self.session_end is None and len(payload) == _HEARTBEAT_SEQUENCE.size):
                    sequence, = _HEARTBEAT_SEQUENCE.unpack(payload)
                    self._acknowledge_keepalive(sequence)
                return
            if header == _AVATAR_POSE_HEADER:
                payload = event.data[_FRAGMENT_HEADER.size:]
                if (self.client._protocol is self and self.authorized and self.game_access and not self.terminated
                        and self.session_end is None and 0 < len(payload) <= _FRAGMENT_SIZE):
                    self.avatar_pose = (self._loop.time(), payload)
                    self._stats.avatar_pose_datagrams_received += 1
                return
            if header == _FOOTSTEP_HEADER:
                payload = event.data[_FRAGMENT_HEADER.size:]
                if (self.client._protocol is self and self.authorized and self.game_access and not self.terminated
                        and self.session_end is None and 0 < len(payload) <= _FOOTSTEP_MAX_SIZE):
                    self.client._footsteps.append((self._loop.time(), payload))
                return
            if header == _DROP_POSE_HEADER:
                if (self.client._protocol is self and self.authorized and self.game_access and not self.terminated
                        and self.session_end is None):
                    self.client._receive_drop_pose(event.data[_FRAGMENT_HEADER.size:], self._loop.time())
                return
            if header == _GAMEPLAY_CHANGE_HEADER:
                payload = event.data[_FRAGMENT_HEADER.size:]
                if (self.client._protocol is self and self.authorized and self.game_access and not self.terminated
                        and self.session_end is None):
                    if self.gameplay_notice_revisions:
                        if len(payload) != _GAMEPLAY_NOTICE.size:
                            return
                        epoch, revision = _GAMEPLAY_NOTICE.unpack(payload)
                        if revision <= self._latest_gameplay_notice:
                            return
                        self._latest_gameplay_notice = revision
                    elif len(payload) == 16:
                        epoch, revision = payload, 0
                    else:
                        return
                    self.gameplay_change = _GameplayChange(self._loop.time(), epoch.hex(), revision)
                    if handler := self.client._gameplay_change_handler:
                        handler()
                return
            if header in (_WEAPON_SHOT_HEADER, _LOOT_MOTION_HEADER):
                if self.authorized and self.game_access and not self.terminated:
                    payload = event.data[_FRAGMENT_HEADER.size:]
                    if header == _WEAPON_SHOT_HEADER:
                        self.client._receive_weapon_shot(payload, self._loop.time())
                    else:
                        self.client._receive_loot_motion(payload, self._loop.time())
                return
            packet = self._game_payload(event)
            if packet is not None:
                self.client._to_game(packet)
        elif isinstance(event, events.ConnectionTerminated):
            self.terminated = True
            self.authorized = False
            self.handshake.set()
            self.reply.set()
            for action in self._actions.values():
                if not action.response.done():
                    action.response.set_exception(LinkError("link disconnected during application request"))

    def _read_session_end(self, event: events.StreamDataReceived) -> None:
        if (not self.authorized or not self.game_access or self.session_end is not None
                or len(self._session_end_bytes) + len(event.data) > _END_SESSION_NOTICE_LIMIT):
            self.close(error_code=_APP_ERROR, reason_phrase="invalid session end notice")
            return
        self._session_end_bytes.extend(event.data)
        if not event.end_stream:
            return
        try:
            outcome = _decode_action(bytes(self._session_end_bytes))
            session, revision = outcome.get("session_id"), outcome.get("revision")
            recovery = outcome.pop("recover", False)
            if (outcome.keys() != {"session_id", "revision"} or type(recovery) is not bool
                    or not _valid_session_end(session, revision)
                    or self.response is None or session != self.response.get("session_id")):
                raise LinkError("invalid session end notice")
        except LinkError:
            self.close(error_code=_APP_ERROR, reason_phrase="invalid session end notice")
            return
        self.session_end = (session, revision)
        self.session_recovery = recovery
        self._send_action_stream(_END_SESSION_STREAM, _END_SESSION_ACK)

    async def request(self, body: bytes, timeout: float, *, snapshot: bool = False) -> Action:
        if len(self._actions) >= _MAX_ACTIONS:
            raise LinkError("too many application requests pending")
        stream_id = self._quic.get_next_available_stream_id()
        action = self._actions[stream_id] = _OutgoingAction(self._loop.create_future(), snapshot=snapshot)
        timing = interaction_timing.active.get() if self.game_access else None
        started = perf_counter_ns() if timing is not None else None
        accepted = None
        try:
            self._send_action_stream(stream_id, body, snapshot=snapshot)
            self._stats.snapshot_requests_issued += snapshot
            async with asyncio.timeout(timeout):
                result = await action.response
            if timing is not None:
                accepted = result.get("ok") is True
            return result
        except (TimeoutError, asyncio.CancelledError) as error:
            if snapshot and self.authorized and not self.terminated:
                # Stop the obsolete reply without promising rollback of a request
                # already delivered to the host.
                self._abandon_snapshot(stream_id, action)
                with suppress(OSError, ValueError):
                    self.transmit()
            if isinstance(error, TimeoutError):
                self._stats.snapshot_client_timeouts += snapshot
                raise ActionTimeout("application request timed out") from None
            raise
        finally:
            self._actions.pop(stream_id, None)
            if not action.response.done():
                action.response.cancel()
            if timing is not None:
                timing.guest_wire_request(snapshot, len(body), len(action.body), _FRAGMENT_SIZE,
                                          started, perf_counter_ns(), accepted)

    def _read_action_response(self, event: events.StreamDataReceived) -> None:
        stream_id = event.stream_id
        if (not self.authorized or not _application_stream(stream_id)
                or stream_id >= self._quic.get_next_available_stream_id()):
            self.close(error_code=_APP_ERROR, reason_phrase="unexpected application response")
            return
        action = self._actions.get(stream_id)
        if action is None or action.response.done():
            return
        limit = _MAX_SNAPSHOT_FRAME if action.snapshot else _MAX_ACTION_FRAME
        if len(action.body) + len(event.data) > limit:
            action.response.set_exception(LinkError("application response too large"))
            self.close(error_code=_APP_ERROR, reason_phrase="application response too large")
            return
        action.body.extend(event.data)
        if not event.end_stream:
            return
        try:
            started = perf_counter_ns() if action.snapshot else None
            envelope = _decode_response(bytes(action.body), snapshot=action.snapshot)
            result = envelope.get("result")
            if envelope.keys() == {"result"} and isinstance(result, dict):
                if started is not None:
                    elapsed = perf_counter_ns() - started
                    self._stats.snapshot_responses_decoded += 1
                    self._stats.snapshot_received_bytes += len(action.body)
                    delta = result.get(GAMEPLAY_DELTA)
                    fields = delta.get(GAMEPLAY_FIELD_CHANGES) if isinstance(delta, dict) else None
                    if isinstance(fields, dict) and GAMEPLAY_JOURNAL_ROWS in fields:
                        self._stats.snapshot_journal_deltas_decoded += 1
                    if isinstance(delta, dict) and delta.get(GAMEPLAY_ROSTERS):
                        self._stats.snapshot_roster_deltas_decoded += 1
                    self._stats.snapshot_decode_total_ns += elapsed
                    self._stats.snapshot_decode_max_ns = max(self._stats.snapshot_decode_max_ns, elapsed)
                action.response.set_result(result)
                return
            error = envelope.get("error")
            if envelope.keys() == {"error"} and isinstance(error, str) and error in _ACTION_ERRORS:
                if error == "timed_out":
                    raise ActionTimeout(_ACTION_ERRORS[error])
                raise LinkError(_ACTION_ERRORS[error])
            raise LinkError("invalid application response")
        except LinkError as error:
            action.response.set_exception(error)

    def _acknowledge_keepalive(self, sequence: int) -> None:
        sent_ns = self._keepalive_probes.pop(sequence, None)
        if sent_ns is None:
            return
        received_ns = perf_counter_ns()
        elapsed_us = (received_ns - sent_ns) // 1000
        if self._heartbeat_timing is not None and self.game_access:
            self._heartbeat_timing.received(sequence, received_ns)
        if self.game_access and (capture := interaction_timing.active.get()) is not None:
            capture.gameplay_heartbeat(elapsed_us)
        self._stats.keepalive_probes_acked += 1
        self._stats.keepalive_rtt_total_us += elapsed_us
        self._stats.keepalive_rtt_over_100ms += elapsed_us > 100_000
        if sequence > self._keepalive_latest_ack:
            self._keepalive_latest_ack = sequence
            self.keepalive_rtt_us = elapsed_us

    async def keepalive(self) -> None:
        interval = STATE_INTERVAL if self.game_access else _CATALOG_KEEPALIVE_INTERVAL
        async for _ in network_ticks(interval):
            if not self.authorized or self.terminated:
                return
            self._keepalive_serial += 1
            uid = self._keepalive_serial
            if self.game_access:
                # A heartbeat represents the current tick. Congested links replace
                # an unsent pulse, and a missing echo never holds the next tick.
                if not self._queue_presentation(_HEARTBEAT_HEADER, _HEARTBEAT_SEQUENCE.pack(uid)):
                    self._stats.keepalive_ticks_congested += 1
                    continue
                if len(self._keepalive_probes) >= _GAME_HEARTBEAT_HISTORY:
                    self._keepalive_probes.pop(next(iter(self._keepalive_probes)))
            else:
                if len(self._keepalive_probes) >= _MAX_CATALOG_KEEPALIVE_PROBES:
                    self._stats.keepalive_ticks_congested += 1
                    continue
                self._quic.send_ping(uid)
            sent_ns = self._keepalive_probes[uid] = perf_counter_ns()
            if self._heartbeat_timing is not None and self.game_access:
                self._heartbeat_timing.row(uid).queued_ns = sent_ns
            self._stats.keepalive_probes_queued += 1
            self.transmit()


@asynccontextmanager
async def _open_client_protocol(client: ClientLink, address: Address, configuration: QuicConfiguration):
    connection = QuicConnection(configuration=configuration)
    # Windows reports an implicit bind as wildcard even for a connected loopback peer.
    local = (address[0], 0) if _is_loopback(address[0]) else None
    transport, protocol = await asyncio.get_running_loop().create_datagram_endpoint(
        lambda: _ClientProtocol(client, connection), local_addr=local, remote_addr=address,
    )
    try:
        protocol.connect(transport.get_extra_info("peername"))
        yield protocol
    finally:
        try:
            protocol.close()
            await protocol.wait_closed()
        finally:
            transport.close()


async def direct_request(host: str, port: int, request: Admission, *, certificate: str | None) -> Admission:
    """Discover or enroll without opening a game relay, retrying one transport timeout."""
    if certificate is None and request != {"direct": "discover"}:
        raise ValueError("Only public host identity discovery can run without a certificate pin")
    configuration = _configuration(is_client=True)
    configuration.server_name = _TLS_NAME
    configuration.verify_mode = ssl.CERT_NONE if certificate is None else ssl.CERT_REQUIRED
    if certificate is not None:
        configuration.cadata, _ = _load_pinned_certificate(certificate)
    # Enrollment is idempotent for the exact campaign and credential. A retry
    # after a lost reply also keeps the original certificate pin.
    for attempt in range(2):
        client = ClientLink(catalog_only=True)
        try:
            async with asyncio.timeout(_DIRECT_REQUEST_TIMEOUT):
                async with _open_client_protocol(client, (host, port), configuration) as protocol:
                    await protocol.handshake.wait()
                    if protocol.terminated:
                        raise LinkError("The host identity could not be verified")
                    protocol.send_admission(_encode(request))
                    await protocol.reply.wait()
                    if protocol.response is None or protocol.terminated:
                        raise LinkError("The host did not answer the Direct IP request")
                    if protocol.response.get("game_access") is not False and protocol.response["accepted"]:
                        raise LinkError("Direct IP enrollment unexpectedly opened game access")
                    return protocol.response
        except LinkError:
            raise
        except OSError:
            if attempt:
                raise LinkError("The Direct IP address or port could not be reached") from None


class ClientLink:
    """Runs a local UDP tunnel and preserves its address across QUIC reconnects."""

    def __init__(self, *, catalog_only: bool = False, game_pid: int | None = None) -> None:
        self._lock = asyncio.Lock()
        self._closed = False
        self._catalog_only = catalog_only
        self._game_pid = game_pid
        self._runtime_id = None if catalog_only else secrets.token_hex(16)
        self._transport: asyncio.DatagramTransport | None = None
        self._protocol: _ClientProtocol | None = None
        self._context = None
        self._keepalive: asyncio.Task[None] | None = None
        self._game_endpoint: Address | None = None
        self._weapon_shots: deque[tuple[float, bytes]] = deque(maxlen=36)
        self._weapon_shots_received = asyncio.Event()
        self._footsteps: deque[tuple[float, bytes]] = deque(maxlen=16)
        self._loot_motion: deque[tuple[float, bytes]] = deque(maxlen=32)
        self._drop_poses: OrderedDict[bytes, tuple[float, int, bytes]] = OrderedDict()
        self._drop_pose_handler: Callable[[], None] | None = None
        self._gameplay_change_handler: Callable[[], None] | None = None
        self._snapshot_notice_receipt: tuple[_ClientProtocol, Action] | None = None
        self.game_local_datagrams = 0
        self.game_packets_sent = 0
        self.game_packets_received = 0
        self._stats = _TransportStatistics()

    def statistics(self) -> dict[str, int]:
        """Report cumulative counters and a transport RTT for the current link."""
        return {**asdict(self._stats), "keepalive_rtt_us": self._protocol.keepalive_rtt_us if self.connected else -1}

    @property
    def runtime_id(self) -> str | None:
        """Identify this game process across reconnects of its QUIC link."""
        return self._runtime_id

    @property
    def unreal_local_port(self) -> int | None:
        if self._game_endpoint is None or self._game_pid is None:
            return None
        return self._game_endpoint[1]

    @property
    def address(self) -> Address:
        if self._transport is None:
            raise LinkError("client link has no local Unreal endpoint")
        return _address(self._transport)

    @property
    def game_access(self) -> bool:
        protocol = self._protocol
        return bool(protocol and self.connected and protocol.game_access)

    @property
    def connected(self) -> bool:
        protocol = self._protocol
        return bool(protocol and protocol.authorized and not protocol.terminated)

    @property
    def session_end(self) -> tuple[str, int] | None:
        return self._protocol.session_end if self._protocol else None

    @property
    def session_recovery(self) -> bool:
        return self._protocol is not None and self._protocol.session_recovery

    async def connect(
        self,
        host: str,
        port: int,
        certificate_pem: str,
        request: Admission,
        timeout: float = 10.0,
    ) -> Admission:
        _validate_request(request)
        if self._catalog_only and request.get("catalog") is not True:
            raise LinkError("this client requires catalog admission")
        payload = _encode(request)
        pinned, _ = _load_pinned_certificate(certificate_pem)

        async with self._lock:
            if self._closed or self.connected:
                raise LinkError("client link is closed or already connected")
            await self._disconnect_locked()
            configuration = _configuration(is_client=True)
            configuration.server_name = _TLS_NAME
            configuration.verify_mode = ssl.CERT_REQUIRED
            configuration.cadata = pinned
            context = _open_client_protocol(self, (host, port), configuration)
            entered = False
            keep_context = False
            try:
                async with asyncio.timeout(timeout):
                    protocol = await context.__aenter__()
                    entered = True
                    await protocol.handshake.wait()
                    if protocol.terminated:
                        raise LinkError("link handshake failed")
                    protocol.send_admission(payload)
                    await protocol.reply.wait()
                    if protocol.response is None or protocol.terminated:
                        raise LinkError("link admission failed")
                    if protocol.response["accepted"]:
                        if self._catalog_only and protocol.game_access:
                            raise LinkError("host did not grant catalog-only admission")
                        self._protocol = protocol
                        self._context = context
                        self._keepalive = asyncio.create_task(protocol.keepalive())
                        keep_context = True
                    return protocol.response
            except TimeoutError:
                raise LinkError("link handshake or admission timed out") from None
            except LinkError:
                raise
            except OSError:
                raise LinkError("could not open link") from None
            finally:
                if entered and not keep_context:
                    await context.__aexit__(None, None, None)

    async def request(self, payload: Action, *, timeout: float = 5.0) -> Action:
        """Send one reliable request as this link's admitted guest.

        A timeout or disconnect can occur after the application applied the
        request. Include an application transaction identifier when retrying.
        """
        if (type(timeout) not in (int, float) or not 0 < timeout <= 3600
                or not math.isfinite(timeout)):
            raise ValueError("application timeout must be positive and at most one hour")
        protocol = self._protocol
        if protocol is None or not protocol.authorized or protocol.terminated:
            raise LinkError("link is not admitted")
        snapshot = isinstance(payload, dict) and payload.get("action") == "snapshot"
        body = _encode_request(payload, compress=protocol.game_access and protocol.compressed_requests and not snapshot,
                               stats=self._stats)
        response = await protocol.request(body, timeout, snapshot=snapshot)
        if snapshot:
            self._snapshot_notice_receipt = ((protocol, response) if _GAMEPLAY_NOTICE_REPLY in response else None)
        return response

    def _from_game(self, data: bytes, address: Address) -> None:
        self.game_local_datagrams += 1
        if not _is_loopback(address[0]) or not 0 < len(data) <= _MAX_GAME_PACKET:
            return
        protocol = self._protocol
        if protocol is not None and self.game_access:
            if self._game_endpoint is None:
                if self._game_pid is not None:
                    try:
                        verify_loopback_socket(self._game_pid, address[1])
                    except (OSError, RuntimeError):
                        return
                self._game_endpoint = address
            if self._game_endpoint == address:
                protocol.forward_game_packet(data)
                self.game_packets_sent += 1

    def reset_game_endpoint(self) -> None:
        """Accept a new local Unreal socket on the next deliberate game join."""
        if self._protocol is not None:
            self._protocol.retire_game_datagrams()
        self._game_endpoint = None
        self.game_local_datagrams = 0
        self.game_packets_sent = self.game_packets_received = 0

    async def _open_game_socket(self, local_host: str, local_port: int) -> asyncio.DatagramTransport:
        transport = None

        def receive(data: bytes, address: Address) -> None:
            if self._transport is transport:
                self._from_game(data, address)

        transport, _ = await asyncio.get_running_loop().create_datagram_endpoint(
            lambda: _LocalUdp(receive), local_addr=(local_host, local_port),
        )
        return transport

    async def renew_game_endpoint(self) -> None:
        """Isolate a deliberate Unreal rejoin from late packets on the old port."""
        async with self._lock:
            if self._closed or self._transport is None:
                raise LinkError("client link has no local Unreal endpoint")
            prior = self._transport
            self._transport = await self._open_game_socket(self.address[0], 0)
            self.reset_game_endpoint()
            prior.abort()

    def _to_game(self, data: bytes) -> None:
        if self._transport is not None and self._game_endpoint is not None and not self._closed:
            self._transport.sendto(data, self._game_endpoint)
            self.game_packets_received += 1
            self._stats.game_packets_delivered += 1
            self._stats.game_payload_bytes_delivered += len(data)
        else:
            self._stats.game_packets_not_delivered += 1

    def _receive_weapon_shot(self, data: bytes, now: float) -> None:
        if 0 < len(data) <= _FRAGMENT_SIZE:
            self._weapon_shots.append((now, data))
            self._weapon_shots_received.set()

    async def wait_weapon_shots(self) -> None:
        await self._weapon_shots_received.wait()

    def weapon_shots_ready(self) -> bool:
        return bool(self._weapon_shots)

    def take_weapon_shots(self) -> list[bytes]:
        now = asyncio.get_running_loop().time()
        result = [data for received, data in self._weapon_shots if now - received <= _WEAPON_SHOT_MAX_AGE]
        self._weapon_shots.clear()
        self._weapon_shots_received.clear()
        return result

    def _send_pose(self, header: bytes, data: bytes) -> bool:
        protocol = self._protocol
        return bool(protocol is not None and not self._closed and protocol.session_end is None
                    and isinstance(data, bytes) and protocol._forward_presentation(header, data))

    def send_footstep(self, data: bytes) -> bool:
        return isinstance(data, bytes) and 0 < len(data) <= _FOOTSTEP_MAX_SIZE and self._send_pose(_FOOTSTEP_HEADER, data)

    def send_weapon_shot(self, data: bytes) -> bool:
        return self._send_pose(_WEAPON_SHOT_HEADER, data)

    def take_footsteps(self) -> list[bytes]:
        now = asyncio.get_running_loop().time()
        pending = [data for received, data in self._footsteps if now - received <= _FOOTSTEP_MAX_AGE]
        self._footsteps.clear()
        return pending

    def send_drop_pose(self, data: bytes) -> bool:
        return self._send_pose(_DROP_POSE_HEADER, data)

    def send_drop_poses(self, frames: Sequence[bytes]) -> None:
        protocol = self._protocol
        if protocol is None or self._closed or protocol.session_end is not None:
            return

        queued = False
        try:
            for data in frames:
                if not isinstance(data, bytes) or not 0 < len(data) <= _FRAGMENT_SIZE:
                    continue
                if protocol._queue_presentation(_DROP_POSE_HEADER, data):
                    queued = True
                elif queued:
                    # Give the full queue a send pass before refusing a pose from this batch.
                    queued = False
                    protocol.transmit()
                    queued = protocol._queue_presentation(_DROP_POSE_HEADER, data)
        finally:
            if queued:
                protocol._transmit_soon()

    def send_prop_pose(self, data: bytes) -> bool:
        """Queue one transient prop pose on the current authenticated game link."""
        return self._send_pose(_PROP_POSE_HEADER, data)

    def send_avatar_pose(self, data: bytes) -> bool:
        """Queue one transient avatar pose on the current authenticated game link."""
        return self._send_pose(_AVATAR_POSE_HEADER, data)

    def take_avatar_pose(self) -> bytes | None:
        """Consume the most recent arrival on the current link if it is still fresh."""
        protocol = self._protocol
        if not self.game_access or protocol is None or self._closed or protocol.session_end is not None:
            return None
        pose, protocol.avatar_pose = protocol.avatar_pose, None
        if pose is not None and 0 <= protocol._loop.time() - pose[0] <= _AVATAR_POSE_MAX_AGE:
            return pose[1]
        return None

    def _receive_loot_motion(self, data: bytes, now: float) -> None:
        if 0 < len(data) <= LOOT_MOTION_MAX_PACKET:
            self._stats.loot_motion_datagrams_received += 1
            self._stats.loot_motion_bytes_received += len(_LOOT_MOTION_HEADER) + len(data)
            self._loot_motion.append((now, data))

    def gameplay_changed(self, epoch: str) -> bool:
        protocol = self._protocol
        if not self.game_access or protocol is None or protocol.session_end is not None or not protocol.gameplay_change:
            return False
        notice = protocol.gameplay_change
        return notice.epoch == epoch and notice.fresh(protocol._loop.time())

    def acknowledge_gameplay_snapshot(self, reply: Action) -> None:
        """Discard an older notice after the guest validates the covering snapshot."""
        receipt = self._snapshot_notice_receipt
        if not receipt or receipt[1] is not reply:
            return
        self._snapshot_notice_receipt = None
        protocol = receipt[0]
        revision = reply.get(_GAMEPLAY_NOTICE_REPLY)
        if self._protocol is not protocol or type(revision) is not int or not 0 < revision < 2**64:
            return
        protocol._latest_gameplay_notice = max(protocol._latest_gameplay_notice, revision)
        if ((notice := protocol.gameplay_change) and notice.epoch == reply.get("zone_epoch")
                and 0 < notice.revision <= revision):
            protocol.gameplay_change = None

    def set_drop_pose_handler(self, handler: Callable[[], None] | None) -> None:
        self._drop_pose_handler = handler

    def _receive_drop_pose(self, data: bytes, now: float) -> None:
        if len(data) != DROP_POSE_SIZE or not data.startswith(DROP_POSE_TAG):
            return
        key = data[:_DROP_POSE_KEY_SIZE]
        sequence, = _DROP_POSE_SEQUENCE.unpack_from(data, _DROP_POSE_KEY_SIZE)
        if not sequence or data[_DROP_POSE_KEY_SIZE + _DROP_POSE_SEQUENCE.size] > 2:
            return
        pending = self._drop_poses
        previous = pending.get(key)
        if previous is not None and sequence <= previous[1]:
            return
        pending[key] = now, sequence, data
        pending.move_to_end(key)
        # Keep one pose per possible ledger item, including the reserved package slot.
        if len(pending) > MAX_STOCK_DROPS + 1:
            pending.popitem(last=False)
        if handler := self._drop_pose_handler:
            handler()

    def take_drop_poses(self) -> list[tuple[float, bytes]]:
        frames = [(received, frame) for received, _, frame in self._drop_poses.values()]
        self._drop_poses.clear()
        return frames

    def set_gameplay_change_handler(self, handler: Callable[[], None] | None) -> None:
        self._gameplay_change_handler = handler

    def consume_gameplay_change(self) -> tuple[_ClientProtocol, _GameplayChange] | None:
        protocol = self._protocol
        if protocol is not None and (notice := protocol.gameplay_change) is not None:
            protocol.gameplay_change = None
            return protocol, notice
        return None

    def retry_busy_gameplay_change(self, receipt: tuple[_ClientProtocol, _GameplayChange]) -> None:
        protocol, notice = receipt
        if (not notice.may_retry or self._protocol is not protocol or not self.game_access
                or protocol.session_end is not None or protocol.gameplay_change is not None
                or (notice.revision and notice.revision != protocol._latest_gameplay_notice)
                or not notice.fresh(protocol._loop.time())):
            return
        protocol.gameplay_change = _GameplayChange(notice.received, notice.epoch, notice.revision, may_retry=False)
        if handler := self._gameplay_change_handler:
            handler()

    def loot_motion_ready(self) -> bool:
        return bool(self._loot_motion)

    def take_loot_motion(self) -> list[tuple[float, bytes]]:
        frames = list(self._loot_motion)
        self._loot_motion.clear()
        return frames

    async def _disconnect_locked(self) -> None:
        self._snapshot_notice_receipt = None
        self._weapon_shots.clear()
        self._weapon_shots_received.clear()
        self._footsteps.clear()
        self._loot_motion.clear()
        self._drop_poses.clear()
        if self._keepalive is not None:
            self._keepalive.cancel()
            await asyncio.gather(self._keepalive, return_exceptions=True)
            self._keepalive = None
        self._protocol = None
        if self._context is not None:
            context, self._context = self._context, None
            await context.__aexit__(None, None, None)

    async def disconnect(self) -> None:
        async with self._lock:
            await self._disconnect_locked()

    async def close(self) -> None:
        async with self._lock:
            self._closed = True
            try:
                await self._disconnect_locked()
            finally:
                if self._transport is not None:
                    self._transport.abort()


@contextmanager
def measure_heartbeat_timing(transport: ClientLink | HostLink) -> Iterator[Callable[[], list[dict[str, int | None]]]]:
    """Trace one admitted gameplay seat without changing the heartbeat wire format."""
    if isinstance(transport, ClientLink):
        protocol = transport._protocol
    else:
        active = [peer for guest_id, peer in transport._protocols.items()
                  if transport.connected(guest_id) and peer.game_access]
        protocol = active[0] if len(active) == 1 else None
    if protocol is None or not protocol.authorized or not protocol.game_access or protocol.terminated:
        raise LinkError("heartbeat tracing requires one admitted gameplay seat")
    if protocol._heartbeat_timing is not None:
        raise LinkError("heartbeat timing is already being measured")
    original = protocol._transport
    with _measure_heartbeat_iocp(protocol) as iocp:
        trace = _HeartbeatTimingTrace(iocp)
        protocol._heartbeat_timing = trace
        protocol._transport = _HeartbeatTimingTransport(original, trace)
        try:
            yield trace.frame
        finally:
            protocol._transport = original
            protocol._heartbeat_timing = None


async def start_client(
    local_host: str = "127.0.0.1", local_port: int = 0, *, catalog_only: bool = False, game_pid: int | None = None,
) -> ClientLink:
    """Open a client, optionally without an Unreal loopback relay socket."""
    client = ClientLink(catalog_only=catalog_only, game_pid=game_pid)
    if not catalog_only:
        if not _is_loopback(local_host):
            raise ValueError("client Unreal endpoint must be a loopback address")
        client._transport = await client._open_game_socket(local_host, local_port)
        if timing := interaction_timing.active.get():
            timing.bind_link(client.statistics)
    return client

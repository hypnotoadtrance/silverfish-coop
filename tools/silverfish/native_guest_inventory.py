"""Bootstrap the ordinary native guest's retained save from its admitted host."""

import asyncio
import base64
import binascii
import contextlib
from dataclasses import dataclass
from hashlib import sha256
import re
import time
import uuid
import zlib

from .native_map_preflight import valid_campaign_package
from .native_resident_inventory_drop import CAPABILITY as HYDRATED_SAVE


ACTION = "native-guest-inventory-bootstrap"
RESULT = "native_guest_inventory_bootstrap"
MAX_BODY = 36 * 1024 * 1024
# A normal QUIC action body is limited to 32 KiB. Each compressed slice encodes
# to at most 24 KiB, leaving room for the authenticated inventory receipt.
CHUNK_BYTES = 18 * 1024
MAX_COMPRESSED = MAX_BODY + 64 * 1024
_MAX_INDEX = (MAX_COMPRESSED - 1) // CHUNK_BYTES
_SNAPSHOT_LEASE = 30.0
_RETRY_INTERVAL = 0.75
_TRANSFER_EXPIRED = "native_guest_inventory_transfer_expired"
_CHUNK_UNAVAILABLE = "native_guest_inventory_chunk_unavailable"
_TOKEN = re.compile(r"[0-9a-f]{32}")
_DIGEST = re.compile(r"[0-9a-f]{64}")
_INDEX = re.compile(r"(?:0|[1-9][0-9]{0,3})")
_NATIVE_STATUS = "native_resident_guest_status"
_HEADER = b"inventory-layout\t"
_CHARACTER = b"character-profile\t"
_CHARACTER_VERSION = b"1\t"
_MAX_CHARACTER_TEXT = 8192
_HEX_TEXT = re.compile(rb"[0-9A-F]+")


def _token(value):
    return isinstance(value, str) and _TOKEN.fullmatch(value) is not None and value != "0" * 32


def _valid_body(body):
    if (type(body) is not bytes or not 0 < len(body) <= MAX_BODY
            or not body.startswith(_HEADER) or not body.endswith(b"\n")):
        return False
    first_row = body.find(b"\n") + 1
    if not body.startswith(_CHARACTER, first_row):
        return True
    start = first_row + len(_CHARACTER)
    if not body.startswith(_CHARACTER_VERSION, start):
        return False
    start += len(_CHARACTER_VERSION)
    end = body.find(b"\n", start, start + 2 * _MAX_CHARACTER_TEXT + 1)
    size = end - start
    return 4 <= size <= 2 * _MAX_CHARACTER_TEXT and size % 2 == 0 and _HEX_TEXT.fullmatch(body, start, end) is not None


@dataclass(frozen=True)
class Visit:
    session: str
    epoch: str
    area: str
    character: str
    pawn: str

    @property
    def retained(self):
        return self.session, self.character


@dataclass
class Transfer:
    visit: Visit
    token: str
    revision: int
    raw_size: int
    digest: str
    compressed: bytes
    expires: float

    def frame(self, index):
        begin = index * CHUNK_BYTES
        end = min(begin + CHUNK_BYTES, len(self.compressed))
        if begin >= end:
            raise ValueError(_CHUNK_UNAVAILABLE)
        self.expires = time.monotonic() + _SNAPSHOT_LEASE
        return {RESULT: {
            "version": 1, "session": self.visit.session, "epoch": self.visit.epoch, "map": self.visit.area,
            "owner": self.visit.character, "transfer": self.token, "revision": self.revision, "index": index,
            "raw_bytes": self.raw_size, "compressed_bytes": len(self.compressed), "digest": self.digest,
            "payload": base64.b64encode(self.compressed[begin:end]).decode("ascii"),
        }}


class HostSnapshots:
    def __init__(self):
        self.transfers = {}
        self.revision = 0

    def expire(self):
        now = time.monotonic()
        for character, transfer in tuple(self.transfers.items()):
            if transfer.expires <= now:
                del self.transfers[character]

    @staticmethod
    def visit(host, guest_id, character, session, epoch, *, allow_unverified_checkpoint=False):
        owner = host.native_recipients().get(character)
        game = host.last_game
        area = game.get("map")
        identity = host.authenticated_guest(guest_id)
        if (not identity or identity[1] != character or not owner or not owner.get("connected")
                or not owner.get("pawn") or host.transitioning or host.stopping
                or (host.native_checkpoint_unsafe and not allow_unverified_checkpoint)
                or game.get("state") != "hosting" or not valid_campaign_package(area)
                or (session, epoch) != (host.control.generation, host.zone_epoch)):
            return None
        return Visit(session, epoch, area, character, owner["pawn"])

    @staticmethod
    def action_owner(host, guest_id, character, session, epoch):
        visit = HostSnapshots.visit(host, guest_id, character, session, epoch)
        if visit is None:
            return None
        lease = host.guest_lease_ids().get(character)
        route = getattr(getattr(host, "relay", None), "guest_runtime_id", None)
        # The route remembers the process through a control reconnect.
        return visit, lease, route(guest_id) if route is not None else None

    async def read(self, host, bridge, guest_id, character, operation, target):
        fields = target.split("@") if isinstance(target, str) and len(target) <= 70 else ()
        if (not _token(operation) or len(fields) != 3 or not _token(fields[0]) or not _token(fields[1])
                or not _INDEX.fullmatch(fields[2]) or int(fields[2]) > _MAX_INDEX):
            raise ValueError("native_guest_inventory_invalid_request")
        session, epoch, ordinal = fields
        index = int(ordinal)
        visit = self.visit(host, guest_id, character, session, epoch)
        if visit is None or bridge.local_bridge is None:
            raise RuntimeError("native_guest_inventory_host_view_unavailable")
        self.expire()
        transfer = self.transfers.get(character)
        if transfer and transfer.visit == visit and transfer.token == operation:
            return transfer.frame(index)
        if index != 0:
            raise RuntimeError(_TRANSFER_EXPIRED)

        body = await bridge.capture_guest_inventory(session, epoch, visit.area, character, visit.pawn)
        if not _valid_body(body):
            raise RuntimeError("native_guest_inventory_capture_invalid")
        compressed, digest = await asyncio.to_thread(_compress, body)
        if self.visit(host, guest_id, character, session, epoch) != visit:
            raise RuntimeError("native_guest_inventory_capture_stale")
        if len(compressed) > MAX_COMPRESSED:
            raise RuntimeError("native_guest_inventory_transfer_too_large")
        self.revision += 1
        if self.revision >= 2**53:
            raise RuntimeError("native_guest_inventory_revision_exhausted")
        self.transfers[character] = transfer = Transfer(
            visit, operation, self.revision, len(body), digest, compressed, time.monotonic() + _SNAPSHOT_LEASE,
        )
        return transfer.frame(0)


def _compress(body):
    return zlib.compress(body, level=1), sha256(body).hexdigest()


class Incoming:
    def __init__(self, visit, operation):
        self.visit = visit
        self.operation = operation
        self.stream = zlib.decompressobj()
        self.body = bytearray()
        self.hasher = sha256()
        self.header = None
        self.pending = 0
        self.index = 0
        self.completed = None

    def take(self, frame) -> None:
        visit = self.visit
        if (not isinstance(frame, dict) or type(frame.get("version")) is not int or frame["version"] != 1
                or type(frame.get("index")) is not int or frame["index"] != self.index
                or (frame.get("session"), frame.get("epoch"), frame.get("map"), frame.get("owner"), frame.get("transfer"))
                != (visit.session, visit.epoch, visit.area, visit.character, self.operation)):
            raise ValueError("native_guest_inventory_transfer_mismatch")
        revision, raw, encoded, digest = (frame.get(key) for key in (
            "revision", "raw_bytes", "compressed_bytes", "digest",
        ))
        if (type(revision) is not int or not 0 < revision < 2**53 or type(raw) is not int or not 0 < raw <= MAX_BODY
                or type(encoded) is not int or not 0 < encoded <= MAX_COMPRESSED
                or not isinstance(digest, str) or not _DIGEST.fullmatch(digest)):
            raise ValueError("native_guest_inventory_transfer_bounds")
        header = revision, raw, encoded, digest
        if self.header is None:
            self.header = header
            self.pending = encoded
        elif self.header != header:
            raise ValueError("native_guest_inventory_transfer_changed")
        text = frame.get("payload")
        expected = min(self.pending, CHUNK_BYTES)
        if not expected or not isinstance(text, str) or len(text) != 4 * ((expected + 2) // 3):
            raise ValueError("native_guest_inventory_chunk_size")
        try:
            chunk = base64.b64decode(text, validate=True)
            if len(chunk) != expected:
                raise ValueError("native_guest_inventory_chunk_size")
            fragment = self.stream.decompress(chunk, raw - len(self.body) + 1)
        except (binascii.Error, zlib.error) as error:
            raise ValueError("native_guest_inventory_chunk_encoding") from error
        self.pending -= expected
        if (len(self.body) + len(fragment) > raw or self.stream.unconsumed_tail or self.stream.unused_data
                or self.stream.eof != (self.pending == 0)):
            raise ValueError("native_guest_inventory_decompression_bounds")
        self.body.extend(fragment)
        self.hasher.update(fragment)
        self.index += 1
        if self.pending:
            return
        contents = bytes(self.body)
        if len(contents) != raw or self.hasher.hexdigest() != digest or not _valid_body(contents):
            raise ValueError("native_guest_inventory_body_mismatch")
        self.body.clear()
        self.completed = revision, contents


class GuestBootstrap:
    def __init__(self):
        self.hydrated = None
        self._receipt_sequence = -1
        self.running = None
        self.next_attempt = 0.0
        self.last_error = None
        self.attempt = None

    @staticmethod
    def visit(client):
        game = client.last_game
        if game.get(_NATIVE_STATUS) is not True:
            return None
        session, epoch, area = client.host_session, client.zone_epoch, client.expected_zone
        character = client.invite["character_id"]
        pawn = game.get("pawns", {}).get("local", {}).get("name")
        if (not _token(session) or not _token(epoch) or not valid_campaign_package(area) or not pawn
                or game.get("state") != "connected" or game.get("map") != area
                or game.get("native_guest_binding_pending")
                or game.get("save_scope") != uuid.UUID(character).hex or not client.transport.game_access
                or client.needs_travel or client.server_transitioning or client.stopping):
            return None
        return Visit(session, epoch, area, character, pawn)

    def ready(self, client):
        if client.last_game.get(_NATIVE_STATUS) is not True:
            return True
        visit = self.visit(client)
        return visit is not None and self._ready(client, visit)

    def _ready(self, client, visit):
        if self.hydrated is None or self.hydrated.retained != visit.retained:
            return False
        # A receipt covers the frames already published when it arrived. A
        # newer frame can report a replaced save even under the same pawn name.
        return (client.last_game.get(HYDRATED_SAVE) is True
                or self.hydrated == visit and client.last_game.get("sequence", -1) <= self._receipt_sequence)

    async def close(self):
        self.attempt = None
        await self._cancel_running()

    async def _cancel_running(self):
        running, self.running = self.running, None
        if running is not None:
            _, task = running
            task.cancel()
            with contextlib.suppress(asyncio.CancelledError):
                await task

    async def refresh(self):
        await self.close()
        self.hydrated = None
        self._receipt_sequence = -1

    async def sync(self, client):
        visit = self.visit(client)
        if self.running is not None and self.running[0] != visit:
            # A temporary transport gap can hide the visit while it is still resumable.
            await self._cancel_running()
        if self.running is not None:
            _, task = self.running
            if task.done():
                self.running = None
                await task
            return
        if visit is None or self._ready(client, visit):
            return
        if self.attempt is None or self.attempt.visit != visit:
            self.attempt = Incoming(visit, uuid.uuid4().hex)
            self.next_attempt = 0.0
            self.last_error = None
        if time.monotonic() >= self.next_attempt:
            self.running = visit, asyncio.create_task(self._hydrate(client, self.attempt))

    async def _hydrate(self, client, incoming):
        visit = incoming.visit
        try:
            while incoming.completed is None:
                if self.visit(client) != visit:
                    return
                target = f"{visit.session}@{visit.epoch}@{incoming.index}"
                reply = await client.transport.request(
                    {"action": ACTION, "operation_id": incoming.operation, "target": target, "zone_epoch": visit.epoch},
                    timeout=5,
                )
                if self.visit(client) != visit:
                    return
                if not isinstance(reply, dict) or reply.get("ok") is not True:
                    reason = reply.get("error") if isinstance(reply, dict) else None
                    if reason in (_TRANSFER_EXPIRED, _CHUNK_UNAVAILABLE):
                        self.attempt = Incoming(visit, uuid.uuid4().hex)
                    raise RuntimeError(reason or "native_guest_inventory_bootstrap_unavailable")
                try:
                    incoming.take(reply.get(RESULT))
                except ValueError:
                    self.attempt = Incoming(visit, uuid.uuid4().hex)
                    raise

            if self.visit(client) != visit:
                return
            # Keep the verified capture until the stock game confirms it.
            revision, body = incoming.completed
            scope = uuid.UUID(visit.character).hex
            receipt = await client.bridge.project_guest_inventory(
                visit.session, visit.epoch, visit.area, scope, visit.pawn, revision, body,
            )
            if (not isinstance(receipt, dict)
                    or (receipt.get("scope"), receipt.get("session"), receipt.get("epoch"), receipt.get("map"),
                        receipt.get("pawn"), receipt.get("revision"))
                    != (scope, visit.session, visit.epoch, visit.area, visit.pawn, revision)
                    or receipt.get("state") not in ("applied", "already_applied")):
                raise RuntimeError("native_guest_inventory_projection_mismatch")
        except (OSError, RuntimeError, ValueError) as error:
            if self.visit(client) != visit:
                return
            self.next_attempt = time.monotonic() + _RETRY_INTERVAL
            reason = str(error)[:200]
            if self.last_error != reason:
                self.last_error = reason
                with contextlib.suppress(OSError):
                    client.control.event("native_guest_inventory_bootstrap_unavailable", reason=reason)
            return
        if self.visit(client) != visit:
            return
        # The compact reply can arrive before the next gameplay status frame.
        latest = client.bridge.snapshot() or {}
        self.hydrated = visit
        self._receipt_sequence = max(client.last_game.get("sequence", -1), latest.get("sequence", -1))
        self.attempt = None
        with contextlib.suppress(OSError):
            client.control.event("native_guest_inventory_bootstrapped", session=visit.session, epoch=visit.epoch,
                                 area=visit.area, pawn=visit.pawn, revision=revision, state=receipt["state"])
        return True

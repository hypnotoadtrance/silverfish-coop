"""Keep invitation custody and authenticated character drafts private to one title."""

import asyncio
from collections.abc import Awaitable, Callable
from dataclasses import dataclass, field
from hashlib import sha256
from ipaddress import ip_address
import json
import math
from pathlib import Path
import re
import secrets
from tempfile import NamedTemporaryFile
from uuid import UUID

from . import direct_ip, link
from .campaign import linked_character_id, valid_steam_account
from .embedded_engine import _assert_no_reparse, _exact_existing
from .embedded_startup import INVITE_LIMIT, _read_file
from .join_admission import CHECKPOINT_PENDING
from .native_player_avatar import character_appearance
from .native_guest_creator import valid_profile
from .steam_transport import SteamRoute
from .title_form_model import GuestCharacter
from .title_handoff import TOKEN


REQUEST_FILE = "title-join-request.tsv"
RESPONSE_FILE = "title-join-response.tsv"
MAX_IMPORTS = 4
MAX_CHARACTERS = 64
MAX_OPERATIONS = 128
_AVATAR_LOOKUP_TIMEOUT = .75
_REQUEST_LIMIT = INVITE_LIMIT + 512
_RESPONSE_LIMIT = 30 * 1024
_ENVELOPE = re.compile(rb"1\t([0-9a-f]{32})\t([0-9a-f]{32})\t")
_COUNT = re.compile(rb"[1-9][0-9]{0,4}")
Catalog = Callable[[Path, Path, str | None, str | None], Awaitable[dict]]
Roster = tuple[tuple[str, str], ...]


class _DraftError(ValueError):
    """An error safe to send to the form without endpoint or invitation data."""


def _token(value) -> bool:
    return isinstance(value, str) and value != "0" * 32 and TOKEN.fullmatch(value) is not None


def _uuid(value) -> bool:
    try:
        return isinstance(value, str) and len(value) == 36 and str(UUID(value)) == value
    except ValueError:
        return False


@dataclass(frozen=True)
class _Request:
    operation_id: str
    action: str
    payload: bytes = field(repr=False)
    name: str | None = None
    appearance: str | None = None
    profile: str | None = None

    @property
    def fingerprint(self) -> tuple[str, str, str | None, str | None, str | None]:
        return self.action, sha256(self.payload).hexdigest(), self.name, self.appearance, self.profile


def _parse(operation_id: str, fields: bytes) -> _Request:
    header, newline, body = fields.partition(b"\n")
    action, separator, tail = header.partition(b"\t")
    if not newline or not separator:
        raise _DraftError("invalid_request")
    if action == b"import" and _COUNT.fullmatch(tail) and int(tail) == len(body) <= INVITE_LIMIT:
        try:
            invite = json.loads(body.decode("utf-8"))
        except (ValueError, RecursionError):
            raise _DraftError("invalid_invite") from None
        if type(invite) is not dict:
            raise _DraftError("invalid_invite")
        return _Request(operation_id, "import", body)
    if action == b"direct" and not body:
        _endpoint(tail)
        return _Request(operation_id, "direct", tail)
    if action == b"create":
        identifier, separator, raw_name = tail.partition(b"\t")
        try:
            text = raw_name.decode("utf-8")
            import_id = identifier.decode("ascii")
            appearance, newline, profile = body.decode("ascii").partition("\n")
        except UnicodeError:
            raise _DraftError("invalid_request") from None
        name = text.strip()
        if (separator and _token(import_id) and len(raw_name) <= 256 and 1 <= len(name) <= 64 and text.isprintable()
                and (not appearance or character_appearance(appearance))
                and (not newline or appearance and valid_profile(profile))):
            return _Request(operation_id, "create", identifier, name, appearance or None, profile or None)
    raise _DraftError("invalid_request")


def _endpoint(payload: bytes) -> tuple[str, int, str, str | None]:
    try:
        address, port, password, *verification = payload.decode("utf-8").split("\t")
        if len(verification) > 1:
            raise ValueError
    except ValueError:
        raise _DraftError("invalid_endpoint") from None
    return _endpoint_values(address, port, password, verification[0] if verification else None)


def _endpoint_values(address: str, port: str, password: str, fingerprint: str | None):
    try:
        if fingerprint is not None and not re.fullmatch(r"[0-9a-f]{64}", fingerprint):
            raise ValueError
        if len(address) > 45 or "%" in address or not re.fullmatch(r"[1-9][0-9]{0,4}", port):
            raise ValueError
        if int(port) > 65535:
            raise ValueError
        direct_ip._password_bytes(password)
        return str(ip_address(address)), int(port), password, fingerprint
    except (TypeError, ValueError):
        raise _DraftError("invalid_endpoint") from None


def _character(value) -> tuple[str, str]:
    if type(value) is not dict or value.keys() != {"character_id", "name"} or not _uuid(value["character_id"]):
        raise _DraftError("catalog_invalid")
    name = value["name"]
    if not isinstance(name, str) or not 1 <= len(name) <= 64 or not name.isprintable() or name.strip() != name:
        raise _DraftError("catalog_invalid")
    return value["character_id"], name


def _roster(value) -> Roster:
    if type(value) is not list or len(value) > MAX_CHARACTERS:
        raise _DraftError("catalog_invalid")
    rows = tuple(_character(item) for item in value)
    if len({identity for identity, _ in rows}) != len(rows):
        raise _DraftError("catalog_invalid")
    return rows


def rebind_steam_connection(connection: direct_ip.Connection, route: SteamRoute) -> direct_ip.Connection:
    endpoint = connection.session()
    if (endpoint["host"] != "127.0.0.1" or route.host != endpoint["host"] or not 0 < route.port <= 65535
            or sha256(endpoint["certificate"].encode("utf-8")).hexdigest() != route.fingerprint):
        raise _DraftError("direct_identity_verification_failed")
    return direct_ip.Connection(dict(endpoint, port=route.port))


def _remove(path: Path):
    try:
        path.unlink(missing_ok=True)
    except OSError:
        return False
    return True


@dataclass
class _Import:
    identity: str
    path: Path = field(repr=False)
    digest: str = field(repr=False)
    characters: Roster = ()

    def verify(self):
        try:
            _assert_no_reparse(self.path.parent.lstat())
            _exact_existing(self.path.parent)
            unchanged = sha256(_read_file(self.path, INVITE_LIMIT)).hexdigest() == self.digest
        except (OSError, ValueError):
            unchanged = False
        if not unchanged:
            raise _DraftError("invite_changed")


@dataclass
class _Direct:
    identity: str
    connection: direct_ip.Connection | None = field(default=None, repr=False)
    characters: Roster = ()
    path = None

    def verify(self):
        if self.connection is None:
            raise _DraftError("unknown_import")


@dataclass
class _Operation:
    fingerprint: tuple[str, str, str | None, str | None, str | None]
    result: bytes | None = None
    import_id: str | None = None


@dataclass
class _Pending:
    task: asyncio.Task
    operation_id: str
    draft: _Import | _Direct
    created_file: bool


@dataclass(frozen=True)
class NativeJoinCatalog:
    import_id: str
    characters: Roster
    creator: str | None
    creator_image: str = field(repr=False)
    avatar_loading: bool = False
    participant_id: str | None = field(default=None, repr=False)

    def saved_creation(self, attempt: str, name: str) -> tuple[str, str] | None:
        if self.participant_id is not None:
            return _saved_creation(self.characters, self.participant_id, attempt, name)


def _saved_creation(roster: Roster, participant_id: str, attempt: str, name: str) -> tuple[str, str] | None:
    row = linked_character_id(participant_id, attempt), name.strip()
    return row if row in roster else None


class TitleJoinSettings:
    """Poll the one-slot form mailbox without waiting for the catalog network calls.

    Keep this object alive until the supervisor and selected role finish. Resolve a
    claim before disarming its offer. Disarming retains the resolved invite for
    launch. A new offer after owned launch cleanup can discard older invitations.
    """

    def __init__(self, work: Path, bridge: Path, *, catalog: Catalog | None = None, timeout: float = 25,
                 direct_profile: Path | None = None, qualify_connection: Callable[[dict], None] | None = None,
                 saved: Path | None = None, endpoint_fingerprint: Callable[[str, int], str | None] | None = None,
                 profile_avatars=None, native_title: bool = False):
        self._work, self._bridge = _exact_existing(work), _exact_existing(bridge)
        if bridge == work or not bridge.is_relative_to(work):
            raise ValueError("The title Join mailbox must be inside the private co-op workspace")
        for path in (bridge, *(parent for parent in bridge.parents if parent.is_relative_to(work))):
            _assert_no_reparse(path.lstat())
        if not math.isfinite(timeout) or not 0 < timeout <= 60:
            raise ValueError("Expected a bounded title Join request timeout")
        if catalog is None:
            from .service import character_catalog
            catalog = character_catalog
        if not callable(catalog):
            raise ValueError("Expected a title Join catalog service")
        self._catalog, self._timeout = catalog, timeout
        self._direct_profile, self._qualify_connection = direct_profile, qualify_connection
        self._endpoint_fingerprint = endpoint_fingerprint
        self._profile_avatars = profile_avatars
        self._avatar_work: tuple[tuple[str, str], asyncio.Task[str]] | None = None
        self.request_path, self.response_path = bridge / REQUEST_FILE, bridge / RESPONSE_FILE
        self._storage = bridge / "title-join-imports"
        self._generation = self._resolved = None
        self._imports, self._operations = {}, {}
        self._paths, self._retired = set(), set()
        self._pending = self._outbox = None
        self._closed = False
        self._native_title = native_title
        self._native_pending = False
        self._creator_directory = None
        self._creator_file = bridge / "title-join-creator-scope.txt"
        if saved is not None and direct_profile is not None and not native_title:
            from . import native_host_save, runtime

            identifier = secrets.token_hex(16)
            scope = native_host_save.SaveScope(saved.parent, identifier)
            directory = native_host_save.directory(scope)
            directory.mkdir(parents=True)
            self._creator_directory = directory
            runtime.write_text(self._creator_file, identifier + "\n", newline="\n")

    def resume_creator(self, generation):
        """Keep the selected authenticated catalog over the stock editor's map travel."""
        if (self._creator_directory is None or self._generation is None or generation == self._generation
                or self._pending is not None):
            return
        self._generation = generation
        self._operations.clear()
        self._outbox = None
        _remove(self.response_path)

    def begin_native(self, generation: str) -> None:
        if (self._closed or not self._native_title or self._direct_profile is None
                or not _token(generation)):
            raise _DraftError("title_join_stale_generation")
        if generation != self._generation:
            self._cancel_avatar()
            self._generation = generation
            self._resolved = None
            self._imports.clear()

    def disarm_native(self) -> None:
        """End a native title offer after its selected connection has been resolved."""
        if self._native_title:
            self._cancel_avatar()
            self._generation = None
            self._resolved = None
            self._imports.clear()

    def _native_draft(self, generation, import_id) -> _Direct:
        if self._closed or not self._native_title or generation != self._generation or not _token(generation):
            raise _DraftError("title_join_stale_generation")
        if self._native_pending:
            raise _DraftError("request_pending")
        draft = self._imports.get(import_id) if _token(import_id) else None
        if not isinstance(draft, _Direct):
            raise _DraftError("unknown_import")
        draft.verify()
        return draft

    def rebind_native(self, previous_generation: str, generation: str, import_id: str) -> None:
        """Requalify only the draft that entered the stock creator."""
        if not _token(generation):
            raise _DraftError("title_join_stale_generation")
        draft = self._native_draft(previous_generation, import_id)
        self._generation = generation
        self._imports = {import_id: draft}

    def replace_native_route(self, generation: str, import_id: str, old: SteamRoute, new: SteamRoute) -> None:
        draft = self._native_draft(generation, import_id)
        endpoint = draft.connection.session()
        if ((new.lobby, new.peer_id, new.fingerprint) != (old.lobby, old.peer_id, old.fingerprint)
                or (endpoint["host"], endpoint["port"]) != (old.host, old.port)):
            raise _DraftError("direct_identity_verification_failed")
        # The Steam worker has rejoined the same lobby and verified its owner and
        # certificate. Only the address of the private loopback relay can change.
        draft.connection = rebind_steam_connection(draft.connection, new)

    async def connect_native(self, generation: str, address: str, port: str, password: str = "",
                             fingerprint: str | None = None) -> NativeJoinCatalog:
        """Discover, authenticate and register an exact roster without a form mailbox."""
        if self._closed or not self._native_title or generation != self._generation or not _token(generation):
            raise _DraftError("title_join_stale_generation")
        if self._native_pending:
            raise _DraftError("request_pending")
        endpoint = _endpoint_values(address, port, password, fingerprint)
        draft = _Direct(secrets.token_hex(16))
        self._native_pending = True
        self._cancel_avatar()
        self._imports.clear()
        try:
            roster, creator, account = await self._connect_endpoint(draft, endpoint)
        except (direct_ip.HostTrustRequired, _DraftError):
            raise
        except (OSError, RuntimeError, ValueError):
            raise _DraftError("catalog_unavailable") from None
        finally:
            self._native_pending = False
        if self._closed or generation != self._generation:
            raise _DraftError("title_join_stale_generation")
        draft.characters = roster
        self._imports[draft.identity] = draft
        return self._native_catalogue(draft, creator, account)

    async def create_native(self, generation: str, import_id: str, attempt: str,
                            character: GuestCharacter) -> NativeJoinCatalog:
        """Register one stock capture using the editor attempt as the idempotency key."""
        draft = self._native_draft(generation, import_id)
        if not _token(attempt) or not isinstance(character, GuestCharacter):
            raise _DraftError("invalid_capture")
        name, appearance, profile = character.name, character.appearance, character.profile
        if (not isinstance(name, str) or not name.isprintable() or not 1 <= len(name.strip()) <= 64
                or len(name.encode("utf-8")) > 256 or not character_appearance(appearance)
                or not valid_profile(profile)):
            raise _DraftError("invalid_capture")
        if (len(draft.characters) >= MAX_CHARACTERS and not _saved_creation(
                draft.characters, draft.connection.session()["guest_id"], attempt, name)):
            raise _DraftError("create_refused")
        self._native_pending = True
        deadline = asyncio.get_running_loop().time() + self._timeout
        name = name.strip()
        try:
            for replay in (False, True):
                try:
                    roster, creator, account = await self._fetch(draft, name, attempt, appearance, profile,
                                                                deadline=deadline)
                except link.LinkError:
                    if replay:
                        raise
                    if self._closed or generation != self._generation or self._imports.get(import_id) is not draft:
                        raise _DraftError("title_join_stale_generation") from None
                    # The host may already have saved the character. Reuse the same creation operation.
                else:
                    break
        except _DraftError:
            raise
        except (OSError, RuntimeError, ValueError):
            raise _DraftError("catalog_unavailable") from None
        finally:
            self._native_pending = False
        if self._closed or generation != self._generation or self._imports.get(import_id) is not draft:
            raise _DraftError("title_join_stale_generation")
        draft.characters = roster
        return self._native_catalogue(draft, creator, account)

    async def _read_avatar(self, account: str) -> str:
        try:
            async with asyncio.timeout(_AVATAR_LOOKUP_TIMEOUT):
                images = await self._profile_avatars({account})
                if isinstance(images, dict) and isinstance(image := images.get(account), str):
                    return image
        except (OSError, RuntimeError, ValueError):
            pass
        return "-"

    def _cancel_avatar(self) -> None:
        work, self._avatar_work = self._avatar_work, None
        if work is not None:
            _, task = work
            task.cancel()
            self._retired.add(task)
            task.add_done_callback(self._forget_task)

    def _native_catalogue(self, draft, creator, account):
        key = (draft.identity, account) if account and draft.characters and self._profile_avatars is not None else None
        if self._avatar_work is not None and self._avatar_work[0] != key:
            self._cancel_avatar()
        if key is not None and self._avatar_work is None:
            self._avatar_work = key, asyncio.create_task(self._read_avatar(account))
        return NativeJoinCatalog(draft.identity, draft.characters, creator,
                                 self.native_creator_image(self._generation, draft.identity),
                                 self._avatar_work is not None and not self._avatar_work[1].done(),
                                 draft.connection.session()["guest_id"])

    def native_creator_image(self, generation: str, import_id: str) -> str:
        work = self._avatar_work
        if (generation == self._generation and import_id in self._imports and work is not None
                and work[0][0] == import_id and work[1].done() and not work[1].cancelled()):
            return work[1].result()
        return "-"

    async def _legacy_catalogue(self, pending):
        characters, creator, account = await pending
        image = await self._read_avatar(account) if account and characters and self._profile_avatars is not None else "-"
        return characters, creator, image

    def _forget_task(self, task):
        self._retired.discard(task)
        if not task.cancelled():
            task.exception()

    def _delete(self, path):
        if _remove(path):
            self._paths.discard(path)

    def _switch(self, generation):
        if self._pending is not None:
            pending, self._pending = self._pending, None
            pending.task.cancel()
            self._retired.add(pending.task)
            pending.task.add_done_callback(self._forget_task)
        keep = self._resolved.path if generation is None and self._resolved is not None else None
        for path in tuple(self._paths):
            if path != keep:
                self._delete(path)
        if generation is not None:
            self._resolved = None
        self._generation = generation
        self._operations.clear()
        self._imports.clear()
        self._outbox = None
        _remove(self.response_path)

    def _write_response(self):
        temporary = None
        try:
            with NamedTemporaryFile(dir=self._bridge, prefix=".title-join-", delete=False) as stream:
                temporary = Path(stream.name)
                stream.write(self._outbox)
            temporary.replace(self.response_path)
        except OSError:
            return False
        finally:
            if temporary is not None:
                _remove(temporary)
        self._outbox = None
        return True

    def _error(self, operation_id, code):
        self._outbox = f"1\t{self._generation}\t{operation_id}\terror\t{code}\t0\n".encode("ascii")

    async def _fetch(self, draft, name, operation_id, appearance=None, profile=None, *, deadline=None):
        async def request(name, operation_id, refusal, **creation):
            draft.verify()
            try:
                if isinstance(draft, _Direct):
                    from .service import _character_catalog
                    reply = await _character_catalog(draft.connection.session(), name, operation_id, **creation)
                else:
                    reply = await self._catalog(self._work, draft.path, name, operation_id, **creation)
            except ValueError:
                raise _DraftError("invalid_invite") from None
            draft.verify()
            if isinstance(draft, _Direct) and name is not None and reply == {"error": "timed_out"}:
                raise link.ActionTimeout("Character creation reply timed out")
            if type(reply) is not dict or type(reply.get("ok")) is not bool:
                raise _DraftError("catalog_invalid")
            if not reply["ok"]:
                if reply.get("reason") == "guest_already_connected":
                    raise _DraftError("guest_already_connected")
                if isinstance(draft, _Direct):
                    if reply.get("reason") in ("host_unavailable", "catalog_capacity", CHECKPOINT_PENDING):
                        raise _DraftError("catalog_unavailable")
                    if name is not None and reply.get("error") in ("host_stopping", "native_checkpoint_unsafe"):
                        # The game worker can refuse before Steam signals the lobby closure.
                        raise _DraftError("catalog_unavailable")
                raise _DraftError(refusal)
            return reply

        if deadline is None:
            deadline = asyncio.get_running_loop().time() + self._timeout
        async with asyncio.timeout_at(deadline):
            created = None
            if name is not None:
                creation = {"appearance": appearance} if appearance is not None else {}
                if profile is not None:
                    creation["profile"] = profile
                reply = await request(name, operation_id, "create_refused", **creation)
                created = _character(reply.get("character"))
                if created[1] != name:
                    raise _DraftError("catalog_invalid")
            else:
                reply = await request(None, None, "invite_refused")
            characters = _roster(reply.get("characters"))
            if created is not None and created not in characters:
                raise _DraftError("catalog_invalid")

        creator, creator_account = None, None
        owner = reply.get("creator")
        if isinstance(owner, dict) and owner.keys() == {"name", "steam_account"}:
            display_name, account = owner["name"], owner["steam_account"]
            if (isinstance(display_name, str) and 1 <= len(display_name) <= 64 and display_name.isprintable()
                    and display_name == display_name.strip() and valid_steam_account(account)):
                creator, creator_account = display_name, account
        return characters, creator, creator_account

    async def _connect(self, draft: _Direct, payload: bytes):
        return await self._legacy_catalogue(self._connect_endpoint(draft, _endpoint(payload)))

    async def _connect_endpoint(self, draft, endpoint):
        from .service import PROTOCOL, staged_build, validate_invite

        address, port, password, fingerprint = endpoint
        steam_fingerprint = self._endpoint_fingerprint(address, port) if self._endpoint_fingerprint else None
        if steam_fingerprint is not None:
            if fingerprint is not None and fingerprint != steam_fingerprint:
                raise _DraftError("direct_identity_verification_failed")
            fingerprint = steam_fingerprint
        build = staged_build(self._work)
        deadline = asyncio.get_running_loop().time() + self._timeout
        async with asyncio.timeout_at(deadline):
            try:
                draft.connection = await direct_ip.connect(self._direct_profile, address, port, password, build, PROTOCOL,
                                                           verified_fingerprint=fingerprint, require_trust=True)
            except direct_ip.HostTrustRequired:
                raise
            except direct_ip.Refused as error:
                raise _DraftError(error.reason) from None
            except link.LinkError:
                raise _DraftError("direct_host_unreachable") from None
            try:
                invite = validate_invite(draft.connection.session(), build, catalog=True)
                if self._qualify_connection is not None:
                    self._qualify_connection(invite)
            except ValueError:
                raise _DraftError("incompatible_game_or_protocol") from None
        return await self._fetch(draft, None, None, deadline=deadline)

    def _queue(self, request):
        operation_id, fingerprint = request.operation_id, request.fingerprint
        if (request.action == "direct" and self._direct_profile is None
                or request.action == "import" and self._direct_profile is not None):
            return self._error(operation_id, "invalid_request")
        operation = self._operations.get(operation_id)
        if operation is not None and operation.fingerprint != fingerprint:
            return self._error(operation_id, "operation_conflict")
        if operation is not None and operation.result is not None:
            try:
                self._imports[operation.import_id].verify()
            except _DraftError as error:
                return self._error(operation_id, str(error))
            self._outbox = operation.result
            return
        if self._pending is not None or self._retired:
            if self._pending is None or operation_id != self._pending.operation_id:
                self._error(operation_id, "request_pending")
            return
        if operation is None:
            if len(self._operations) >= MAX_OPERATIONS:
                return self._error(operation_id, "operation_limit")
            self._operations[operation_id] = _Operation(fingerprint)

        created_file = False
        if request.action == "direct":
            if len(self._imports) >= MAX_IMPORTS:
                return self._error(operation_id, "import_limit")
            draft = _Direct(secrets.token_hex(16))
            task = asyncio.create_task(self._connect(draft, request.payload))
            self._pending = _Pending(task, operation_id, draft, False)
            return
        if request.action == "import":
            digest = fingerprint[1]
            draft = next((item for item in self._imports.values() if item.digest == digest), None)
            if draft is None:
                if len(self._paths) >= MAX_IMPORTS:
                    return self._error(operation_id, "import_limit")
                try:
                    self._storage.mkdir(exist_ok=True)
                    _assert_no_reparse(self._storage.lstat())
                    _exact_existing(self._storage)
                    identity = secrets.token_hex(16)
                    if not _token(identity):
                        raise ValueError("invalid generated token")
                    path = self._storage / (identity + ".invite.json")
                    with path.open("xb") as invite:
                        created_file = True
                        self._paths.add(path)
                        invite.write(request.payload)
                except (OSError, ValueError):
                    if created_file:
                        self._delete(path)
                    return self._error(operation_id, "catalog_unavailable")
                draft = _Import(identity, path, digest)
        else:
            draft = self._imports.get(request.payload.decode("ascii"))
            if draft is None:
                return self._error(operation_id, "unknown_import")
            if len(draft.characters) >= MAX_CHARACTERS:
                return self._error(operation_id, "create_refused")
        task = asyncio.create_task(self._legacy_catalogue(
            self._fetch(draft, request.name, operation_id, request.appearance, request.profile)))
        self._pending = _Pending(task, operation_id, draft, created_file)

    def _complete(self):
        if self._pending is None or not self._pending.task.done():
            return
        pending, self._pending = self._pending, None
        identity, operation_id = pending.draft.identity, pending.operation_id
        try:
            roster, creator, image = pending.task.result()
            version = 2 if creator else 1
            header = f"{version}\t{self._generation}\t{operation_id}\tok\t{identity}\t{len(roster)}\n"
            if creator:
                header += f"{creator}\t{image}\n"
            payload = (header + "".join(f"{character}\t{name}\n" for character, name in roster)).encode("utf-8")
            if len(payload) > _RESPONSE_LIMIT:
                raise _DraftError("catalog_invalid")
        except direct_ip.HostTrustRequired as request:
            reason = "changed" if request.changed else "new"
            self._outbox = (
                f"1\t{self._generation}\t{operation_id}\ttrust\t{reason}\t1\n{request.fingerprint}\n"
            ).encode("ascii")
            return
        except (asyncio.CancelledError, OSError, RuntimeError, ValueError) as error:
            self._error(operation_id, str(error) if isinstance(error, _DraftError) else "catalog_unavailable")
            if pending.created_file:
                self._delete(pending.draft.path)
            return
        pending.draft.characters = roster
        self._imports[identity] = pending.draft
        self._operations[operation_id].result = self._outbox = payload
        self._operations[operation_id].import_id = identity

    def poll(self, generation: str | None) -> None:
        """Consume a request or publish its result. Pass None when the offer is disarmed."""
        if self._closed or self._native_title:
            return
        if generation is not None and not _token(generation):
            raise ValueError("Invalid title Join offer generation")
        if generation != self._generation:
            self._switch(generation)
        if generation is None:
            _remove(self.request_path)
            return
        self._complete()
        if self._outbox is not None:
            self._write_response()
            return
        try:
            raw = _read_file(self.request_path, _REQUEST_LIMIT)
        except (FileNotFoundError, PermissionError):
            return
        except (OSError, ValueError):
            _remove(self.request_path)
            return
        envelope = _ENVELOPE.match(raw)
        if envelope is None:
            _remove(self.request_path)
            return
        offered, operation_id = (part.decode("ascii") for part in envelope.groups())
        if offered != generation or not _token(operation_id):
            _remove(self.request_path)
            return
        # A retry can reuse its operation ID. The form waits for the request to
        # disappear, so remove a previous response before dropping that fence.
        if not _remove(self.response_path) or not _remove(self.request_path):
            return
        try:
            request = _parse(operation_id, raw[envelope.end():])
        except _DraftError as error:
            self._error(operation_id, str(error))
        else:
            self._queue(request)
        if self._outbox is not None:
            self._write_response()

    def resolve(self, generation: str, import_id: str, character_uuid: str) -> Path | direct_ip.Connection:
        """Resolve an authenticated exact character to its invitation or connection."""
        if self._closed or generation != self._generation or not _token(generation):
            raise ValueError("title_join_stale_generation")
        draft = self._imports.get(import_id) if _token(import_id) else None
        if draft is None or not _uuid(character_uuid) or not any(row[0] == character_uuid for row in draft.characters):
            raise ValueError("title_join_unverified_character")
        if self._pending is not None or self._native_pending:
            raise ValueError("title_join_request_pending")
        try:
            draft.verify()
        except _DraftError:
            raise ValueError("title_join_invite_changed") from None
        self._resolved = draft
        return draft.connection if isinstance(draft, _Direct) else draft.path

    async def close(self) -> None:
        """Disarm the mailbox and discard private invitation files after the role ends."""
        self._closed = True
        if self._native_title:
            self.disarm_native()
            if self._retired:
                await asyncio.gather(*self._retired, return_exceptions=True)
            return
        self._resolved = None
        self._switch(None)
        try:
            if self._retired:
                await asyncio.gather(*self._retired, return_exceptions=True)
        finally:
            _remove(self.request_path)
            _remove(self._creator_file)
            if self._creator_directory is not None:
                try:
                    self._creator_directory.rmdir()
                except OSError:
                    pass

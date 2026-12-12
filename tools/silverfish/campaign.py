"""Host-owned co-op campaign saves and in-memory character leases."""

from __future__ import annotations

import asyncio
import copy
import errno
import hashlib
import json
import math
import os
import re
import secrets
import stat
import tempfile
import threading
import time
import uuid
from contextlib import suppress
from dataclasses import dataclass
from pathlib import Path

from .guest_request_scope import mark_effect


SCHEMA_VERSION = 2
DEFAULT_RECONNECT_GRACE = 90.0
CHECKPOINT_MAX_BYTES = 8 * 1024**2
_CREDENTIAL_RE = re.compile(r"[A-Za-z0-9_-]{43}")
_DIGEST_RE = re.compile(r"[a-f0-9]{64}")
_WINDOWS_REPLACE_RETRY_DELAYS = (0.025, 0.05, 0.1, 0.2)
_WINDOWS_FILE_ACCESS_ERRORS = frozenset({5, 32, 33})  # Access denied, sharing violation, lock violation.


DELETED = "coop_deleted"


def linked_character_id(guest_id: str, operation_id: str) -> str:
    return str(uuid.uuid5(uuid.UUID(guest_id), operation_id))


class CampaignError(RuntimeError):
    """The requested campaign operation could not complete."""


class StoreBusyError(CampaignError):
    """Another host process already owns this campaign directory."""


class CampaignReadBusyError(CampaignError):
    """Windows denied a read of a campaign file."""


def raise_if_checkpoint_busy(error: OSError) -> None:
    code = getattr(error, "winerror", None)
    # Python file opens can expose an exclusive Windows handle as EACCES
    # without the original sharing or lock violation code.
    if code in _WINDOWS_FILE_ACCESS_ERRORS or (os.name == "nt" and code is None and error.errno == errno.EACCES):
        raise CampaignReadBusyError("A co-op checkpoint file is currently unreadable") from error


class CampaignFormatError(CampaignError):
    """A campaign save or candidate value is invalid."""


class CampaignRevisionChanged(CampaignError):
    """The selected campaign identity or revision changed."""


class CampaignVersionError(CampaignError):
    """The saved campaign uses a different schema version."""


class AuthenticationError(CampaignError):
    """The campaign rejected the supplied guest credential."""


class CharacterError(CampaignError):
    """The selected character is unavailable to this guest."""


class LeaseError(CampaignError):
    """The character is already in use or its lease has expired."""


@dataclass
class _Lease:
    lease_id: str
    guest_id: str
    character_id: str
    grace_seconds: float
    deadline: float | None = None


def _is_uuid(value: object) -> bool:
    if type(value) is not str:
        return False
    try:
        return str(uuid.UUID(value)) == value
    except ValueError:
        return False


def _name(value: object) -> str:
    if type(value) is not str:
        raise CampaignFormatError("A display name must be text.")
    value = value.strip()
    if not 1 <= len(value) <= 64 or not value.isprintable():
        raise CampaignFormatError("A display name must contain 1 to 64 printable characters.")
    return value


def valid_steam_account(value: object) -> bool:
    return isinstance(value, str) and re.fullmatch(r"[1-9][0-9]{0,19}", value) is not None and int(value) < 2**64


def _validate_json_value(value):
    value_type = type(value)
    if value_type is dict:
        for key, child in value.items():
            if type(key) is not str:
                raise CampaignFormatError("JSON state keys must be strings.")
            _validate_json_value(child)
    elif value_type is list:
        for child in value:
            _validate_json_value(child)
    elif value_type is float:
        if not math.isfinite(value):
            raise CampaignFormatError("JSON state does not support non-finite numbers.")
    elif value_type not in (str, int, bool, type(None)):
        raise CampaignFormatError("JSON state contains a value of an unsupported type.")


def _validate_state(value):
    if type(value) is not dict:
        raise CampaignFormatError("Campaign and character state must be JSON objects.")
    try:
        _validate_json_value(value)
    except RecursionError as exc:
        raise CampaignFormatError("JSON state is cyclic or nested too deeply.") from exc


def _unique_object(pairs):
    result = {}
    for name, value in pairs:
        if name in result:
            raise CampaignFormatError("The saved JSON contains a duplicate object member.")
        result[name] = value
    return result


def _valid_grace(seconds) -> float:
    if type(seconds) in (int, float):
        try:
            seconds = float(seconds)
        except OverflowError:
            seconds = math.inf
        if math.isfinite(seconds) and seconds >= 0:
            return seconds
    raise CampaignFormatError("Reconnect grace must be a finite, nonnegative number of seconds.")


class CampaignStore:
    """Store one host campaign in a dedicated directory.

    Hold this object for the lifetime of the host process. The directory lock
    prevents a second host from writing the same campaign. Use a context
    manager or call close() to release the lock. Guest IDs, character IDs, and
    state survive a host restart. Connection leases live only in memory.

    Optional content validators check restored saves and new world or character
    state before it is published. Identity-only writes reuse the accepted saves.
    A supplied byte limit applies to both reading and publishing checkpoints.
    """

    def __init__(self, directory, *, clock=time.monotonic, verify_world=None, verify_checkpoint=None,
                 require_existing=False, verify_initial_checkpoint=None, max_read_bytes=None):
        self.directory = Path(directory).resolve()
        self.directory.mkdir(parents=True, exist_ok=True)
        self.path = self.directory / "campaign.json"
        self.previous_path = self.directory / "campaign.previous.json"
        self._clock = clock
        self._verify_world = verify_world
        self._verify_checkpoint = verify_checkpoint
        self._max_checkpoint_bytes = max_read_bytes
        self._mutex = threading.RLock()
        self._writer = threading.Lock()
        self._async_writer = asyncio.Lock()
        self._pending_checkpoints = 0
        self._checkpoint_idle = asyncio.Event()
        self._checkpoint_idle.set()
        self._lease_by_id: dict[str, _Lease] = {}
        self._lease_by_guest: dict[str, _Lease] = {}
        self._lock_file = self._lock_directory(self.directory)
        self.recovered = False
        try:
            self._data, self._encoded = self._load_or_create(require_existing, verify_initial_checkpoint)
        except BaseException:
            self.close()
            raise

    def __enter__(self):
        self._require_open()
        return self

    def __exit__(self, *_):
        self.close()

    def close(self):
        with self._writer, self._mutex:
            if self._lock_file is not None:
                self._lock_file.close()
                self._lock_file = None

    def _require_open(self):
        if self._lock_file is None:
            raise CampaignError("The campaign store is closed.")

    @staticmethod
    def _lock_directory(directory):
        handle = (directory / ".campaign.lock").open("a+b")
        try:
            if os.name == "nt":
                import msvcrt

                handle.seek(0)
                msvcrt.locking(handle.fileno(), msvcrt.LK_NBLCK, 1)
            else:
                import fcntl

                fcntl.flock(handle.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError as exc:
            handle.close()
            if exc.errno in (errno.EACCES, errno.EAGAIN, errno.EDEADLK):
                raise StoreBusyError("This campaign is already open by another host.") from exc
            raise
        return handle

    def _load_or_create(self, require_existing, verify_initial_checkpoint):
        def read_initial(path):
            body = self._read_bytes(path, max_read_bytes=self._max_checkpoint_bytes)
            data = self.decode(body)
            if verify_initial_checkpoint is not None:
                verify_initial_checkpoint(data)
            self._verify_content(data)
            return data, body

        found, self.recovered = self._select_existing(self.path, self.previous_path, read_initial)
        if found is not None:
            data, body = found
            if not self.recovered:
                return found
        else:
            if require_existing:
                raise CampaignFormatError("The selected campaign checkpoint is missing.")
            data = {
                "schema_version": SCHEMA_VERSION,
                "campaign_id": str(uuid.uuid4()),
                "revision": 0,
                "world": {},
                "guests": {},
                "characters": {},
            }
            body = self._encode(data, max_bytes=self._max_checkpoint_bytes)
        self._write(self.path, body)
        return data, body

    @staticmethod
    def _select_existing(path, previous_path, read_verified):
        invalid_primary = None
        try:
            return read_verified(path), False
        except FileNotFoundError:
            pass
        except CampaignFormatError as exc:
            invalid_primary = exc

        try:
            return read_verified(previous_path), True
        except FileNotFoundError:
            if invalid_primary is not None:
                raise invalid_primary
            return None, False

    @classmethod
    def read_existing(cls, directory, *, verify_world=None, verify_checkpoint=None, max_read_bytes=None):
        """Inspect the currently admissible checkpoint without creating or promoting a save."""
        directory = Path(directory)

        def read_verified(path):
            data = cls._read(path, max_read_bytes=max_read_bytes)
            if verify_world is not None:
                verify_world(data["world"])
            if verify_checkpoint is not None:
                verify_checkpoint(data)
            return data

        data, _ = cls._select_existing(directory / "campaign.json", directory / "campaign.previous.json", read_verified)
        return data

    def _verify_content(self, data):
        if self._verify_world is not None:
            self._verify_world(data["world"])
        if self._verify_checkpoint is not None:
            self._verify_checkpoint(data)

    @staticmethod
    def _read(path, *, max_read_bytes=None):
        return CampaignStore.decode(CampaignStore._read_bytes(path, max_read_bytes=max_read_bytes))

    @staticmethod
    def _read_bytes(path, *, max_read_bytes):
        try:
            if max_read_bytes is None:
                return path.read_bytes()
            info = path.lstat()
            if (not stat.S_ISREG(info.st_mode)
                    or getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT
                    or path.resolve(strict=True) != path.absolute()):
                raise CampaignFormatError("The campaign checkpoint does not qualify for the title picker.")
            if info.st_size > max_read_bytes:
                raise CampaignFormatError("The campaign checkpoint exceeds the title picker size limit.")
            with path.open("rb") as stream:
                body = stream.read(max_read_bytes + 1)
            if len(body) > max_read_bytes:
                raise CampaignFormatError("The campaign checkpoint exceeds the title picker size limit.")
            return body
        except OSError as error:
            raise_if_checkpoint_busy(error)
            raise

    @staticmethod
    def decode(body):
        try:
            if isinstance(body, bytes):
                body = body.decode("utf-8")
            data = json.loads(body, object_pairs_hook=_unique_object)
            CampaignStore._validate(data)
        except (ValueError, RecursionError) as exc:
            raise CampaignFormatError("Invalid campaign JSON.") from exc
        return data

    @classmethod
    def restore_backup(cls, directory, checkpoint, install_generations, remove_deleted_generations,
                       *, max_read_bytes):
        """Publish a newer backup after its native files are committed.

        Read both local revisions without requiring their native files. A
        damaged native file must not make an older backup eligible to restore.
        """
        cls._validate(checkpoint)
        body = cls._encode(checkpoint, max_bytes=max_read_bytes)
        primary, previous = (directory / name for name in ("campaign.json", "campaign.previous.json"))
        with cls._lock_directory(directory):
            local = []
            for path in (primary, previous):
                try:
                    local_body = cls._read_bytes(path, max_read_bytes=max_read_bytes)
                    local.append((cls.decode(local_body), local_body))
                except FileNotFoundError:
                    continue
            if any(value["campaign_id"] != checkpoint["campaign_id"] or value["revision"] >= checkpoint["revision"]
                   for value, _ in local):
                return False
            deleted = {key for key, row in checkpoint["characters"].items() if row["state"].get(DELETED) is True}
            removed = [row for value, _ in local for key, row in value["characters"].items()
                       if key in deleted and row["state"].get(DELETED) is not True]
            install_generations()
            if removed:
                cls._write(previous, body)
            elif local:
                _, previous_body = max(local, key=lambda revision: revision[0]["revision"])
                cls._write(previous, previous_body)
            cls._write(primary, body)
            if removed:
                remove_deleted_generations(removed)
            return True

    @staticmethod
    def _validate(data):
        if type(data) is not dict or type(data.get("schema_version")) is not int:
            raise CampaignFormatError("The campaign schema version is missing or invalid.")
        if data["schema_version"] != SCHEMA_VERSION:
            raise CampaignVersionError(f"Unsupported co-op campaign schema {data['schema_version']}. Start a new co-op campaign.")
        if set(data) != {"schema_version", "campaign_id", "revision", "world", "guests", "characters"}:
            raise CampaignFormatError("The campaign save fields do not match the schema.")
        if not _is_uuid(data["campaign_id"]) or type(data["revision"]) is not int or data["revision"] < 0:
            raise CampaignFormatError("The campaign ID or revision is invalid.")
        _validate_state(data["world"])
        guests = data["guests"]
        characters = data["characters"]
        if type(guests) is not dict or type(characters) is not dict:
            raise CampaignFormatError("Campaign guests and characters must be maps.")
        for guest_id, guest in guests.items():
            if (not _is_uuid(guest_id) or type(guest) is not dict
                    or set(guest) - {"direct", "steam_account"} != {"name", "credential_sha256"}
                    or ("direct" in guest and guest["direct"] is not True)
                    or ("steam_account" in guest and (guest.get("direct") is not True
                                                      or not valid_steam_account(guest["steam_account"])))):
                raise CampaignFormatError("The campaign contains an invalid guest record.")
            if _name(guest["name"]) != guest["name"]:
                raise CampaignFormatError("A guest display name is not in canonical form.")
            digest = guest["credential_sha256"]
            if type(digest) is not str or not _DIGEST_RE.fullmatch(digest):
                raise CampaignFormatError("A guest credential digest is invalid.")
        for character_id, character in characters.items():
            if (
                not _is_uuid(character_id)
                or type(character) is not dict
                or set(character) != {"guest_id", "name", "state"}
            ):
                raise CampaignFormatError("The campaign contains an invalid character record.")
            if not _is_uuid(character["guest_id"]) or character["guest_id"] not in guests:
                raise CampaignFormatError("A character does not have a valid owner.")
            if _name(character["name"]) != character["name"]:
                raise CampaignFormatError("A character display name is not in canonical form.")
            _validate_state(character["state"])

    @staticmethod
    def _encode(data, *, max_bytes=None):
        try:
            body = (json.dumps(data, indent=2, sort_keys=True, allow_nan=False) + "\n").encode("utf-8")
        except (ValueError, RecursionError) as exc:
            raise CampaignFormatError("Campaign state cannot be serialized as JSON.") from exc
        if max_bytes is not None and len(body) > max_bytes:
            raise CampaignFormatError("The campaign checkpoint exceeds the title picker size limit.")
        return body

    @staticmethod
    def _write(path, body):
        temp_path = None
        try:
            with tempfile.NamedTemporaryFile(
                mode="wb", dir=path.parent, prefix=f".{path.name}.",
                suffix=".tmp", delete=False,
            ) as temp:
                temp_path = Path(temp.name)
                temp.write(body)
                temp.flush()
                os.fsync(temp.fileno())
            # A Windows reader can temporarily block replacement. Keep the
            # flushed sibling file and retry only the atomic publication.
            for delay in (*_WINDOWS_REPLACE_RETRY_DELAYS, None):
                try:
                    os.replace(temp_path, path)
                except OSError as error:
                    if delay is None or getattr(error, "winerror", None) not in _WINDOWS_FILE_ACCESS_ERRORS:
                        raise
                    time.sleep(delay)
                else:
                    mark_effect("campaign_publication")
                    temp_path = None
                    break
        finally:
            if temp_path is not None:
                # A temporary file held by the same scanner may also resist
                # cleanup. Preserve the original write or replacement error.
                with suppress(OSError):
                    temp_path.unlink(missing_ok=True)

    def _commit(self, candidate, *, verify_content=True, discard_previous=False):
        # The caller holds _writer through publication. The prior checkpoint
        # remains available to readers while validation and disk writes run.
        with self._mutex:
            self._require_open()
            candidate["revision"] = self._data["revision"] + 1
        self._validate(candidate)
        body = self._encode(candidate, max_bytes=self._max_checkpoint_bytes)
        if verify_content:
            self._verify_content(candidate)
        self._write(self.previous_path, body if discard_previous else self._encoded)
        self._write(self.path, body)
        with self._mutex:
            self._data = candidate
            self._encoded = body
        return candidate["revision"]

    def require_management_revision(self, campaign_id, revision):
        if (campaign_id, revision) != (self._data["campaign_id"], self._data["revision"]):
            raise CampaignRevisionChanged("This co-op save changed. Reopen it to review the latest version.")

    def remove_character(self, campaign_id, revision, character_id):
        """Discard the character data while preserving its identity in world ledgers."""
        with self._writer, self._mutex:
            self._require_open()
            self.require_management_revision(campaign_id, revision)
            self._expire_leases(self._clock())
            if self._lease_by_id:
                raise StoreBusyError("Close the hosted campaign before managing its saves.")
            candidate = copy.deepcopy(self._data)
            character = candidate["characters"].get(character_id)
            if not character or candidate["world"].get(DELETED) is True:
                raise CharacterError("The saved character is unavailable.")
            wipe = (candidate["world"].get("party") or {}).get("wipe")
            if wipe and character_id in wipe.get("roster", ()):
                raise StoreBusyError("Complete the pending party wipe before deleting this character.")
            character.update(name="Deleted character", state={DELETED: True})
            self._commit(candidate, discard_previous=True)
            return copy.deepcopy(candidate)

    @staticmethod
    def _add_guest(candidate, name):
        guest_id = str(uuid.uuid4())
        credential = secrets.token_urlsafe(32)
        candidate["guests"][guest_id] = {
            "name": name,
            "credential_sha256": hashlib.sha256(credential.encode("ascii")).hexdigest(),
        }
        return {"guest_id": guest_id, "credential": credential}

    @staticmethod
    def _add_character(candidate, guest_id, name, state, character_id=None):
        character_id = character_id or str(uuid.uuid4())
        candidate["characters"][character_id] = {
            "guest_id": guest_id,
            "name": name,
            "state": copy.deepcopy(state),
        }
        return character_id

    def issue_guest(self, name):
        """Issue a campaign guest credential. The cleartext is returned once."""
        with self._writer, self._mutex:
            self._require_open()
            name = _name(name)
            candidate = copy.deepcopy(self._data)
            identity = self._add_guest(candidate, name)
            self._commit(candidate, verify_content=False)
            return identity

    def register_direct_guest(self, guest_id: str, credential: str, *, steam_profile: tuple[str, str] | None = None) -> None:
        """Enroll the same local guest across retries without replacing an existing owner."""
        with self._writer:
            self._require_open()
            if not _is_uuid(guest_id) or type(credential) is not str or not _CREDENTIAL_RE.fullmatch(credential):
                raise AuthenticationError("Campaign guest authentication failed.")
            profile = {}
            if steam_profile is not None:
                account, name = steam_profile
                if not valid_steam_account(account):
                    raise AuthenticationError("Invalid Steam account.")
                profile = {"steam_account": account, "name": _name(name)}
            if guest_id in self._data["guests"]:
                self._authenticate(guest_id, credential)
                guest = self._data["guests"][guest_id]
                if profile and guest.get("direct") is True:
                    if guest.get("steam_account", account) != account:
                        raise AuthenticationError("This guest belongs to another Steam account.")
                    if profile["name"] == "Steam player" and "steam_account" in guest:
                        profile.pop("name")
                    # Reconnect attribution is saved with the next campaign checkpoint.
                    with self._mutex:
                        guest.update(profile)
                return
            if len(credential) != 43:
                raise AuthenticationError("Invalid Direct IP guest credential.")
            candidate = copy.deepcopy(self._data)
            candidate["guests"][guest_id] = {
                "name": "Direct IP guest",
                "credential_sha256": hashlib.sha256(credential.encode("ascii")).hexdigest(),
                "direct": True,
                **profile,
            }
            self._commit(candidate, verify_content=False)

    async def register_direct_guest_async(self, guest_id: str, credential: str, *,
                                          steam_profile: tuple[str, str] | None = None) -> None:
        """Enroll a guest without delaying other relay traffic."""
        await self._run_writer(self.register_direct_guest, guest_id, credential, steam_profile=steam_profile)

    def is_direct_guest(self, guest_id: str) -> bool:
        with self._mutex:
            self._require_open()
            guest = self._data["guests"].get(guest_id)
            return bool(guest and guest.get("direct") is True)

    def issue_invitation(self, guest_name, character_name):
        """Create a guest and a starter character in the same save revision."""
        with self._writer, self._mutex:
            self._require_open()
            guest_name = _name(guest_name)
            character_name = _name(character_name)
            candidate = copy.deepcopy(self._data)
            identity = self._add_guest(candidate, guest_name)
            character_id = self._add_character(candidate, identity["guest_id"], character_name, {})
            self._commit(candidate, verify_content=False)
            return {**identity, "character_id": character_id}

    def _authenticate(self, guest_id, credential):
        self._require_open()
        if not _is_uuid(guest_id) or type(credential) is not str or not _CREDENTIAL_RE.fullmatch(credential):
            raise AuthenticationError("Campaign guest authentication failed.")
        guest = self._data["guests"].get(guest_id)
        expected = guest["credential_sha256"] if guest is not None else "0" * 64
        supplied = hashlib.sha256(credential.encode("ascii")).hexdigest()
        if not secrets.compare_digest(supplied, expected) or guest is None:
            raise AuthenticationError("Campaign guest authentication failed.")

    def _public_character(self, character_id):
        return {"character_id": character_id, **copy.deepcopy(self._data["characters"][character_id])}

    def character_names(self, character_ids):
        with self._mutex:
            self._require_open()
            characters = self._data["characters"]
            return {character_id: characters[character_id]["name"]
                    for character_id in character_ids if character_id in characters}

    def linked_character_catalog(self, guest_id):
        """Only for an application session already authenticated by this store."""
        with self._mutex:
            self._require_open()
            if guest_id not in self._data["guests"]:
                raise AuthenticationError("Unknown campaign guest.")
            return [
                {"character_id": character_id, "name": character["name"]}
                for character_id, character in self._data["characters"].items()
                if character["guest_id"] == guest_id and character["state"].get(DELETED) is not True
            ]

    def linked_character_catalog_reply(self, guest_id):
        with self._mutex:
            roster = self.linked_character_catalog(guest_id)
            guest = self._data["guests"][guest_id]
            result = {"ok": True, "characters": roster}
            if "steam_account" in guest:
                result["creator"] = {"name": guest["name"], "steam_account": guest["steam_account"]}
            return result

    def create_linked_character(self, guest_id, name, operation_id, *, appearance=None, profile=None):
        """Create once for the owner of an authenticated application session."""
        if not isinstance(operation_id, str) or not re.fullmatch(r"[0-9a-f]{32}", operation_id):
            raise CharacterError("Invalid character creation operation ID.")
        if appearance is not None:
            from .native_player_avatar import character_appearance

            if not character_appearance(appearance):
                raise CharacterError("Invalid stock character appearance.")
        if profile is not None:
            from .native_guest_creator import valid_profile

            if appearance is None or not valid_profile(profile):
                raise CharacterError("Invalid stock character profile.")
        with self._writer:
            self._require_open()
            if guest_id not in self._data["guests"]:
                raise AuthenticationError("Unknown campaign guest.")
            name = _name(name)
            character_id = linked_character_id(guest_id, operation_id)
            existing = self._data["characters"].get(character_id)
            if existing is not None:
                if (existing["state"].get(DELETED) is True
                        or existing["guest_id"] != guest_id or existing["name"] != name
                        or existing["state"].get("creator_appearance") != appearance
                        or existing["state"].get("creator_profile") != profile):
                    raise CharacterError("Character creation operation ID is already in use.")
            else:
                candidate = copy.deepcopy(self._data)
                state = {"creator_appearance": appearance} if appearance is not None else {}
                if profile is not None:
                    state["creator_profile"] = profile
                self._add_character(candidate, guest_id, name, state, character_id)
                self._commit(candidate, verify_content=False)
            return {"character_id": character_id, "name": name}

    async def create_linked_character_async(self, guest_id, name, operation_id, *, appearance=None, profile=None):
        """Publish a new character before returning its ID to the guest."""
        return await self._run_writer(self.create_linked_character, guest_id, name, operation_id,
                                      appearance=appearance, profile=profile)

    def list_characters(self, guest_id, credential):
        """Return only the authenticated guest's persistent characters."""
        with self._mutex:
            self._authenticate(guest_id, credential)
            characters = self._data["characters"]
            return [
                self._public_character(character_id)
                for character_id, character in characters.items()
                if character["guest_id"] == guest_id and character["state"].get(DELETED) is not True
            ]

    def create_character(self, guest_id, credential, name, state=None):
        """Persist a new character for an authenticated guest."""
        with self._writer, self._mutex:
            self._authenticate(guest_id, credential)
            name = _name(name)
            state = {} if state is None else state
            _validate_state(state)
            candidate = copy.deepcopy(self._data)
            character_id = self._add_character(candidate, guest_id, name, state)
            self._commit(candidate, verify_content=bool(state))
            return self._public_character(character_id)

    def _drop_lease(self, lease):
        del self._lease_by_id[lease.lease_id]
        del self._lease_by_guest[lease.guest_id]

    def _expire_leases(self, now):
        for lease in tuple(self._lease_by_id.values()):
            if lease.deadline is not None and lease.deadline <= now:
                self._drop_lease(lease)

    def _get_lease(self, lease_id):
        lease = self._lease_by_id.get(lease_id) if type(lease_id) is str else None
        if lease is None:
            raise LeaseError("The character lease is unavailable or expired.")
        return lease

    def activate(self, guest_id, credential, character_id, *, grace_seconds=DEFAULT_RECONNECT_GRACE):
        """Activate a saved character or reclaim its reserved connection lease."""
        with self._mutex:
            self._authenticate(guest_id, credential)
            grace_seconds = _valid_grace(grace_seconds)
            character = self._data["characters"].get(character_id) if _is_uuid(character_id) else None
            if character is None or character["guest_id"] != guest_id or character["state"].get(DELETED) is True:
                raise CharacterError("The selected character is unavailable to this guest.")

            self._expire_leases(self._clock())
            lease = self._lease_by_guest.get(guest_id)
            resumed = lease is not None
            if resumed:
                if lease.deadline is None or lease.character_id != character_id:
                    raise LeaseError("This guest already has an active or reserved character.")
                lease.deadline = None
            else:
                lease = _Lease(secrets.token_urlsafe(24), guest_id, character_id, grace_seconds)
                self._lease_by_id[lease.lease_id] = lease
                self._lease_by_guest[guest_id] = lease

            return {
                "lease_id": lease.lease_id,
                "character": self._public_character(character_id),
                "resumed": resumed,
            }

    def disconnect(self, lease_id, grace_seconds=None):
        """Reserve a disconnected character. Repeated notices keep the same deadline."""
        with self._mutex:
            self._require_open()
            now = self._clock()
            self._expire_leases(now)
            lease = self._get_lease(lease_id)
            duration = lease.grace_seconds if grace_seconds is None else _valid_grace(grace_seconds)
            if lease.deadline is None:
                lease.deadline = now + duration
            self._expire_leases(now)

    def release(self, lease_id):
        """End a character lease after an orderly departure."""
        with self._mutex:
            self._require_open()
            self._expire_leases(self._clock())
            self._drop_lease(self._get_lease(lease_id))

    def _checkpoint_candidate(self, world, character_states, unleased_states=None, *, retained_states=None):
        self._require_open()
        _validate_state(world)
        if type(character_states) is not dict:
            raise CampaignFormatError("Character snapshots must be keyed by lease ID.")
        if retained_states is not None and type(retained_states) is not dict:
            raise CampaignFormatError("Retained character snapshots must be keyed by character ID.")
        with self._mutex:
            self._expire_leases(self._clock())
            previous = self._data
            assignments = {lease_id: lease.character_id for lease_id, lease in self._lease_by_id.items()}
        current_leases = {character_id: lease_id for lease_id, character_id in assignments.items()}
        candidate = copy.deepcopy(previous)
        candidate["world"] = copy.deepcopy(world)
        characters = candidate["characters"]
        updated = set()
        if unleased_states:
            if type(unleased_states) is not dict:
                raise CampaignFormatError("Unleased character snapshots must be keyed by character ID.")
            for character_id, state in unleased_states.items():
                if character_id in current_leases or character_id not in characters:
                    raise LeaseError("The character is leased or no longer exists.")
                _validate_state(state)
                self._update_character_state(characters[character_id], state)
                updated.add(character_id)
        for lease_id, state in character_states.items():
            character_id = assignments.get(lease_id) if type(lease_id) is str else None
            if character_id is None:
                raise LeaseError("The character lease is unavailable or expired.")
            _validate_state(state)
            self._update_character_state(characters[character_id], state)
            updated.add(character_id)
        if retained_states:
            for character_id, retained in retained_states.items():
                if not _is_uuid(character_id) or type(retained) is not tuple or len(retained) != 2:
                    raise CampaignFormatError("A retained snapshot requires a character ID, lease, and state.")
                expected_lease, state = retained
                if expected_lease is not None and (type(expected_lease) is not str or not expected_lease):
                    raise CampaignFormatError("A retained snapshot has an invalid expected lease.")
                if character_id in updated:
                    raise LeaseError("The retained character already has a checkpoint snapshot.")
                character = characters.get(character_id)
                if character is None or character["state"].get(DELETED) is True:
                    raise LeaseError("The retained character no longer exists.")
                current_lease = current_leases.get(character_id)
                if current_lease is not None and current_lease != expected_lease:
                    raise LeaseError("The retained character has a different lease.")
                _validate_state(state)
                self._update_character_state(character, state)
        return candidate

    @staticmethod
    def _update_character_state(character, state):
        selections = {key: value for key, value in character["state"].items()
                      if key in {"creator_appearance", "creator_profile", DELETED}}
        character["state"] = copy.deepcopy(state)
        character["state"].update(selections)

    def checkpoint(self, world, character_states, *, unleased_states=None):
        """Save a campaign and its exact character snapshots in one revision."""
        return self._write_checkpoint(world, character_states, unleased_states)

    def _write_checkpoint(self, world, character_states, unleased_states, after_commit=None, *, retained_states=None):
        with self._writer:
            candidate = self._checkpoint_candidate(world, character_states, unleased_states, retained_states=retained_states)
            revision = self._commit(candidate)
            if after_commit is not None:
                after_commit()
            return revision

    @property
    def checkpoint_in_progress(self) -> bool:
        return not self._checkpoint_idle.is_set()

    async def wait_for_checkpoint(self) -> None:
        """Allow a relay callback to wait without occupying its event loop."""
        while not self._checkpoint_idle.is_set():
            await self._checkpoint_idle.wait()

    async def checkpoint_async(self, world, character_states, *, unleased_states=None, retained_states=None, after_commit=None):
        """Commit on a worker and run optional cleanup before releasing the writer."""
        return await self._run_writer(self._write_checkpoint, world, character_states, unleased_states, after_commit,
                                      retained_states=retained_states, checkpoint=True)

    async def _run_writer(self, operation, *args, checkpoint=False, **kwargs):
        if checkpoint:
            self._pending_checkpoints += 1
            self._checkpoint_idle.clear()
        try:
            async with self._async_writer:
                writer = asyncio.create_task(asyncio.to_thread(operation, *args, **kwargs))
                try:
                    return await asyncio.shield(writer)
                except asyncio.CancelledError:
                    # Filesystem work already running must finish before the next writer or host shutdown.
                    while not writer.done():
                        try:
                            await asyncio.shield(writer)
                        except asyncio.CancelledError:
                            continue
                        except Exception:
                            break
                    if not writer.cancelled():
                        writer.exception()
                    raise
        finally:
            if checkpoint:
                self._pending_checkpoints -= 1
                if not self._pending_checkpoints:
                    self._checkpoint_idle.set()

    def save_character(self, lease_id, state):
        """Save a connected or grace-reserved character and return the revision."""
        with self._writer:
            if type(lease_id) is not str:
                raise LeaseError("The character lease is unavailable or expired.")
            candidate = self._checkpoint_candidate(self._data["world"], {lease_id: state})
            return self._commit(candidate)

    def save_world(self, state):
        """Save world state and return the revision."""
        return self.checkpoint(state, {})

    @property
    def revision(self):
        """Return the durable revision without copying the campaign."""
        with self._mutex:
            self._require_open()
            return self._data["revision"]

    def status(self):
        """Return campaign and roster data for trusted local inspection."""
        with self._mutex:
            self._require_open()
            now = self._clock()
            self._expire_leases(now)
            return {
                "schema_version": SCHEMA_VERSION,
                "campaign_id": self._data["campaign_id"],
                "revision": self._data["revision"],
                "recovered": self.recovered,
                "world": copy.deepcopy(self._data["world"]),
                "guest_count": len(self._data["guests"]),
                "characters": [
                    self._public_character(character_id) for character_id in self._data["characters"]
                ],
                "leases": [
                    {
                        "guest_id": lease.guest_id,
                        "character_id": lease.character_id,
                        "state": "active" if lease.deadline is None else "reserved",
                        "grace_remaining": None if lease.deadline is None else max(0.0, lease.deadline - now),
                    }
                    for lease in self._lease_by_id.values()
                ],
            }

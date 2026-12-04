"""Lease the exact staged Unreal process that owns the embedded Python worker."""

import asyncio
from collections.abc import Callable, Mapping
import ctypes
from ctypes import wintypes
from dataclasses import dataclass
import os
from pathlib import Path
import re
import stat
import threading
import uuid

from . import native_host_save, native_map_preflight, native_title_entry, native_zone_rejoin, runtime
from .control import NAME
from .local_bridge import LocalBridge, LocalStatus, NativeTitleStartup, ResidentRole
from .title_handoff import _isolated_stock_title, _stock_title


STARTUP_KEY = native_title_entry.STARTUP_KEY
TITLE_STARTUP_FIXTURE = "native-title-startup-fixture.json"
BRIDGE_ENV = "SILVERFISH_COOP_BRIDGE"
OPT_IN_ENV = "SILVERFISH_COOP_EMBEDDED_ENGINE"
_ROLE_ROOTS = {"host": "campaigns", "client": "clients"}
UNIFIED_ENV = "SILVERFISH_COOP_UNIFIED_TITLE"
INSTALLED_ENV = "SILVERFISH_COOP_INSTALLED_TITLE"
SELECTABLE_ROLE_ENV = "SILVERFISH_COOP_NATIVE_SELECTABLE_ROLE"
_UUID = re.compile(r"[a-f0-9]{32}")
_FEATURE = re.compile(r"SILVERFISH_COOP_[A-Z0-9_]+")
_STARTUP_OPTIONS = ("userdir", "multihome", "port")
_STARTUP_OPTION = re.compile(r"(?<!\w)(?:userdir|multihome|port)\s*=", re.IGNORECASE)
_CREATOR_MAP = "/Game/Classes/Maps/CharacterSelect_Map_P"
_MAX_TIMEOUT = 30
_RESIDENT_ROLE_MARKER = {
    ResidentRole.HOST: runtime.NATIVE_RESIDENT_HOST_STATUS,
    ResidentRole.GUEST: runtime.NATIVE_RESIDENT_GUEST_STATUS,
}


@dataclass(frozen=True)
class _Startup:
    pid: int
    image: Path
    argv: tuple[str, ...]
    environment: Mapping[str, str | None]


@dataclass(frozen=True)
class InitialHostWorld:
    map: str
    save_scope: str
    sequence: int


def unowned_resident_title(snapshot, saved_directory: Path):
    if (isinstance(snapshot, dict) and snapshot.get(runtime.NATIVE_RESIDENT_TITLE_STATUS) is True
            and "save_scope" in snapshot and snapshot["save_scope"] is None
            and not any(marker in snapshot for marker in _RESIDENT_ROLE_MARKER.values())):
        return _isolated_stock_title(snapshot, saved_directory)


def _current_startup(names: tuple[str, ...]) -> _Startup:
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    module_name = kernel.GetModuleFileNameW
    module_name.argtypes = [wintypes.HMODULE, wintypes.LPWSTR, wintypes.DWORD]
    module_name.restype = wintypes.DWORD
    image = ctypes.create_unicode_buffer(32768)
    length = module_name(None, image, len(image))
    if not 0 < length < len(image):
        raise OSError("Cannot read the current Windows executable")

    command_line = kernel.GetCommandLineW
    command_line.argtypes = []
    command_line.restype = wintypes.LPWSTR
    split_argv = ctypes.WinDLL("shell32", use_last_error=True).CommandLineToArgvW
    split_argv.argtypes = [wintypes.LPCWSTR, ctypes.POINTER(ctypes.c_int)]
    split_argv.restype = ctypes.POINTER(wintypes.LPWSTR)
    free = kernel.LocalFree
    free.argtypes = [wintypes.HLOCAL]
    free.restype = wintypes.HLOCAL
    count = ctypes.c_int()
    arguments = split_argv(command_line(), ctypes.byref(count))
    if not arguments:
        raise OSError("Cannot read the current Windows startup arguments")
    try:
        argv = tuple(arguments[index] for index in range(count.value))
    finally:
        free(ctypes.cast(arguments, wintypes.HLOCAL))

    read_env = kernel.GetEnvironmentVariableW
    read_env.argtypes = [wintypes.LPCWSTR, wintypes.LPWSTR, wintypes.DWORD]
    read_env.restype = wintypes.DWORD
    buffer = ctypes.create_unicode_buffer(32768)
    environment = {}
    for name in names:
        ctypes.set_last_error(0)
        length = read_env(name, buffer, len(buffer))
        if length >= len(buffer) or (length == 0 and ctypes.get_last_error() not in (0, 203)):
            raise OSError("Cannot read the staged engine environment")
        environment[name] = None if not length and ctypes.get_last_error() == 203 else buffer.value[:length]
    return _Startup(os.getpid(), Path(image.value), argv, environment)


def _options(argv: tuple[str, ...]) -> dict[str, str]:
    options = {}
    for argument in argv[1:]:
        name, equals, value = argument.partition("=")
        option = name.casefold().lstrip("-/+")
        if option in _STARTUP_OPTIONS:
            if (name.casefold() != "-" + option or not equals or not value or option in options
                    or _STARTUP_OPTION.search(value)):
                raise ValueError("Ambiguous staged Unreal startup option")
            options[option] = value
        elif _STARTUP_OPTION.search(argument):
            raise ValueError("Ambiguous staged Unreal startup option")
    return options


def _exact_existing(path: Path, *, directory: bool = True) -> Path:
    """Reject a stage component or private mailbox that resolves elsewhere."""
    if path.resolve(strict=True) != path or not (path.is_dir() if directory else path.is_file()):
        raise ValueError("The staged engine path is not an exact local path")
    return path


def _assert_no_reparse(status: os.stat_result) -> None:
    if (getattr(status, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT
            or stat.S_ISLNK(status.st_mode)):
        raise ValueError("The isolated Unreal save tree contains a reparse point")


def assert_private_saved_tree(profile: Path) -> None:
    """Reject existing redirections without entering them or creating a profile."""
    profile = profile.absolute()
    if profile.resolve() != profile:
        raise ValueError("The isolated Unreal game profile is not an exact local directory")
    try:
        profile_status = profile.lstat()
    except FileNotFoundError:
        return
    _assert_no_reparse(profile_status)
    if not stat.S_ISDIR(profile_status.st_mode):
        raise ValueError("The isolated Unreal game profile is not an exact local directory")
    saved = profile / "Saved"
    try:
        status = saved.lstat()
    except FileNotFoundError:
        return
    _assert_no_reparse(status)
    if not stat.S_ISDIR(status.st_mode):
        raise ValueError("The isolated Unreal Saved path is not a directory")
    pending = [saved]
    while pending:
        with os.scandir(pending.pop()) as entries:
            for entry in entries:
                status = entry.stat(follow_symlinks=False)
                _assert_no_reparse(status)
                if stat.S_ISDIR(status.st_mode):
                    pending.append(entry.path)


def _stock_profile() -> Path:
    shell = ctypes.WinDLL("shell32.dll", winmode=0x800)
    folder = shell.SHGetFolderPathW
    folder.argtypes = (wintypes.HWND, ctypes.c_int, wintypes.HANDLE, wintypes.DWORD, wintypes.LPWSTR)
    folder.restype = ctypes.c_long
    buffer = ctypes.create_unicode_buffer(260)
    if folder(None, 0x001C, None, 0, buffer) != 0:
        raise OSError("Could not locate the Windows local application data directory")
    return _exact_existing(Path(buffer.value)) / "SilverFish"


def _qualify(startup: _Startup, work: Path, directory: Path, role: str,
             required_env: Mapping[str, str | None]) -> tuple[Path, Path]:
    game = runtime.content_root(work)
    executable = _exact_existing(game / runtime.SHIPPING, directory=False)
    if (startup.pid != os.getpid() or not startup.argv
            or startup.image.resolve(strict=True) != executable
            or Path(startup.argv[0]).resolve(strict=True) != executable):
        raise ValueError("The embedded worker does not own the exact staged executable")
    if startup.environment.get(OPT_IN_ENV) != "1" or any(
        startup.environment.get(key) != value for key, value in required_env.items()
    ):
        raise ValueError("The embedded worker lacks its staged role environment")
    metadata = runtime.read_json(_exact_existing(runtime.stage_manifest(game), directory=False))
    fingerprint = metadata.get("game_build")
    if metadata.get("schema") != 1 or not isinstance(fingerprint, str) or not re.fullmatch(r"[a-f0-9]{64}", fingerprint):
        raise ValueError("The embedded worker's game stage is unrecognized")

    if not NAME.fullmatch(directory.name):
        raise ValueError("Invalid staged engine profile name")
    unified = role == "title" and required_env.get(UNIFIED_ENV) == "1"
    if role == "title" and not unified:
        raise ValueError("A unified title process requires its own startup environment")
    role_path = _exact_existing(work / ("titles" if unified else _ROLE_ROOTS[role]) / directory.name)
    if directory.resolve(strict=True) != role_path:
        raise ValueError("The profile does not belong to the staged engine role")
    bridge = Path(startup.environment.get(BRIDGE_ENV) or "")
    if not _UUID.fullmatch(bridge.name) or bridge != role_path / "run" / "game-bridge" / bridge.name:
        raise ValueError("The embedded worker lacks its exact role bridge")
    _exact_existing(bridge)

    options = _options(startup.argv)
    requested_directory = Path(options.get("userdir", ""))
    resident = required_env.get("SILVERFISH_COOP_RESIDENT_TITLE") == "1"
    installed = required_env.get(INSTALLED_ENV) == "1"
    if installed and (not unified or not resident):
        raise ValueError("The installed game requires the unified title")
    stock = installed and startup.environment.get("SILVERFISH_COOP_HEADLESS") != "1"
    if stock and "userdir" in options:
        raise ValueError("The installed title requires the stock player directory")
    if not stock and requested_directory != role_path / "game-user":
        seat = requested_directory.parent
        if (not resident or unified or requested_directory.name != "game-user" or seat.parent != work / "titles"
                or not NAME.fullmatch(seat.name)):
            raise ValueError("The engine was not started with its isolated user directory")
        for branch in (seat.parent, seat):
            _assert_no_reparse(branch.lstat())
            _exact_existing(branch)
    profile = _exact_existing(_stock_profile() if stock else requested_directory)
    expected_bind = "127.0.0.1" if role == "client" and not resident else None
    if "port" in options or options.get("multihome") != expected_bind:
        raise ValueError("The engine startup network options do not match its staged role")
    assert_private_saved_tree(profile)
    return profile / "Saved", bridge


async def select_save_scope(bridge: runtime.Bridge, scope: native_host_save.SaveScope) -> None:
    directory = native_host_save.directory(scope)
    directory.mkdir(parents=True, exist_ok=True)
    if native_host_save.directory(scope) != directory:
        raise ValueError("The private co-op save directory moved")
    resident_guest = getattr(bridge, "resident_guest_lifecycle", False)
    resident_host = getattr(bridge, "resident_host_native_status", False)
    if resident_host:
        action = "native-resident-host-select"
    elif resident_guest:
        action = "native-resident-guest-select"
    else:
        action = "native-save-scope-select"
    selected = await bridge.command(action, scope.id)
    if selected.get("save_scope") != scope.id:
        raise RuntimeError("The game did not verify the selected co-op save scope")
    if resident_guest or resident_host:
        await bridge.wait_for(lambda frame: frame.get("save_scope") == scope.id and frame["sequence"] > selected["sequence"])


class EmbeddedEngine:
    """A single-use process view and bridge owned by the embedded service.

    poll and returncode describe the lease. A released view has a return code
    even though the current game process remains alive at its stock title.
    """

    _lock = threading.Lock()
    _used = False

    def __init__(self, pid: int, mailbox: Path, saved_directory: Path, internal_port: int | None, *,
                 session_directory: Path, resident_role: ResidentRole | None = None):
        if resident_role is not None and (not isinstance(resident_role, ResidentRole)
                                          or (resident_role is ResidentRole.HOST) != (internal_port is not None)):
            raise ValueError("The selected native role does not match its private listener")
        self.pid = pid
        self.internal_port = internal_port
        self.returncode = None
        self.bridge = runtime.Bridge(mailbox, self)
        self._native_title = None
        self.selectable_roles = os.environ.get(SELECTABLE_ROLE_ENV) == "1"
        self._resident_role = resident_role if self.selectable_roles else None
        self._title_identity = None
        if os.environ.get(INSTALLED_ENV) == "1" and os.environ.get("SILVERFISH_COOP_RESIDENT_TITLE") == "1":
            image = _current_startup(()).image
            self.bridge.resident_status = LocalStatus.connect_readonly(image)
            self._native_title = NativeTitleStartup.connect(image)
        self.session_directory = session_directory
        self._saved_directory = saved_directory
        self._save_scope = None
        self._scope_confirmed = False
        self._initial_host_world: InitialHostWorld | None = None
        self._sequence = 0
        self._state = "acquiring"

    def poll(self) -> int | None:
        return self.returncode

    @property
    def profile(self) -> Path:
        return self._saved_directory.parent

    def read_native_title(self):
        return self._native_title.read() if self._native_title is not None else None

    @classmethod
    async def acquire(cls, work: Path, directory: Path, *, role: str, internal_port: int | None = None,
                      required_env: Mapping[str, str | None] | None = None, timeout: float = 12) -> "EmbeddedEngine":
        """Check immutable process startup and two advancing qualified stock-title frames."""
        if (role not in _ROLE_ROOTS
                or role == "host" and (type(internal_port) is not int or not 1 <= internal_port <= 65535)
                or role == "client" and internal_port is not None):
            raise ValueError("Invalid staged engine role or private co-op port")
        if not 0 < timeout <= _MAX_TIMEOUT:
            raise ValueError("Expected a bounded engine startup timeout")
        conditions = dict(required_env or {})
        if any(not isinstance(key, str) or not _FEATURE.fullmatch(key) or key in {BRIDGE_ENV, OPT_IN_ENV}
               or value is not None and not isinstance(value, str) for key, value in conditions.items()):
            raise ValueError("Invalid staged engine environment condition")

        startup = _current_startup((OPT_IN_ENV, BRIDGE_ENV, *conditions))
        saved_directory, mailbox = _qualify(startup, work.resolve(strict=True), directory, role, conditions)
        with cls._lock:
            if cls._used:
                raise RuntimeError("The staged engine lease was already used in this process")
            cls._used = True
        engine = cls(startup.pid, mailbox, saved_directory, internal_port, session_directory=directory)
        await engine.observe_title(timeout=timeout)
        return engine

    async def observe_native_startup(self, *, timeout: float = 12, command_baseline: bool = False) -> int | None:
        if self._native_title is None:
            if self.selectable_roles:
                raise RuntimeError("The selected native roles require the stock title observer")
            return None
        if self.selectable_roles and command_baseline and (self._resident_role is None or self.bridge.resident_status is None):
            raise RuntimeError("The selected native role requires the unowned title command status")
        if not 0 < timeout <= _MAX_TIMEOUT:
            raise ValueError("Expected a bounded native title timeout")
        first = None
        async with asyncio.timeout(timeout):
            while True:
                raw = self.read_native_title()
                snapshot = native_title_entry.parse_native_startup(*raw) if raw else None
                current = _isolated_stock_title(snapshot, self._saved_directory)
                # The native sample sequence is independent of command receipts.
                bridge_frame = self.bridge.snapshot() if current and command_baseline else None
                bridge_title = _stock_title(bridge_frame)
                native_guest_status = bool(bridge_title and bridge_frame.get(runtime.NATIVE_RESIDENT_GUEST_STATUS) is True)
                native_host_status = bool(bridge_title and bridge_frame.get(runtime.NATIVE_RESIDENT_HOST_STATUS) is True)
                if self.selectable_roles and command_baseline:
                    bridge_title = (unowned_resident_title(bridge_frame, self._saved_directory)
                                    if self.bridge.status_source == "memory" else None)
                    native_guest_status = native_host_status = False
                elif native_guest_status or native_host_status:
                    # Only this process's exact in-memory status can choose the native command owner.
                    bridge_title = (_isolated_stock_title(bridge_frame, self._saved_directory)
                                    if getattr(self.bridge, "resident_status", None) is not None
                                    and self.bridge.status_source == "memory" and "save_scope" in bridge_frame
                                    and bridge_frame["save_scope"] is None
                                    else None)
                    if bridge_title and native_host_status != (self.internal_port is not None):
                        raise RuntimeError("The native status producer did not match the staged role")
                if not current or command_baseline and (not bridge_title or bridge_title[1] != current[1]):
                    first = None
                elif first is None or first[1] != current[1]:
                    first = current
                elif current[0] > first[0]:
                    sequence = bridge_title[0] if bridge_title else None
                    if self.selectable_roles and bridge_title:
                        self._title_identity = bridge_title[1]
                    if native_guest_status:
                        self.bridge.resident_guest_native_status = True
                        self.bridge.resident_guest_lifecycle = True
                    if native_host_status:
                        self.bridge.resident_host_native_status = True
                    if (os.environ.get("SILVERFISH_COOP_HEADLESS") == "1"
                            and os.environ.get("SILVERFISH_COOP_TITLE_FIXTURES") == "1"):
                        runtime.write_json(self.bridge.directory / TITLE_STARTUP_FIXTURE, {
                            "pid": self.pid, "first_sequence": first[0], "sequence": current[0],
                            "bridge_sequence": sequence,
                        })
                    return sequence
                await asyncio.sleep(.1)

    async def observe_title(self, *, timeout: float = 12) -> None:
        if self._state != "acquiring":
            raise RuntimeError("The engine lease already observed a title")
        if self._native_title is not None or self.selectable_roles:
            sequence = await self.observe_native_startup(timeout=timeout, command_baseline=True)
            self._sequence = sequence
            if self._resident_role is not None:
                # The service uses the selected role for startup preflight. The
                # first scoped command still waits for its native owner receipt.
                self.bridge.resident_host_native_status = self._resident_role is ResidentRole.HOST
                self.bridge.resident_guest_native_status = self._resident_role is ResidentRole.GUEST
                self.bridge.resident_guest_lifecycle = self.bridge.resident_guest_native_status
            self._state = "active"
            return
        first = None

        def advancing(snapshot):
            nonlocal first
            frame = _isolated_stock_title(snapshot, self._saved_directory)
            if not frame:
                first = None
                return False
            if first is None or first[1] != frame[1]:
                first = frame
                return False
            return frame[0] > first[0]

        status = await self.bridge.wait_for(advancing, timeout=timeout)
        self._sequence = status["sequence"]
        self._state = "active"

    def attach_local_bridge(self) -> None:
        if self._state != "active" or self.bridge.local_bridge is not None:
            raise RuntimeError("The active engine lease already owns its command bridge")
        image = _current_startup(()).image
        if self._resident_role is not None:
            self.bridge.local_bridge = LocalBridge.connect_resident(image, self._resident_role, self._sequence)
        else:
            self.bridge.local_bridge = LocalBridge.connect(image)
        if (self.bridge.local_bridge is None
                and (getattr(self.bridge, "resident_guest_native_status", False)
                     or getattr(self.bridge, "resident_host_native_status", False))):
            raise RuntimeError("The native status producer did not open the ordinary game bridge")

    def _role_title(self, frame):
        if (self.bridge.status_source == "memory"
                and frame.get(_RESIDENT_ROLE_MARKER[self._resident_role]) is True):
            return _isolated_stock_title(frame, self._saved_directory)

    async def select_save_scope(self, scope: native_host_save.SaveScope) -> None:
        if self._state != "active" or self._save_scope is not None or scope.profile != self._saved_directory.parent:
            raise ValueError("The co-op save scope does not belong to the active engine lease")
        if self._resident_role is not None:
            if self.bridge.local_bridge is None:
                raise RuntimeError("The selected native role does not own its command bridge")

            def attached(frame):
                title = self._role_title(frame)
                if not title or title[0] <= self._sequence or title[1] != self._title_identity:
                    return False
                if frame.get("save_scope", False) is not None:
                    raise RuntimeError("The native title already has a private save scope")
                return True

            ready = await self.bridge.wait_for(attached, timeout=5)
            self._sequence = ready["sequence"]
        self._save_scope = scope.id
        await select_save_scope(self.bridge, scope)
        self._scope_confirmed = True

    @property
    def initial_host_world(self) -> InitialHostWorld | None:
        return self._initial_host_world if self._state == "active" else None

    def record_initial_host_world(self, area: str, frame: dict) -> None:
        sequence = frame.get("sequence")
        if (self._state != "active" or self._initial_host_world is not None
                or self._save_scope is None or frame.get("save_scope") != self._save_scope
                or (frame.get("mode"), frame.get("state"), frame.get("map")) != ("host", "hosting", area)
                or frame.get("server_connection") is not False or type(sequence) is not int
                or sequence <= self._sequence):
            raise RuntimeError("The initial host world did not match the current scoped launch")
        self._initial_host_world = InitialHostWorld(area, self._save_scope, sequence)

    async def create_stock_host(self, scope: native_host_save.SaveScope, *,
                                on_progress: Callable[[dict], None] | None = None,
                                timeout: float = 30) -> dict | None:
        """Open the stock host editor and qualify its finished host or cancelled title."""
        if (self._state != "active" or not self.bridge.resident_host_native_status
                or self.bridge.local_bridge is None or type(self.internal_port) is not int
                or not 1 <= self.internal_port <= 65535 or self._save_scope != scope.id
                or scope.profile != self.profile or self._initial_host_world is not None
                or not 0 < timeout <= _MAX_TIMEOUT):
            raise ValueError("The native host creator does not match the active engine lease")
        slot = f"SFCoopLive_{uuid.uuid4().hex}"
        opened = await self.bridge.command(
            "native-resident-host-creator-open", scope.id, slot, str(self.internal_port), timeout=timeout,
        )
        sequence = opened["sequence"]
        loop = asyncio.get_running_loop()
        deadline = loop.time() + timeout
        creating = False
        reported = None

        def current(frame):
            return (frame["sequence"] > sequence and frame.get(runtime.NATIVE_RESIDENT_HOST_STATUS) is True
                    and frame.get("save_scope") == scope.id
                    and frame.get("native_stock_creator", {}).get("working_slot") == slot)

        def verify_working_save():
            path = native_host_save.directory(scope) / f"{slot}.sav"
            saved = path.lstat()
            _assert_no_reparse(saved)
            if path.resolve(strict=True) != path or not stat.S_ISREG(saved.st_mode) or saved.st_size < 16:
                raise RuntimeError("The stock creator did not write its scoped Unreal save")
            with path.open("rb") as stream:
                if stream.read(4) != b"GVAS":
                    raise RuntimeError("The stock creator wrote an invalid scoped Unreal save")

        while True:
            remaining = timeout if creating else deadline - loop.time()
            frame = await self.bridge.wait_for(current, timeout=remaining)
            sequence = frame["sequence"]
            creator = frame["native_stock_creator"]
            stage = creator["state"]
            if stage == "cancelled":
                if not _isolated_stock_title(frame, self._saved_directory):
                    raise RuntimeError("The stock creator did not return to the isolated title")
                return None
            if stage == "failed":
                detail = frame.get("diagnostic")
                raise RuntimeError(detail if isinstance(detail, str) and detail
                                   else "The stock creator could not finish the scoped campaign")
            if stage == "verified":
                area = creator.get("map")
                local = frame.get("pawns", {}).get("local", {})
                if (not area or area in {_CREATOR_MAP, runtime.MENU} or frame.get("remote_clients") != 0
                        or not local.get("name", "").startswith(f"Player_FP_C {area}.")
                        or not local.get("controller", "").startswith(f"PlayerControler_FP_C {area}.")):
                    raise RuntimeError("The stock creator did not adopt an authoritative host pawn")
                await asyncio.to_thread(verify_working_save)
                self.record_initial_host_world(area, frame)
                return frame
            if stage == "creating" and frame.get("map") != _CREATOR_MAP:
                raise RuntimeError("The stock creator reported an unexpected editor world")
            if creating and stage != "creating":
                deadline = loop.time() + timeout
            creating = stage == "creating"
            if on_progress is not None and stage != reported:
                on_progress(frame)
                reported = stage

    async def resume_stock_host(self, scope: native_host_save.SaveScope, saved: dict, *, timeout: float = 18) -> dict:
        """Restore a verified stock host generation using the ordinary native bridge."""
        if (self._state != "active" or not self.bridge.resident_host_native_status
                or self.bridge.local_bridge is None or self.internal_port is None or self._save_scope != scope.id
                or scope.profile != self.profile or self._initial_host_world is not None
                or not 0 < timeout <= _MAX_TIMEOUT):
            raise ValueError("The native host resume does not match the active engine lease")
        await asyncio.to_thread(native_host_save.verify_record, scope, saved)
        area, generation = saved["map"], saved["slot"]

        def scope_current():
            return self._state == "active" and self._save_scope == scope.id and self._initial_host_world is None

        installed = await native_map_preflight.wait_for_package(self.bridge, area, timeout=timeout,
                                                              source_current=scope_current)
        if not scope_current():
            raise RuntimeError("The private host scope changed while checking the campaign map")
        if installed is None:
            raise RuntimeError(f"The campaign map lookup did not finish: {area}")
        if installed is False:
            raise RuntimeError(f"The requested campaign map is unavailable: {area}")

        carry = saved.get("eather_remainder")
        fields = (scope.id, generation, area, str(self.internal_port))
        if carry is not None:
            fields += (f"{carry:.17g}",)
        receipt = await self.bridge.command("native-resident-host-resume", *fields, timeout=timeout)

        def adopted(frame):
            restored = frame.get("native_host_save", {})
            local = frame.get("pawns", {}).get("local", {})
            return (frame["sequence"] > receipt["sequence"]
                    and frame.get(runtime.NATIVE_RESIDENT_HOST_STATUS) is True
                    and frame.get("map") == area and frame.get("save_scope") == scope.id
                    and bool(local.get("name"))
                    and (restored.get("state"), restored.get("slot"), restored.get("map"), restored.get("pawn"),
                         restored.get("eather_remainder")) == ("restored", generation, area, local["name"], carry))

        frame = await self.bridge.wait_for(adopted, timeout)
        self.record_initial_host_world(area, frame)
        return frame

    async def _return_to_solo(self, timeout: float) -> dict:
        resident_guest = getattr(self.bridge, "resident_guest_lifecycle", False) and self._save_scope is not None
        resident_host = getattr(self.bridge, "resident_host_native_status", False)

        def stock_title(frame):
            return (self._role_title(frame) if self._resident_role is not None
                    else _isolated_stock_title(frame, self._saved_directory))

        if resident_host and self._save_scope is None:
            status = await self.bridge.wait_for(stock_title, timeout=timeout)
        elif resident_host:
            status = await self.bridge.command("native-resident-host-return", self._save_scope, timeout=timeout)
        elif resident_guest:
            if getattr(self.bridge, "resident_guest_native_status", False) is True:
                status = await native_zone_rejoin.command_with_ack(
                    self.bridge, "native-resident-guest-return", self._save_scope, timeout=min(timeout / 2, 8))
            else:
                await self.bridge.command("native-guest-return-presentation", self._save_scope, timeout=timeout)
                status = await self.bridge.command("native-resident-guest-return", self._save_scope, timeout=timeout)
        else:
            status = await self.bridge.command("leave", timeout=timeout)
        acknowledged = status.get("sequence")
        if (type(acknowledged) is not int or acknowledged < self._sequence
                or acknowledged == self._sequence and not (resident_guest or resident_host)):
            raise RuntimeError("The staged engine did not acknowledge stock leave on a new frame")
        if (resident_guest and status.get(runtime.NATIVE_RESIDENT_GUEST_STATUS) is True
                and status.get("save_scope") == self._save_scope and stock_title(status)):
            ready = status
        else:
            ready = await self.bridge.wait_for(
                lambda frame: stock_title(frame) and frame["sequence"] > acknowledged, timeout=timeout,
            )
        if self._save_scope is not None:
            if ready["save_scope"] == self._save_scope:
                if resident_guest or resident_host:
                    owner = "host" if resident_host else "guest"
                    released = await self.bridge.command(f"native-resident-{owner}-release", self._save_scope, timeout=timeout)
                    ready = await self.bridge.wait_for(
                        lambda frame: stock_title(frame) and frame["sequence"] > released["sequence"]
                        and frame.get("save_scope", False) is None,
                        timeout=timeout,
                    )
                else:
                    ready = await self.bridge.command("native-save-scope-release", self._save_scope, timeout=timeout)
            if ready["save_scope"] is not None or not stock_title(ready):
                raise RuntimeError("The game did not verify return to the solo save scope")
        return ready

    def _close_command_bridge(self) -> None:
        bridge, self.bridge.local_bridge = self.bridge.local_bridge, None
        if bridge is not None:
            bridge.close()

    async def release(self, *, timeout: float = 12) -> dict:
        """Request stock leave on the game thread and verify a later isolated title."""
        if self._state != "active":
            raise RuntimeError("The staged engine lease is not active")
        if not 0 < timeout <= _MAX_TIMEOUT:
            raise ValueError("Expected a bounded engine leave timeout")
        self._state = "releasing"
        try:
            async with asyncio.timeout(timeout):
                assert_private_saved_tree(self._saved_directory.parent)
                if self._resident_role is None:
                    ready = await self._return_to_solo(timeout)
                else:
                    # A failed initial select can only have changed stock title
                    # routing. Native close owns its exact rollback as well.
                    minimum = ((await self._return_to_solo(timeout))["sequence"]
                               if self._scope_confirmed else self._sequence)
                    self._close_command_bridge()
                    ready = await self.bridge.wait_for(
                        lambda frame: self.bridge.status_source == "memory" and frame["sequence"] > minimum
                        and unowned_resident_title(frame, self._saved_directory), timeout=timeout,
                    )
                assert_private_saved_tree(self._saved_directory.parent)
        except BaseException:
            self.returncode = 1
            raise
        else:
            self.returncode = 0
            return ready
        finally:
            self._close_command_bridge()
            self._state = "released"


def owns_session_bridge(bridge: Path, run: Path, engine: EmbeddedEngine | None = None) -> bool:
    if engine is None:
        return bridge.parent == run / "game-bridge"
    return (engine.bridge.directory == bridge and engine.session_directory / "run" == run
            and engine.poll() is None)

"""Process-local commands, input, and status for the embedded engine worker."""

import asyncio
from contextlib import asynccontextmanager
import ctypes
from ctypes import wintypes
from enum import IntEnum
import os
from pathlib import Path
import time
import uuid

from . import interaction_timing
from .guest_request_scope import mark_effect, unstarted_refusal


class ResidentRole(IntEnum):
    HOST = 1
    GUEST = 2


STATUS_LIMIT = 2 * 1024 * 1024
# Match the native FIFO and its largest accepted input record.
INPUT_LIMIT = 1536
CRATE_OUTCOME_INPUT_LIMIT = 4096
_PREVIOUS_RESIDENT_ITEM_USE_INPUT_LIMIT = 8960
RESIDENT_ITEM_USE_INPUT_LIMIT = 32_768
RESIDENT_DROP_INPUT_LIMIT = 10496
INPUT_CAPACITY = 64
ZONE_ROSTER_LIMIT = 8192
WEAPON_CUES_LIMIT = 16 * 1024
PRESENTATION_PLAY = "native-resident-weapon-cues-play"
SPATIAL_CUE_RECEIPT_BYTES = "native_spatial_cue_receipt_bytes"
GUEST_INTERACTION_SHOP = 1
GUEST_INTERACTION_BROKER = 2
GUEST_INTERACTION_DIALOGUE = 4
GUEST_INTERACTION_MOSBY = 8


def spatial_cue_matches(game: dict, receipt: dict) -> bool:
    pawn = game.get("pawns", {}).get("local", {}).get("name")
    return (receipt.get("state"), receipt.get("map"), receipt.get("pawn")) == (
        game.get("state"), game.get("map"), pawn)


class LocalCommandNotSubmitted(RuntimeError):
    """The command was refused or cancelled before the game claimed it."""


class LocalCommandDeferred(LocalCommandNotSubmitted):
    """A replaceable sample did not wait behind other local commands."""


class LocalCommandReplyUnavailable(RuntimeError):
    """The game may have executed the command without a readable reply."""


class LocalCommandInvalidPayload(ValueError):
    """The worker rejected a command before submitting it to the game."""


async def command_with_receipt(bridge, apply, read, *, timeout, command_id=None, read_timeout=1.5):
    """Recover the exact native receipt without executing the mutation again."""
    if getattr(bridge, "local_bridge", None) is None:
        return await bridge.command(*apply, timeout=timeout)
    command_id = command_id or uuid.uuid4().hex
    try:
        return await bridge.command(*apply, timeout=timeout, command_id=command_id)
    except (TimeoutError, LocalCommandReplyUnavailable):
        # Reading the stored result cannot apply the action again. Give a
        # transient readback failure one more chance on the same command ID.
        for attempt in range(2):
            try:
                return await bridge.command(*read, timeout=read_timeout, command_id=command_id)
            except LocalCommandInvalidPayload as error:
                raise LocalCommandReplyUnavailable("The stock settlement receipt is unavailable") from error
            except (LocalCommandNotSubmitted, LocalCommandReplyUnavailable, TimeoutError) as error:
                if attempt:
                    raise LocalCommandReplyUnavailable("The stock settlement receipt is unavailable") from error


COMBAT_REPLY_WAIT = 0.75
REPLY_RECOVERED = "bridge_reply_recovered"


async def combat_command(bridge, command, operation, *, timeout):
    if getattr(bridge, "local_bridge", None) is None:
        return await bridge.command(*command, timeout=timeout)
    operation = f"op:{operation}"
    try:
        return await bridge.command(*command, operation, timeout=min(timeout, COMBAT_REPLY_WAIT), update_status=False)
    except (TimeoutError, LocalCommandReplyUnavailable):
        try:
            receipt = await bridge.command(*command, operation, timeout=timeout, update_status=False)
        except (TimeoutError, LocalCommandNotSubmitted, LocalCommandReplyUnavailable) as error:
            raise LocalCommandReplyUnavailable("The game did not return the combat result") from error
    return {**receipt, REPLY_RECOVERED: True}


def _loaded_bridge_library(image: Path):
    if os.name != "nt":
        return None
    path = image.parent / "ue4ss" / "Mods" / "SilverfishCoopNative" / "dlls" / "main.dll"
    get_module = ctypes.WinDLL("kernel32").GetModuleHandleExW
    get_module.argtypes = [wintypes.DWORD, wintypes.LPCWSTR, ctypes.POINTER(wintypes.HMODULE)]
    get_module.restype = wintypes.BOOL
    handle = wintypes.HMODULE()
    pin_until_exit = 1
    if get_module(pin_until_exit, str(path), ctypes.byref(handle)):
        return ctypes.CDLL(str(path), handle=handle.value)
    return None


class NativeTitleStartup:
    """Read the stock title proof published on Unreal's native tick."""

    def __init__(self, copy):
        self._copy = copy
        self._copy.argtypes = [ctypes.c_uint64, ctypes.c_void_p, ctypes.c_uint32, ctypes.POINTER(ctypes.c_uint64)]
        self._copy.restype = ctypes.c_uint32
        self._buffer = ctypes.create_string_buffer(8192)

    @classmethod
    def connect(cls, image: Path):
        try:
            library = _loaded_bridge_library(image)
            return cls(library.SilverfishCopyNativeTitleStartupV1) if library is not None else None
        except (AttributeError, OSError):
            return None

    def read(self) -> tuple[int, str] | None:
        revision = ctypes.c_uint64()
        # Read again even at the same revision, so expiry is visible to the caller.
        size = self._copy(0, self._buffer, ctypes.sizeof(self._buffer), ctypes.byref(revision))
        if not size:
            return None
        if not revision.value or size > ctypes.sizeof(self._buffer):
            raise ValueError("The native title emitted an invalid startup snapshot")
        return revision.value, self._buffer[:size].decode("utf-8")


class LocalStatus:
    """Read the native status frame without owning its command queue."""

    def __init__(self, library):
        self._status_buffer = None
        self._status_revision = 0
        self._status_frame = None
        self._latest_status = getattr(library, "SilverfishBridgeStatusRevisionV1", None)
        self._copy_status = getattr(library, "SilverfishBridgeCopyStatusV1", None)
        if self._latest_status is not None and self._copy_status is not None:
            self._latest_status.argtypes, self._latest_status.restype = [], ctypes.c_uint64
            self._copy_status.argtypes = [ctypes.c_uint64, ctypes.c_void_p, ctypes.c_uint32,
                                         ctypes.POINTER(ctypes.c_uint64)]
            self._copy_status.restype = ctypes.c_uint32

    @classmethod
    def connect_readonly(cls, image: Path):
        try:
            library = _loaded_bridge_library(image)
            if library is None:
                return None
            enable = library.SilverfishBridgeEnableResidentStatusV1
        except (AttributeError, OSError):
            return None
        reader = cls(library)
        return reader if reader._enable_reader(enable) else None

    def _enable_reader(self, enable) -> bool:
        if enable is None or self._latest_status is None or self._copy_status is None:
            return False
        enable.argtypes, enable.restype = [], ctypes.c_int
        if not enable():
            return False
        self._status_buffer = ctypes.create_string_buffer(STATUS_LIMIT)
        return True

    def status_ready(self) -> bool:
        return self._status_buffer is not None and self._latest_status() != self._status_revision

    def read_status(self) -> str | None:
        if self._status_buffer is None:
            return None
        latest = self._latest_status()
        if not latest:
            self._status_revision = 0
            self._status_frame = None
        elif latest != self._status_revision:
            revision = ctypes.c_uint64()
            size = self._copy_status(self._status_revision, self._status_buffer, STATUS_LIMIT, ctypes.byref(revision))
            if not revision.value or not 0 < size <= STATUS_LIMIT:
                return None
            self._status_revision = revision.value
            try:
                self._status_frame = self._status_buffer[:size].decode("utf-8")
            except UnicodeError:
                self._status_frame = None
        return self._status_frame


class _FrameTimingSample(ctypes.Structure):
    _fields_ = [(field, ctypes.c_uint64) for field in (
        "frames", "total_us", "over_33_ms", "over_50_ms", "missed_frames", "longest_us",
        "longest_dispatch_us", "longest_engine_us", "longest_title_us", "longest_phases_available",
    )]


FRAME_INTERVAL_UPPER_US = (
    2500, 4167, 5556, 6945, 8334, 10000, 11112, 13334, 16667,
    20000, 25000, 33333, 41667, 50000, 66667, 100000, 200000, 500000,
)


class _FrameTimingSampleV2(ctypes.Structure):
    _fields_ = [
        ("timing", _FrameTimingSample),
        ("interval_counts", ctypes.c_uint64 * (len(FRAME_INTERVAL_UPPER_US) + 1)),
    ]


_FRAME_WORK = ("resident_session", "avatar_projection", "party_hud")
_FRAME_WORK_V4 = (*_FRAME_WORK, "bridge_command", "placed_respawn_probe")


class _FrameWorkTiming(ctypes.Structure):
    _fields_ = [("calls", ctypes.c_uint64), ("micros", ctypes.c_uint64)]


class _FrameTimingSampleV3(ctypes.Structure):
    _fields_ = [
        ("histogram", _FrameTimingSampleV2),
        ("total_work", _FrameWorkTiming * len(_FRAME_WORK)),
        ("longest_frame_work", _FrameWorkTiming * len(_FRAME_WORK)),
    ]


class _FrameTimingSampleV4(ctypes.Structure):
    _fields_ = [
        ("histogram", _FrameTimingSampleV2),
        ("total_work", _FrameWorkTiming * len(_FRAME_WORK_V4)),
        ("longest_frame_work", _FrameWorkTiming * len(_FRAME_WORK_V4)),
    ]


class SteamFrameTiming:
    """Drain opt-in game-thread timing without joining its command queue."""

    @classmethod
    def start(cls, image: Path):
        try:
            library = _loaded_bridge_library(image)
            if library is None:
                return None
            capture = library.SilverfishSteamFrameCaptureV1
            for version, layout in ((4, _FrameTimingSampleV4), (3, _FrameTimingSampleV3),
                                    (2, _FrameTimingSampleV2), (1, _FrameTimingSample)):
                if (sample := getattr(library, f"SilverfishSteamFrameSampleV{version}", None)) is not None:
                    buffer = layout()
                    break
            else:
                return None
        except (AttributeError, OSError):
            return None
        capture.argtypes, capture.restype = [ctypes.c_uint32], ctypes.c_int
        return cls(capture, sample, buffer) if capture(1) else None

    def __init__(self, capture, sample, buffer):
        sample.argtypes = [ctypes.POINTER(type(buffer)), ctypes.c_uint32]
        sample.restype = ctypes.c_int
        self._capture, self._sample = capture, sample
        self._buffer = buffer

    def take(self):
        sample = self._buffer
        if not self._sample(ctypes.byref(sample), ctypes.sizeof(sample)):
            return None
        histogram = getattr(sample, "histogram", sample)
        b = getattr(histogram, "timing", histogram)
        if not (b.frames or b.missed_frames):
            return None
        stats = {field: getattr(b, field) for field in ("frames", "total_us", "over_33_ms", "over_50_ms", "missed_frames")}
        if b.frames:
            longest = {"interval_us": b.longest_us}
            if b.longest_phases_available:
                longest.update(dispatch_us=b.longest_dispatch_us, engine_bracket_us=b.longest_engine_us,
                               title_hook_us=b.longest_title_us)
            stats["longest"] = longest
        if isinstance(histogram, _FrameTimingSampleV2):
            stats["interval_counts"] = list(histogram.interval_counts)
        if isinstance(sample, (_FrameTimingSampleV3, _FrameTimingSampleV4)):
            extended = isinstance(sample, _FrameTimingSampleV4)
            names = _FRAME_WORK_V4 if extended else _FRAME_WORK
            for name, total, peak in zip(names, sample.total_work, sample.longest_frame_work, strict=True):
                stats[f"{name}_calls"] = total.calls
                stats[f"{name}_total_us"] = total.micros
                if b.frames and (extended or peak.calls):
                    longest[f"{name}_calls"] = peak.calls
                    longest[f"{name}_us"] = peak.micros
        return stats

    def close(self):
        self._capture(0)


class LocalBridge(LocalStatus):
    def __init__(self, library):
        super().__init__(library)
        self._open = library.SilverfishBridgeOpenV1
        self._open.argtypes, self._open.restype = [], ctypes.c_int
        self._close = library.SilverfishBridgeCloseV1
        self._close.argtypes, self._close.restype = [], None
        self._submit = library.SilverfishBridgeSubmitV1
        self._submit.argtypes = [ctypes.c_char_p, ctypes.c_uint32]
        self._submit.restype = ctypes.c_int64
        stash_body_limit = getattr(library, "SilverfishBridgeStashBodyLimitV1", None)
        self.stash_body_limit = 0
        if stash_body_limit is not None:
            stash_body_limit.argtypes, stash_body_limit.restype = [], ctypes.c_uint32
            self.stash_body_limit = stash_body_limit()
        self._wait = library.SilverfishBridgeWaitV1
        self._wait.argtypes = [ctypes.c_int64, ctypes.c_uint32]
        self._wait.restype = ctypes.c_int32
        self._copy = library.SilverfishBridgeCopyV1
        self._copy.argtypes, self._copy.restype = [ctypes.c_int64, ctypes.c_void_p, ctypes.c_uint32], ctypes.c_int
        self._cancel = library.SilverfishBridgeCancelV1
        self._cancel.argtypes, self._cancel.restype = [ctypes.c_int64], None
        self._input_ready = library.SilverfishBridgeInputReadyV1
        self._input_ready.argtypes, self._input_ready.restype = [], ctypes.c_int
        self._read_input = library.SilverfishBridgeReadInputV1
        self._read_input.argtypes, self._read_input.restype = [ctypes.c_void_p, ctypes.c_uint32], ctypes.c_uint32
        self._start_crate_input_wake = getattr(library, "SilverfishBridgeStartResidentCrateInputWakeV1", None)
        self._wait_crate_input_wake = getattr(library, "SilverfishBridgeWaitResidentCrateInputWakeV1", None)
        self._stop_crate_input_wake = getattr(library, "SilverfishBridgeStopResidentCrateInputWakeV1", None)
        if all(function is not None for function in
               (self._start_crate_input_wake, self._wait_crate_input_wake, self._stop_crate_input_wake)):
            self._start_crate_input_wake.argtypes, self._start_crate_input_wake.restype = [], ctypes.c_uint64
            self._wait_crate_input_wake.argtypes = [ctypes.c_uint64, ctypes.POINTER(ctypes.c_uint64), ctypes.c_uint32]
            self._wait_crate_input_wake.restype = ctypes.c_int
            self._stop_crate_input_wake.argtypes, self._stop_crate_input_wake.restype = [ctypes.c_uint64], None
        else:
            self._start_crate_input_wake = None
        max_record = getattr(library, "SilverfishBridgeMaxInputRecordV1", None)
        input_padding = 0
        if max_record is not None:
            max_record.argtypes, max_record.restype = [], ctypes.c_uint32
            record_limit = max_record()
            if record_limit in (RESIDENT_ITEM_USE_INPUT_LIMIT, RESIDENT_DROP_INPUT_LIMIT,
                                _PREVIOUS_RESIDENT_ITEM_USE_INPUT_LIMIT):
                input_padding = record_limit - INPUT_LIMIT
        self._read_input_batch = getattr(library, "SilverfishBridgeReadInputBatchV1", None)
        if self._read_input_batch is not None:
            self._read_input_batch.argtypes = [ctypes.c_void_p, ctypes.c_uint32,
                                               ctypes.POINTER(ctypes.c_uint16), ctypes.c_uint32]
            self._read_input_batch.restype = ctypes.c_uint32
            self._input_buffer = ctypes.create_string_buffer(INPUT_LIMIT * INPUT_CAPACITY + input_padding)
            self._input_lengths = (ctypes.c_uint16 * INPUT_CAPACITY)()
        else:
            self._input_buffer = ctypes.create_string_buffer(INPUT_LIMIT + input_padding)
        self._enable_crate_outcome_input = getattr(library, "SilverfishBridgeEnableCrateOutcomeInputV1", None)
        if self._enable_crate_outcome_input is not None:
            self._enable_crate_outcome_input.argtypes = [ctypes.c_uint32]
            self._enable_crate_outcome_input.restype = ctypes.c_int
        self._native_events_heartbeat = getattr(library, "SilverfishBridgePublishNativeEventsHeartbeatV1", None)
        if self._native_events_heartbeat is not None:
            self._native_events_heartbeat.argtypes = [ctypes.c_int64]
            self._native_events_heartbeat.restype = ctypes.c_int
        self._stock_board_heartbeat = getattr(library, "SilverfishBridgePublishStockBoardHeartbeatV1", None)
        if self._stock_board_heartbeat is not None:
            self._stock_board_heartbeat.argtypes = [ctypes.c_int64]
            self._stock_board_heartbeat.restype = ctypes.c_int
        self._host_dig_heartbeat = getattr(library, "SilverfishBridgePublishHostDigHeartbeatV1", None)
        if self._host_dig_heartbeat is not None:
            self._host_dig_heartbeat.argtypes = [ctypes.c_int64]
            self._host_dig_heartbeat.restype = ctypes.c_int
        self._native_zone_lease = getattr(library, "SilverfishBridgePublishNativeZoneLeaseV1", None)
        if self._native_zone_lease is not None:
            self._native_zone_lease.argtypes = [ctypes.c_int64, ctypes.c_char_p, ctypes.c_uint32]
            self._native_zone_lease.restype = ctypes.c_int
        self._guest_interaction_lease = getattr(library, "SilverfishBridgePublishGuestInteractionLeaseV1", None)
        if self._guest_interaction_lease is not None:
            self._guest_interaction_lease.argtypes = [ctypes.c_int64, ctypes.c_uint32,
                                                      ctypes.c_char_p, ctypes.c_uint32,
                                                      ctypes.c_char_p, ctypes.c_uint32]
            self._guest_interaction_lease.restype = ctypes.c_int
        self._pause_offer = getattr(library, "SilverfishPauseOfferV1", None)
        self._pause_take = getattr(library, "SilverfishPauseTakeV1", None)
        if self._pause_offer is not None and self._pause_take is not None:
            self._pause_offer.argtypes, self._pause_offer.restype = [ctypes.c_char_p, ctypes.c_uint], ctypes.c_int
            self._pause_take.argtypes = [ctypes.c_char_p, ctypes.c_uint, ctypes.POINTER(ctypes.c_uint64)]
            self._pause_take.restype = ctypes.c_int
        self._steam_pause_offer = getattr(library, "SilverfishPauseSteamOfferV1", None)
        self._steam_pause_take = getattr(library, "SilverfishPauseSteamTakeV1", None)
        if self._steam_pause_offer is not None and self._steam_pause_take is not None:
            self._steam_pause_offer.argtypes, self._steam_pause_offer.restype = [ctypes.c_char_p, ctypes.c_uint], ctypes.c_int
            self._steam_pause_take.argtypes, self._steam_pause_take.restype = [ctypes.c_char_p], ctypes.c_int
        self._prop_poses = getattr(library, "SilverfishBridgePublishPropPosesV1", None)
        if self._prop_poses is not None:
            self._prop_poses.argtypes = [ctypes.c_char_p, ctypes.c_uint32]
            self._prop_poses.restype = ctypes.c_int
        self._take_local_prop_pose = getattr(library, "SilverfishBridgeTakeLocalPropPoseV1", None)
        self._local_prop_pose_buffer = None
        if self._take_local_prop_pose is not None:
            self._take_local_prop_pose.argtypes = [ctypes.c_void_p, ctypes.c_uint32]
            self._take_local_prop_pose.restype = ctypes.c_uint32
            self._local_prop_pose_buffer = ctypes.create_string_buffer(768)
        self._take_stock_loot_motion = getattr(library, "SilverfishBridgeTakeStockLootMotionV1", None)
        self._stock_loot_motion_buffer = None
        if self._take_stock_loot_motion is not None:
            self._take_stock_loot_motion.argtypes = [ctypes.c_void_p, ctypes.c_uint32]
            self._take_stock_loot_motion.restype = ctypes.c_uint32
            self._stock_loot_motion_buffer = ctypes.create_string_buffer(64 * 1024)
        self._publish_guest_sprints = getattr(library, "SilverfishBridgePublishGuestSprintsV1", None)
        if self._publish_guest_sprints is not None:
            self._publish_guest_sprints.argtypes = [ctypes.c_char_p, ctypes.c_uint32]
            self._publish_guest_sprints.restype = ctypes.c_int
        self._publish_footsteps = getattr(library, "SilverfishBridgePublishFootstepsV1", None)
        if self._publish_footsteps is not None:
            self._publish_footsteps.argtypes = [ctypes.c_char_p, ctypes.c_uint32]
            self._publish_footsteps.restype = ctypes.c_int
        self._take_local_weapon_cues = getattr(library, "SilverfishBridgeTakeLocalWeaponCuesV1", None)
        self._enable_local_weapon_cues = getattr(library, "SilverfishBridgeEnableLocalWeaponCuesV1", None)
        self._local_weapon_cues_buffer = None
        if self._take_local_weapon_cues is not None and self._enable_local_weapon_cues is not None:
            self._take_local_weapon_cues.argtypes = [ctypes.c_void_p, ctypes.c_uint32]
            self._take_local_weapon_cues.restype = ctypes.c_uint32
            self._enable_local_weapon_cues.argtypes, self._enable_local_weapon_cues.restype = [], ctypes.c_int
        self._take_avatar_pose = getattr(library, "SilverfishBridgeTakeAvatarPoseV1", None)
        self._publish_avatar_poses = getattr(library, "SilverfishBridgePublishAvatarPosesV1", None)
        self._avatar_pose_buffer = None
        if self._take_avatar_pose is not None and self._publish_avatar_poses is not None:
            self._take_avatar_pose.argtypes = [ctypes.c_void_p, ctypes.c_uint32]
            self._take_avatar_pose.restype = ctypes.c_uint32
            self._publish_avatar_poses.argtypes = [ctypes.c_char_p, ctypes.c_uint32]
            self._publish_avatar_poses.restype = ctypes.c_int
            self._avatar_pose_buffer = ctypes.create_string_buffer(512)
        self._lock = asyncio.Lock()
        self._command_count = 0
        self._enable_status = getattr(library, "SilverfishBridgeEnableStatusV1", None)

    @classmethod
    def connect(cls, image: Path):
        try:
            library = _loaded_bridge_library(image)
            if library is None:
                return None
            bridge = cls(library)
        except (AttributeError, OSError):
            return None
        if not bridge._open():
            return None
        bridge.enable_status()
        bridge.enable_local_weapon_cues()
        bridge.enable_crate_outcome_input()
        return bridge

    @classmethod
    def connect_resident(cls, image: Path, role: ResidentRole, sequence: int):
        """Claim a playable role from an observed unowned stock title."""
        if not isinstance(role, ResidentRole) or type(sequence) is not int or not 0 < sequence < 2**53:
            raise ValueError("The native title role or status sequence is invalid")
        try:
            library = _loaded_bridge_library(image)
            if library is None:
                return None
            bridge = cls(library)
            open_resident = library.SilverfishBridgeOpenResidentV2
            open_resident.argtypes, open_resident.restype = [ctypes.c_uint32, ctypes.c_uint64], ctypes.c_int
        except (AttributeError, OSError):
            return None
        if not open_resident(role, sequence):
            return None
        try:
            if bridge._enable_reader(bridge._enable_status):
                bridge.enable_local_weapon_cues()
                bridge.enable_crate_outcome_input()
                return bridge
        except BaseException:
            bridge.close()
            raise
        bridge.close()
        return None

    @classmethod
    def connect_native_title(cls, image: Path):
        """Opt into the scoped native title lane without enabling gameplay inputs."""
        try:
            library = _loaded_bridge_library(image)
            if library is None:
                return None
            open_title = library.SilverfishBridgeOpenNativeTitleV1
            open_title.argtypes, open_title.restype = [], ctypes.c_int
            bridge = cls(library)
        except (AttributeError, OSError):
            return None
        if not open_title():
            return None
        try:
            if bridge._enable_reader(bridge._enable_status):
                return bridge
        except BaseException:
            bridge.close()
            raise
        bridge.close()
        return None

    def enable_crate_outcome_input(self) -> None:
        if self._enable_crate_outcome_input is None:
            return
        slots = INPUT_CAPACITY if self._read_input_batch is not None else 1
        buffer = ctypes.create_string_buffer(max(CRATE_OUTCOME_INPUT_LIMIT * slots, len(self._input_buffer)))
        if self._enable_crate_outcome_input(CRATE_OUTCOME_INPUT_LIMIT):
            self._input_buffer = buffer

    def enable_status(self) -> None:
        self._enable_reader(self._enable_status)

    @property
    def has_pause_exit(self) -> bool:
        return self._pause_offer is not None and self._pause_take is not None

    def offer_pause_exit(self, token: bytes | None, role: int) -> int:
        return self._pause_offer(token, role) if self.has_pause_exit else 0

    def take_pause_exit(self, token: bytes, role: int) -> tuple[int, str] | None:
        if not self.has_pause_exit:
            return None
        press = ctypes.c_uint64()
        reason = {1: "quit_to_menu", 2: "save_and_quit"}.get(self._pause_take(token, role, ctypes.byref(press)))
        return (press.value, reason) if reason and press.value else None

    @property
    def has_pause_steam_invite(self) -> bool:
        return self._steam_pause_offer is not None and self._steam_pause_take is not None

    def offer_pause_steam_invite(self, token: str | None, state: str) -> bool:
        if not self.has_pause_steam_invite:
            return False
        if token is None:
            return bool(self._steam_pause_offer(None, 0))
        states = {"ready": 1, "opening": 2, "retry": 3, "friends": 4, "overlay": 5}
        return bool(self._steam_pause_offer(token.encode("ascii"), states[state]))

    def take_pause_steam_invite(self, token: str) -> bool:
        return bool(self.has_pause_steam_invite and self._steam_pause_take(token.encode("ascii")))

    async def command(self, payload: bytes, timeout: float, *, skip_if_busy: bool = False, timing=None) -> str:
        capture = interaction_timing.active.get()
        category = interaction_timing.bridge_category(payload) if capture is not None else None
        if category is not None and timing is None:
            timing = {}
        if timing is not None:
            timing["lane_enter_us"] = time.monotonic_ns() // 1000
        # Account for waiting commands even during the lock's unlocked handoff.
        if skip_if_busy and self._command_count:
            if category is not None:
                capture.local_bridge_deferred(category)
            raise LocalCommandDeferred("The local co-op command lane is busy")
        acquired = readable = False
        ticket = 0
        self._command_count += 1
        try:
            async with self._lock:
                acquired = True
                if timing is not None:
                    timing["lane_acquired_us"] = time.monotonic_ns() // 1000
                if refusal := unstarted_refusal():
                    raise LocalCommandNotSubmitted(refusal)
                ticket = self._submit(payload, len(payload))
                if timing is not None:
                    timing["native_submit_return_us"] = time.monotonic_ns() // 1000
                if not ticket:
                    raise LocalCommandNotSubmitted("The game could not queue the local co-op command")
                mark_effect("game_command")
                try:
                    delay = max(1, min(120000, int(timeout * 1000)))
                    size = await asyncio.to_thread(self._wait, ticket, delay)
                    if size == -2:
                        raise LocalCommandNotSubmitted("The game did not claim the local co-op command before it expired")
                    if size == 0:
                        raise TimeoutError("The game did not acknowledge the local co-op command")
                    if size < 0:
                        raise LocalCommandReplyUnavailable("The local co-op command receipt is unavailable")
                    if timing is not None:
                        timing["native_reply_us"] = time.monotonic_ns() // 1000
                    buffer = ctypes.create_string_buffer(size)
                    if not self._copy(ticket, buffer, size):
                        raise LocalCommandReplyUnavailable("The local co-op command receipt changed")
                    try:
                        result = buffer.raw.decode("utf-8")
                    except UnicodeDecodeError as error:
                        raise LocalCommandReplyUnavailable("The local co-op command receipt is unreadable") from error
                    readable = True
                    return result
                finally:
                    self._cancel(ticket)
        finally:
            self._command_count -= 1
            if category is not None:
                elapsed_queue = timing["lane_acquired_us"] - timing["lane_enter_us"] if acquired else None
                elapsed_reply = timing["native_reply_us"] - timing["native_submit_return_us"] if readable else None
                capture.local_bridge_finished(category, elapsed_queue, elapsed_reply, submitted=bool(ticket))

    def input_ready(self):
        return bool(self._input_ready())

    @asynccontextmanager
    async def resident_crate_input_wake(self, *also_ready: asyncio.Event,
                                       stock_ready: asyncio.Event | None = None,
                                       combat_ready: asyncio.Event | None = None,
                                       presentation_ready: asyncio.Event | None = None):
        start = self._start_crate_input_wake
        if start is None or not (token := start()):
            yield None
            return

        loop, ready = asyncio.get_running_loop(), asyncio.Event()

        def notify(channels):
            # See ResidentCrateInputWake::Channel. A legacy pulse served all workers.
            if channels & (1 | 2):
                ready.set()
                for subscriber in also_ready:
                    subscriber.set()
            if stock_ready is not None and channels & (1 | 4):
                stock_ready.set()
            if combat_ready is not None and channels & (1 | 8):
                combat_ready.set()
            if presentation_ready is not None and channels & 16:
                presentation_ready.set()

        def follow():
            cursor = ctypes.c_uint64()
            while (result := self._wait_crate_input_wake(token, ctypes.byref(cursor), 250)) >= 0:
                if result:
                    loop.call_soon_threadsafe(notify, result)

        # Use one blocking waiter for the attachment. It never reads gameplay data.
        waiter = asyncio.create_task(asyncio.to_thread(follow))
        try:
            yield ready
        finally:
            self._stop_crate_input_wake(token)
            await waiter

    def publish_native_events_heartbeat(self, stamp: int) -> bool:
        return self._native_events_heartbeat is not None and bool(self._native_events_heartbeat(stamp))

    def publish_stock_board_heartbeat(self, stamp: int) -> bool:
        return self._stock_board_heartbeat is not None and bool(self._stock_board_heartbeat(stamp))

    @property
    def host_dig_heartbeat_available(self) -> bool:
        return self._host_dig_heartbeat is not None

    def publish_host_dig_heartbeat(self, stamp: int) -> bool:
        return self._host_dig_heartbeat is not None and bool(self._host_dig_heartbeat(stamp))

    @property
    def native_zone_lease_available(self) -> bool:
        return self._native_zone_lease is not None

    def publish_native_zone_lease(self, stamp: int, roster: str | None = None) -> bool:
        if self._native_zone_lease is None:
            return False
        payload = roster.encode("utf-8") if roster is not None else None
        if payload is not None and len(payload) >= ZONE_ROSTER_LIMIT:
            # The stock reader rejects oversized rosters. Clear the labels while keeping the lease fresh.
            payload = b""
        return bool(self._native_zone_lease(stamp, payload, len(payload) if payload else 0))

    @property
    def guest_interaction_lease_available(self) -> bool:
        return self._guest_interaction_lease is not None

    def publish_guest_interaction_lease(self, stamp: int, features: int, area: str = "", pawn: str = "") -> bool:
        if self._guest_interaction_lease is None:
            return False
        area_bytes, pawn_bytes = area.encode("utf-8"), pawn.encode("utf-8")
        return bool(self._guest_interaction_lease(stamp, features, area_bytes, len(area_bytes),
                                                  pawn_bytes, len(pawn_bytes)))

    def publish_guest_sprints(self, fields: tuple[str, ...]) -> bool:
        if self._publish_guest_sprints is None:
            return False
        if any(not field or any(char in field for char in "\t\r\n\0") for field in fields):
            return False
        payload = "\t".join(fields).encode("utf-8")
        return bool(self._publish_guest_sprints(payload, len(payload)))

    def publish_prop_poses(self, frame: str) -> bool:
        if self._prop_poses is None:
            return False
        payload = frame.encode("ascii")
        return bool(self._prop_poses(payload, len(payload)))

    @property
    def local_prop_pose_available(self) -> bool:
        return self._local_prop_pose_buffer is not None

    def take_stock_loot_motion(self) -> bytes | None:
        buffer = self._stock_loot_motion_buffer
        if buffer is None:
            return None
        size = self._take_stock_loot_motion(buffer, len(buffer))
        return buffer[:size] if 0 < size <= len(buffer) else None

    def take_local_prop_pose(self) -> bytes | None:
        buffer = self._local_prop_pose_buffer
        if buffer is None:
            return None
        size = self._take_local_prop_pose(buffer, len(buffer))
        return buffer[:size] if size else None

    @property
    def local_weapon_cues_available(self) -> bool:
        return self._local_weapon_cues_buffer is not None

    def enable_local_weapon_cues(self) -> None:
        if (self._take_local_weapon_cues is not None and self._enable_local_weapon_cues is not None
                and self._enable_local_weapon_cues()):
            self._local_weapon_cues_buffer = ctypes.create_string_buffer(WEAPON_CUES_LIMIT)

    def take_local_weapon_cues(self) -> bytes | None:
        buffer = self._local_weapon_cues_buffer
        if buffer is None:
            return None
        size = self._take_local_weapon_cues(buffer, len(buffer))
        return buffer[:size] if 0 < size <= len(buffer) else None

    @property
    def footsteps_available(self) -> bool:
        return self.local_weapon_cues_available and self._publish_footsteps is not None

    def publish_footsteps(self, frame: bytes) -> bool:
        return self.footsteps_available and bool(self._publish_footsteps(frame, len(frame)))

    @property
    def avatar_pose_available(self) -> bool:
        return self._avatar_pose_buffer is not None

    def take_avatar_pose(self) -> bytes | None:
        buffer = self._avatar_pose_buffer
        if buffer is None:
            return None
        size = self._take_avatar_pose(buffer, len(buffer))
        return buffer[:size] if size else None

    def publish_avatar_poses(self, frame: bytes) -> bool:
        return self._avatar_pose_buffer is not None and bool(self._publish_avatar_poses(frame, len(frame)))

    def read_input(self, limit: int = 64):
        buffer = self._input_buffer
        limit = min(limit, INPUT_CAPACITY)
        if limit <= 0:
            return []
        records = []
        if self._read_input_batch is not None:
            count = self._read_input_batch(buffer, len(buffer), self._input_lengths, limit)
            start = 0
            for length in self._input_lengths[:count]:
                end = start + length
                records.append(buffer[start:end].rstrip(b"\n"))
                start = end
            return records
        for _ in range(limit):
            size = self._read_input(buffer, len(buffer))
            if not size:
                break
            records.append(buffer[:size].rstrip(b"\n"))
        return records

    def close(self):
        self._native_events_heartbeat = self._stock_board_heartbeat = None
        self._host_dig_heartbeat = self._guest_interaction_lease = self._native_zone_lease = None
        self._local_weapon_cues_buffer = None
        self._close()
